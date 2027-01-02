#include "LlvmLowerer.h"
#include "../runtime/AstValueBridge.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

#if defined(LANG_HAS_LLVM)

#include "EmbeddedPureOps.h"
#include "../utility/SymbolHash.h"

#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace reverSilly::Lang::Backend::Detail {

HybridLowerer::HybridLowerer(llvm::LLVMContext& ctx, llvm::Module& mod)
    : ctx_(ctx), mod_(mod), builder_(ctx),
      ptr_ty_(llvm::PointerType::getUnqual(ctx)),
      void_ty_(llvm::Type::getVoidTy(ctx)),
      i8_ty_(llvm::Type::getInt8Ty(ctx)),
      i16_ty_(llvm::Type::getInt16Ty(ctx)),
      i32_ty_(llvm::Type::getInt32Ty(ctx)),
      i64_ty_(llvm::Type::getInt64Ty(ctx)),
      f32_ty_(llvm::Type::getFloatTy(ctx)),
      f64_ty_(llvm::Type::getDoubleTy(ctx)),
      empty_struct_ty_(llvm::StructType::get(ctx)),
      lang_val_ty_(llvm::StructType::create(ctx, {i64_ty_, ptr_ty_}, "LangVal")),
      ptr_layout_ty_(llvm::StructType::create(
          ctx, {i64_ty_, i64_ty_, i8_ty_, llvm::ArrayType::get(i8_ty_, 7)}, "LangPointerLayout")),
      field_entry_ty_(llvm::StructType::create(
          ctx, {i64_ty_, i8_ty_, llvm::ArrayType::get(i8_ty_, 7), ptr_layout_ty_}, "LangFieldEntry")),
      field_map_ty_(llvm::StructType::create(
          ctx, {i64_ty_, i32_ty_, i32_ty_, i64_ty_}, "LangFieldMapInline")),
      shape_layout_ty_(llvm::StructType::create(
          ctx, {i64_ty_, i64_ty_, field_map_ty_}, "LangShapeLayout")) {}

void HybridLowerer::emit_entry(const Ast::ExprPtr& root, const Opt::ConstPropAnalysis* analysis) {
    if (!root) {
        throw std::runtime_error("LlvmBackend: null AST root");
    }
    cp_ = analysis;
    if (cp_) {
        if (cp_->analyzed_root != root.get()) {
            throw std::runtime_error(
                "LlvmBackend: ConstPropAnalysis does not match AST root");
        }
        analysis_ = Analysis::analyze_ast(root, *cp_);
    } else {
        analysis_ = Analysis::AnalysisResult{};
        analysis_.index = Analysis::AstIndex::build(root);
    }
    index_cp_frames();

    const_ctx_gv_ = new llvm::GlobalVariable(
        mod_, ptr_ty_, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantPointerNull::get(ptr_ty_), ".lang_const_ctx");
    const_data_gv_ = new llvm::GlobalVariable(
        mod_, i8_ty_, false, llvm::GlobalValue::InternalLinkage, nullptr, ".lang_const_data.tmp");
    const_init_fn_ = llvm::Function::Create(
        llvm::FunctionType::get(void_ty_, {ptr_ty_}, false),
        llvm::GlobalValue::InternalLinkage, "lang_module_const_init", &mod_);
    const_init_fn_->getArg(0)->setName("ctx");

    llvm::Function* main_fn = create_proto_fn("lang_user_main", llvm::Function::ExternalLinkage);
    {
        FnScopeGuard guard(*this, main_fn);

        llvm::Value* cur_ctx = builder_.CreateLoad(ptr_ty_, const_ctx_gv_, "const.ctx");
        llvm::Value* need_init = builder_.CreateICmpNE(cur_ctx, rt_ctx_arg(), "const.need_init");
        auto* init_bb = llvm::BasicBlock::Create(ctx_, "const.init", main_fn);
        auto* ready_bb = llvm::BasicBlock::Create(ctx_, "const.ready", main_fn);
        builder_.CreateCondBr(need_init, init_bb, ready_bb);

        builder_.SetInsertPoint(init_bb);
        builder_.CreateCall(const_init_fn_, {rt_ctx_arg()});
        builder_.CreateStore(rt_ctx_arg(), const_ctx_gv_);
        builder_.CreateBr(ready_bb);

        builder_.SetInsertPoint(ready_bb);

        std::optional<LoweredVal> result = lower_expr(root);
        if (result.has_value() && !builder_.GetInsertBlock()->getTerminator()) {
            emit_fn_return(0, *result);
        }
    }

    finalize_const_table_and_emit_init();
}

HybridLowerer::FnScopeGuard::FnScopeGuard(
    HybridLowerer& s, llvm::Function* fn, bool init_break_flag, int32_t sret_shape_id)
    : self(s),
      saved_bb(s.builder_.GetInsertBlock()),
      saved_ctx(std::exchange(s.fn_ctx_, FnContext{})) {
    auto* entry_bb = llvm::BasicBlock::Create(self.ctx_, "entry", fn);
    self.builder_.SetInsertPoint(entry_bb);
    if (init_break_flag) {
        self.builder_.CreateStore(llvm::ConstantInt::get(self.i8_ty_, 0), fn->getArg(1));
    }
    if (sret_shape_id > 0) {
        self.fn_ctx_.sret_shape_id = sret_shape_id;
    }
}

HybridLowerer::FnScopeGuard::~FnScopeGuard() {
    if (saved_bb) {
        self.builder_.SetInsertPoint(saved_bb);
    }
    self.fn_ctx_ = std::move(saved_ctx);
}

llvm::Value* HybridLowerer::get_or_create_sub_brk_slot() {
    if (!fn_ctx_.sub_brk_slot) {
        fn_ctx_.sub_brk_slot = create_entry_alloca(i8_ty_, "sub.brk");
    }
    return fn_ctx_.sub_brk_slot;
}

HybridLowerer::ScratchScope::ScratchScope(HybridLowerer& s)
    : self(s),
      before_ops(s.fn_ctx_.scratch_ops_counter),
      start_bb(s.builder_.GetInsertBlock()),
      before_inst(start_bb->empty() ? nullptr : &start_bb->back()) {}

void HybridLowerer::ScratchScope::reset_now() {
    if (!active) return;
    active = false;
    if (self.fn_ctx_.scratch_ops_counter == before_ops) return;
    llvm::IRBuilder<> mark_builder(self.ctx_);
    if (before_inst) {
        mark_builder.SetInsertPoint(start_bb, std::next(before_inst->getIterator()));
    } else {
        mark_builder.SetInsertPoint(start_bb, start_bb->begin());
    }
    llvm::Value* stmt_mark = mark_builder.CreateCall(
        self.rt_fn("lang_rt_scratch_mark", self.ptr_ty_, {self.ptr_ty_}), {self.rt_ctx_arg()});
    self.builder_.CreateCall(
        self.rt_fn("lang_rt_scratch_reset", self.void_ty_, {self.ptr_ty_, self.ptr_ty_}),
        {self.rt_ctx_arg(), stmt_mark});
}

llvm::Value* HybridLowerer::get_or_create_entry_mark() {
    if (!fn_ctx_.entry_mark) {
        llvm::BasicBlock& entry_bb = current_fn()->getEntryBlock();
        llvm::IRBuilder<> eb(&entry_bb, entry_bb.getFirstInsertionPt());
        fn_ctx_.entry_mark = eb.CreateCall(
            rt_fn("lang_rt_scratch_mark", ptr_ty_, {ptr_ty_}),
            {rt_ctx_arg()});
    }
    return fn_ctx_.entry_mark;
}

llvm::Function* HybridLowerer::create_proto_fn(
    const std::string& name, llvm::GlobalValue::LinkageTypes linkage) {
    auto* fn_ty = llvm::FunctionType::get(lang_val_ty_, {ptr_ty_, ptr_ty_}, false);
    auto* fn = llvm::Function::Create(fn_ty, linkage, name, &mod_);
    fn->getArg(0)->setName("ctx");
    fn->getArg(1)->setName("out_is_break");
    return fn;
}

void HybridLowerer::emit_return(uint8_t is_break, llvm::Value* lang_val) {
    llvm::Value* committed = builder_.CreateCall(
        rt_fn("lang_rt_scratch_commit", lang_val_ty_, {ptr_ty_, ptr_ty_, lang_val_ty_}),
        {rt_ctx_arg(), get_or_create_entry_mark(), lang_val});
    if (!fn_ctx_.omit_break_store) {
        builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, is_break), out_is_break_arg());
    }
    builder_.CreateRet(committed);
}

void HybridLowerer::emit_fn_return(uint8_t is_break, const LoweredVal& val, bool skip_sret_store) {
    const bool is_void = current_fn()->getReturnType()->isVoidTy();
    if (is_void && fn_ctx_.sret_shape_id == 0 && !skip_sret_store) {
        emit_trap("unreachable #break in no-break block");
        return;
    }
    const bool no_commit = is_void || skip_sret_store || std::holds_alternative<ConstAstVal>(val);
    if (fn_ctx_.sret_shape_id > 0 && !skip_sret_store) {
        emit_store_lowered_to_ptr(current_fn()->getArg(2), fn_ctx_.sret_shape_id, val);
    }
    if (no_commit) {
        if (fn_ctx_.scratch_ops_counter > 0) {
            builder_.CreateCall(rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, ptr_ty_}),
                                {rt_ctx_arg(), get_or_create_entry_mark()});
        }
        if (!fn_ctx_.omit_break_store) builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, is_break), out_is_break_arg());
        if (is_void) builder_.CreateRetVoid();
        else builder_.CreateRet(skip_sret_store ? static_cast<llvm::Value*>(llvm::UndefValue::get(lang_val_ty_)) : materialize_dyn(val));
        return;
    }
    emit_return(is_break, materialize_dyn(val));
}

llvm::IntegerType* HybridLowerer::int_ty_for_width(uint8_t width) const {
    switch (width) {
        case 1: return i8_ty_;
        case 2: return i16_ty_;
        case 4: return i32_ty_;
        case 8: return i64_ty_;
        default:
            throw std::runtime_error("LlvmBackend: unsupported integer byte width " + std::to_string(width));
    }
}

llvm::Type* HybridLowerer::float_ty_for_width(uint8_t width) const {
    switch (width) {
        case 4: return f32_ty_;
        case 8: return f64_ty_;
        default:
            throw std::runtime_error("LlvmBackend: unsupported float byte width " + std::to_string(width));
    }
}

int32_t HybridLowerer::raw_shape_id_for_width(uint8_t width) const {
    switch (width) {
        case 1: return Analysis::SH_RAW1;
        case 2: return Analysis::SH_RAW2;
        case 4: return Analysis::SH_RAW4;
        case 8: return Analysis::SH_RAW8;
        default:
            throw std::runtime_error("LlvmBackend: unsupported raw width " + std::to_string(width));
    }
}

llvm::Type* HybridLowerer::scalar_ty_for_builtin_shape(int32_t shape_id) const {
    switch (shape_id) {
        case Analysis::SH_RAW1:      return i8_ty_;
        case Analysis::SH_RAW2:      return i16_ty_;
        case Analysis::SH_RAW4:      return i32_ty_;
        case Analysis::SH_RAW8:
        case Analysis::SH_SYMBOL:
        case Analysis::SH_PROTOTYPE:
        case Analysis::SH_PROTO_DESC:
        case Analysis::SH_HANDLE:    return i64_ty_;
        default:                     return nullptr;
    }
}

llvm::Type* HybridLowerer::llvm_type_for_shape(int32_t shape_id) const {
    const Ast::AstShape* sh = analysis_.shape_layout(shape_id);
    if (!sh || sh->size == 0) {
        return empty_struct_ty_;
    }
    if (llvm::Type* sty = scalar_ty_for_builtin_shape(shape_id)) {
        return sty;
    }
    const uint64_t align = sh->align ? sh->align : 1;
    if (align >= 8 && (sh->size % 8 == 0)) return llvm::ArrayType::get(i64_ty_, sh->size / 8);
    if (align >= 4 && (sh->size % 4 == 0)) return llvm::ArrayType::get(i32_ty_, sh->size / 4);
    if (align >= 2 && (sh->size % 2 == 0)) return llvm::ArrayType::get(i16_ty_, sh->size / 2);
    return llvm::ArrayType::get(i8_ty_, sh->size);
}

std::optional<int32_t> HybridLowerer::shape_id_of_lowered(const LoweredVal& lv) {
    return std::visit(
        Utility::Overloaded{
            [&](const ConstAstVal& c) -> std::optional<int32_t> {
                return (c.val && analysis_.index) ? std::optional<int32_t>(analysis_.index->shape_of_value(*c.val)) : std::nullopt;
            },
            [&](const TypedVal& t) -> std::optional<int32_t> { return t.shape_id; },
            [&](const StaticPlace&) -> std::optional<int32_t> { return std::nullopt; },
            [&](const DynVal&) -> std::optional<int32_t> { return std::nullopt; },
        },
        lv);
}

llvm::AllocaInst* HybridLowerer::create_entry_alloca(llvm::Type* ty, const char* name) {
    llvm::IRBuilder<> eb(&current_fn()->getEntryBlock(), current_fn()->getEntryBlock().begin());
    return eb.CreateAlloca(ty, nullptr, name);
}

llvm::FunctionCallee HybridLowerer::rt_fn(
    const char* name,
    llvm::Type* ret_ty,
    llvm::ArrayRef<llvm::Type*> param_tys) {
    auto* ft = llvm::FunctionType::get(ret_ty, param_tys, false);
    llvm::FunctionCallee callee = mod_.getOrInsertFunction(name, ft);
    if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee());
        fn && fn->isDeclaration() && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
        const std::string_view sv(name);
        if (sv.starts_with("lang_rt_")) {
            fn->addFnAttr(llvm::Attribute::NoUnwind);
            if (sv == "lang_rt_trap") {
                fn->addFnAttr(llvm::Attribute::NoReturn);
                fn->addFnAttr(llvm::Attribute::Cold);
            } else if (sv == "lang_rt_scratch_mark" || sv == "lang_rt_frame_stack_mark" ||
                       sv == "lang_rt_cli_arg_count" || sv == "lang_rt_extract_exit_code") {
                fn->addFnAttr(llvm::Attribute::getWithMemoryEffects(ctx_, llvm::MemoryEffects::readOnly()));
                fn->addFnAttr(llvm::Attribute::WillReturn);
            }
        }
    }
    return callee;
}

llvm::Value* HybridLowerer::make_lang_val(llvm::Value* shape_addr, llvm::Value* data_ptr) {
    llvm::Value* v = llvm::UndefValue::get(lang_val_ty_);
    v = builder_.CreateInsertValue(v, shape_addr, {0});
    v = builder_.CreateInsertValue(v, data_ptr, {1});
    return v;
}

llvm::Value* HybridLowerer::emit_read_scalar(llvm::Value* lang_val, llvm::Type* ty) {
    llvm::Value* ptr = builder_.CreateExtractValue(lang_val, {1});
    return builder_.CreateLoad(ty, ptr);
}

llvm::Value* HybridLowerer::emit_push_scalar(
    llvm::Value* shape_addr, llvm::Value* scalar_val, uint64_t size, uint64_t align) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* ptr = builder_.CreateCall(
        rt_fn("lang_rt_scratch_alloc", ptr_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
        {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
    builder_.CreateStore(scalar_val, ptr);
    return make_lang_val(shape_addr, ptr);
}

llvm::Value* HybridLowerer::emit_push_bytes(
    llvm::Value* shape_addr, llvm::Value* src_ptr, uint64_t size, uint64_t align) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* ptr = builder_.CreateCall(
        rt_fn("lang_rt_scratch_push", ptr_ty_, {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_}),
        {rt_ctx_arg(), src_ptr, llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
    return make_lang_val(shape_addr, ptr);
}

llvm::Value* HybridLowerer::emit_builtin_shape_addr(int32_t shape_id) {
    switch (shape_id) {
        case Analysis::SH_UNIT:      return emit_builtin_shape_addr_const(BuiltinShapeKind::Unit);
        case Analysis::SH_RAW1:      return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw1);
        case Analysis::SH_RAW2:      return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw2);
        case Analysis::SH_RAW4:      return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw4);
        case Analysis::SH_RAW8:      return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw8);
        case Analysis::SH_SYMBOL:    return emit_builtin_shape_addr_const(BuiltinShapeKind::Symbol);
        case Analysis::SH_POINTER:   return emit_builtin_shape_addr_const(BuiltinShapeKind::Pointer);
        case Analysis::SH_PROTOTYPE:  return emit_builtin_shape_addr_const(BuiltinShapeKind::Prototype);
        case Analysis::SH_PROTO_DESC: return emit_builtin_shape_addr_const(BuiltinShapeKind::ProtoDesc);
        case Analysis::SH_HANDLE:    return emit_builtin_shape_addr_const(BuiltinShapeKind::Handle);
        default:                     return nullptr;
    }
}

llvm::Value* HybridLowerer::emit_runtime_shape_addr(int32_t shape_id) {
    if (llvm::Value* builtin_sh = emit_builtin_shape_addr(shape_id)) {
        return builtin_sh;
    }
    const Ast::AstShape* sh = analysis_.shape_layout(shape_id);
    if (!sh) {
        throw std::runtime_error("LlvmBackend: unknown ShapeId " + std::to_string(shape_id));
    }
    return emit_static_shape_addr(*sh);
}

std::optional<uint8_t> HybridLowerer::try_const_raw1(const LoweredVal& lv) {
    if (const auto* cv = std::get_if<ConstAstVal>(&lv); cv && cv->val) {
        if (const auto* rb = std::get_if<Ast::RawBytes>(&cv->val->data); rb && rb->bytes.size() == 1) {
            return rb->bytes[0];
        }
    }
    return std::nullopt;
}

std::optional<std::string_view> HybridLowerer::try_const_symbol(const LoweredVal& lv) {
    if (const auto* cv = std::get_if<ConstAstVal>(&lv); cv && cv->val) {
        if (const auto* sv = std::get_if<Ast::SymbolVal>(&cv->val->data)) {
            return sv->name;
        }
    }
    return std::nullopt;
}

llvm::Value* HybridLowerer::emit_read_i8(const LoweredVal& lv) {
    if (auto b = try_const_raw1(lv)) {
        return llvm::ConstantInt::get(i8_ty_, *b);
    }
    if (const auto* t = std::get_if<TypedVal>(&lv)) {
        return builder_.CreateLoad(i8_ty_, t->ptr);
    }
    return emit_read_scalar(materialize_dyn(lv), i8_ty_);
}

TypedVal HybridLowerer::emit_typed_scalar(int32_t shape_id, llvm::Value* scalar_val) {
    llvm::AllocaInst* slot = create_entry_alloca(llvm_type_for_shape(shape_id), "tv");
    builder_.CreateStore(scalar_val, slot);
    return TypedVal{shape_id, slot};
}

void HybridLowerer::emit_store_pointer_layout(
    llvm::Value* dst_ptr, llvm::Value* addr_i64, llvm::Value* shape_i64, llvm::Value* mut_i64) {
    builder_.CreateStore(addr_i64, dst_ptr);
    builder_.CreateStore(
        shape_i64,
        builder_.CreateInBoundsGEP(i8_ty_, dst_ptr, llvm::ConstantInt::get(i64_ty_, 8)));
    builder_.CreateStore(
        mut_i64,
        builder_.CreateInBoundsGEP(i8_ty_, dst_ptr, llvm::ConstantInt::get(i64_ty_, 16)));
}

LoweredVal HybridLowerer::emit_join_lowered(
    llvm::BasicBlock* bb1, const LoweredVal& v1,
    llvm::BasicBlock* bb2, const LoweredVal& v2,
    llvm::BasicBlock* merge_bb, const char* name) {
    if (const auto* p1 = std::get_if<StaticPlace>(&v1)) {
        if (const auto* p2 = std::get_if<StaticPlace>(&v2); p2 && *p1 == *p2) {
            builder_.SetInsertPoint(bb1);
            builder_.CreateBr(merge_bb);
            builder_.SetInsertPoint(bb2);
            builder_.CreateBr(merge_bb);
            builder_.SetInsertPoint(merge_bb);
            return *p1;
        }
    }

    auto sh1 = shape_id_of_lowered(v1);
    auto sh2 = shape_id_of_lowered(v2);
    if (sh1 && sh2 && *sh1 == *sh2) {
        const int32_t sh_id = *sh1;
        llvm::AllocaInst* res_alloca = create_entry_alloca(llvm_type_for_shape(sh_id), name);
        builder_.SetInsertPoint(bb1);
        emit_store_lowered_to_ptr(res_alloca, sh_id, v1);
        builder_.CreateBr(merge_bb);
        builder_.SetInsertPoint(bb2);
        emit_store_lowered_to_ptr(res_alloca, sh_id, v2);
        builder_.CreateBr(merge_bb);
        builder_.SetInsertPoint(merge_bb);
        return TypedVal{sh_id, res_alloca};
    }

    builder_.SetInsertPoint(bb1);
    llvm::Value* d1 = materialize_dyn(v1);
    llvm::BasicBlock* end1 = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(bb2);
    llvm::Value* d2 = materialize_dyn(v2);
    llvm::BasicBlock* end2 = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(merge_bb);
    llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, name);
    phi->addIncoming(d1, end1);
    phi->addIncoming(d2, end2);
    return DynVal{phi};
}

void HybridLowerer::emit_copy_typed_value(
    llvm::Value* dst, uint64_t dst_align, llvm::Value* src, uint64_t src_align,
    int32_t shape_id, uint64_t size) {
    if (llvm::Type* scalar_ty = scalar_ty_for_builtin_shape(shape_id)) {
        builder_.CreateStore(builder_.CreateLoad(scalar_ty, src), dst);
    } else {
        builder_.CreateMemCpy(
            dst, llvm::MaybeAlign(static_cast<unsigned>(dst_align)),
            src, llvm::MaybeAlign(static_cast<unsigned>(src_align)),
            llvm::ConstantInt::get(i64_ty_, size));
    }
}

void HybridLowerer::emit_store_static_place_as_ptr(llvm::Value* dst_ptr, const StaticPlace& p) {
    if (p.is_frame && (!p.frame_shape || !p.frame_shape->is_complete())) {
        throw std::runtime_error(
            "LlvmBackend: cannot materialize incomplete static frame shape as PointerLayout");
    }
    llvm::Value* addr_i64 = builder_.CreatePtrToInt(emit_static_place_ptr(p), i64_ty_);
    const Runtime::ShapeLayout* frame_sl = (p.is_frame && p.frame_shape && cp_ && cp_->rt)
        ? reinterpret_cast<const Runtime::ShapeLayout*>(p.frame_shape->dyn.intern_open_shape(cp_->rt->shapes))
        : nullptr;
    llvm::Value* target_sh = p.is_frame
        ? emit_cp_shape_addr(frame_sl)
        : emit_runtime_shape_addr(p.target_shape_id);
    emit_store_pointer_layout(
        dst_ptr, addr_i64, target_sh, llvm::ConstantInt::get(i64_ty_, p.mutability));
}

void HybridLowerer::emit_store_lowered_to_ptr(
    llvm::Value* dst_ptr, int32_t expected_shape_id, const LoweredVal& val) {
    const Ast::AstShape* sh = analysis_.shape_layout(expected_shape_id);
    if (!sh || sh->size == 0) return;
    const uint64_t size = sh->size;
    const uint64_t align = sh->align ? sh->align : 1;
    llvm::Type* scalar_ty = scalar_ty_for_builtin_shape(expected_shape_id);

    std::visit(
        Utility::Overloaded{
            [&](const ConstAstVal& c) {
                if (const auto* rb = std::get_if<Ast::RawBytes>(&c.val->data);
                    rb && rb->bytes.size() == size) {
                    if (scalar_ty && (size == 1 || size == 2 || size == 4 || size == 8)) {
                        uint64_t bits = 0;
                        std::memcpy(&bits, rb->bytes.data(), size);
                        builder_.CreateStore(llvm::ConstantInt::get(scalar_ty, bits), dst_ptr);
                        return;
                    }
                    llvm::Value* ro = emit_bytes_global(rb->bytes.data(), size, ".raw");
                    builder_.CreateMemCpy(
                        dst_ptr, llvm::MaybeAlign(static_cast<unsigned>(align)),
                        ro, llvm::MaybeAlign(1), llvm::ConstantInt::get(i64_ty_, size));
                    return;
                }
                llvm::Value* src_ptr = emit_const_entry_data_ptr(const_entries_[intern_const_value(*c.val)]);
                emit_copy_typed_value(dst_ptr, align, src_ptr, 1, expected_shape_id, size);
            },
            [&](const TypedVal& t) {
                emit_copy_typed_value(dst_ptr, align, t.ptr, align, expected_shape_id, size);
            },
            [&](const StaticPlace& p) {
                emit_store_static_place_as_ptr(dst_ptr, p);
            },
            [&](const DynVal& d) {
                llvm::Value* src_ptr = builder_.CreateExtractValue(d.lang_val, {1});
                emit_copy_typed_value(dst_ptr, align, src_ptr, 1, expected_shape_id, size);
            },
        },
        val);
}

llvm::Value* HybridLowerer::materialize_dyn(const LoweredVal& val) {
    return std::visit(
        Utility::Overloaded{
            [&](const DynVal& d) -> llvm::Value* {
                return d.lang_val;
            },
            [&](const ConstAstVal& c) -> llvm::Value* {
                return emit_load_const(intern_const_value(*c.val));
            },
            [&](const TypedVal& t) -> llvm::Value* {
                const Ast::AstShape* sh = analysis_.shape_layout(t.shape_id);
                llvm::Value* sh_addr = emit_runtime_shape_addr(t.shape_id);
                if (!sh || sh->size == 0) {
                    return make_lang_val(sh_addr, llvm::ConstantPointerNull::get(ptr_ty_));
                }
                const uint64_t align = sh->align ? sh->align : 1;
                if (llvm::Type* sty = scalar_ty_for_builtin_shape(t.shape_id)) {
                    llvm::Value* sv = builder_.CreateLoad(sty, t.ptr);
                    return emit_push_scalar(sh_addr, sv, sh->size, align);
                }
                return emit_push_bytes(sh_addr, t.ptr, sh->size, align);
            },
            [&](const StaticPlace& p) -> llvm::Value* {
                ++fn_ctx_.scratch_ops_counter;
                llvm::Value* dst = builder_.CreateCall(
                    rt_fn("lang_rt_scratch_alloc", ptr_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                    {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, 24), llvm::ConstantInt::get(i64_ty_, 8)});
                emit_store_static_place_as_ptr(dst, p);
                return make_lang_val(emit_builtin_shape_addr_const(BuiltinShapeKind::Pointer), dst);
            },
        },
        val);
}

LoweredVal HybridLowerer::emit_lowered_field(const LoweredVal& base, const LoweredVal& sym) {
    llvm::Type* ptr_layout_ty = llvm_type_for_shape(Analysis::SH_POINTER);
    llvm::Value* base_ptr_layout = nullptr;
    if (const auto* tv = std::get_if<TypedVal>(&base); tv && tv->shape_id == Analysis::SH_POINTER) {
        base_ptr_layout = tv->ptr;
    } else if (const auto* sp = std::get_if<StaticPlace>(&base)) {
        llvm::AllocaInst* tmp = create_entry_alloca(ptr_layout_ty, "field.base");
        emit_store_static_place_as_ptr(tmp, *sp);
        base_ptr_layout = tmp;
    } else {
        llvm::Value* bv = materialize_dyn(base);
        llvm::Value* sh = builder_.CreateExtractValue(bv, {0});
        emit_trap_if(
            builder_.CreateICmpNE(sh, emit_builtin_shape_addr_const(BuiltinShapeKind::Pointer)),
            "#field: arg 0 must be a Pointer");
        base_ptr_layout = builder_.CreateExtractValue(bv, {1});
    }

    llvm::Value* sym_i64 = nullptr;
    if (auto sname = try_const_symbol(sym)) {
        (void)intern_const_sym(*sname);
        sym_i64 = llvm::ConstantInt::get(i64_ty_, Utility::hash_symbol(*sname));
    }
    if (!sym_i64) {
        if (const auto* tv = std::get_if<TypedVal>(&sym); tv && tv->shape_id == Analysis::SH_SYMBOL) {
            sym_i64 = builder_.CreateLoad(i64_ty_, tv->ptr);
        } else {
            llvm::Value* sv = materialize_dyn(sym);
            llvm::Value* sh = builder_.CreateExtractValue(sv, {0});
            emit_trap_if(
                builder_.CreateICmpNE(sh, emit_builtin_shape_addr_const(BuiltinShapeKind::Symbol)),
                "#field: arg 1 must be a Symbol");
            sym_i64 = emit_read_scalar(sv, i64_ty_);
        }
    }

    llvm::AllocaInst* out = create_entry_alloca(ptr_layout_ty, "field.out");
    llvm::CallInst* call = builder_.CreateCall(
        rt_fn("lang_bc_field", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_}),
        {base_ptr_layout, sym_i64, out});
    if (!std::holds_alternative<StaticPlace>(base)) {
        call->addFnAttr(llvm::Attribute::NoInline);
    }
    return TypedVal{Analysis::SH_POINTER, out};
}

LoweredVal HybridLowerer::emit_lowered_shape(const LoweredVal& arg) {
    llvm::Value* shape_addr = std::visit(
        Utility::Overloaded{
            [&](const StaticPlace&) -> llvm::Value* {
                return emit_builtin_shape_addr_const(BuiltinShapeKind::Pointer);
            },
            [&](const TypedVal& t) -> llvm::Value* {
                return emit_runtime_shape_addr(t.shape_id);
            },
            [&](const ConstAstVal& c) -> llvm::Value* {
                return emit_static_shape_addr(shape_of_ast_value(*c.val));
            },
            [&](const DynVal& d) -> llvm::Value* {
                return builder_.CreateExtractValue(d.lang_val, {0});
            },
        },
        arg);
    llvm::AllocaInst* out = create_entry_alloca(
        llvm_type_for_shape(Analysis::SH_POINTER), "shape.out");
    builder_.CreateCall(
        rt_fn("lang_bc_make_shape_ptr", void_ty_, {i64_ty_, i64_ty_, ptr_ty_}),
        {shape_addr, emit_builtin_shape_addr_const(BuiltinShapeKind::Meta), out});
    return TypedVal{Analysis::SH_POINTER, out};
}

void HybridLowerer::emit_trap(const char* msg) {
    llvm::Value* msg_ptr = emit_cstr_global(msg, ".trap");
    builder_.CreateCall(rt_fn("lang_rt_trap", void_ty_, {ptr_ty_}), {msg_ptr});
    builder_.CreateUnreachable();
}

void HybridLowerer::emit_trap_if(llvm::Value* cond_i1, const char* msg) {
    auto* trap_bb = llvm::BasicBlock::Create(ctx_, "trap", current_fn());
    auto* ok_bb = llvm::BasicBlock::Create(ctx_, "ok", current_fn());
    builder_.CreateCondBr(cond_i1, trap_bb, ok_bb);

    builder_.SetInsertPoint(trap_bb);
    emit_trap(msg);

    builder_.SetInsertPoint(ok_bb);
}

llvm::Function* HybridLowerer::get_or_emit_ast_proto_fn(const Ast::ExprPtr& ast) {
    const int32_t pid = (analysis_.index && ast)
        ? analysis_.index->ast_proto_id(ast.get()).value_or(0)
        : 0;
    if (pid > 0) {
        if (auto it = ast_proto_fn_cache_.find(pid); it != ast_proto_fn_cache_.end()) {
            return it->second;
        }
    }
    std::string fn_name = (pid > 0)
        ? ("lang_proto_" + std::to_string(pid))
        : ("lang_proto_synth_" + std::to_string(synth_fn_counter_++));
    llvm::Function* pfn = create_proto_fn(fn_name, llvm::Function::InternalLinkage);
    if (pid > 0) {
        ast_proto_fn_cache_.emplace(pid, pfn);
    }
    {
        FnScopeGuard guard(*this, pfn);
        std::optional<LoweredVal> result = lower_expr(ast);
        if (result.has_value() && !builder_.GetInsertBlock()->getTerminator()) {
            emit_fn_return(0, *result);
        }
    }
    return pfn;
}

llvm::Function* HybridLowerer::resolve_direct_proto_fn(int32_t proto_id) {
    const Ast::AstValue* av = analysis_.index ? analysis_.index->value(proto_id) : nullptr;
    if (!av) return nullptr;
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
        return ap->ast ? get_or_emit_ast_proto_fn(ap->ast) : nullptr;
    }
    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
        return get_or_emit_intrinsic_fn(*iv);
    }
    return nullptr;
}

LoweredVal HybridLowerer::emit_check_sub_break(LoweredVal res) {
    llvm::Value* brk = builder_.CreateLoad(i8_ty_, get_or_create_sub_brk_slot());
    llvm::Value* is_brk = builder_.CreateICmpNE(brk, llvm::ConstantInt::get(i8_ty_, 0), "is.brk");

    auto* brk_bb = llvm::BasicBlock::Create(ctx_, "eval.brk", current_fn());
    auto* cont_bb = llvm::BasicBlock::Create(ctx_, "eval.cont", current_fn());
    builder_.CreateCondBr(is_brk, brk_bb, cont_bb);

    builder_.SetInsertPoint(brk_bb);
    emit_fn_return(1, res);

    builder_.SetInsertPoint(cont_bb);
    return res;
}

llvm::Value* HybridLowerer::emit_unbox_proto_fn(const LoweredVal& lv, const char* trap_msg) {
    if (const auto* tv = std::get_if<TypedVal>(&lv); tv && tv->shape_id == Analysis::SH_PROTOTYPE) {
        return builder_.CreateLoad(ptr_ty_, tv->ptr, "proto.fn");
    }
    llvm::Value* proto_val = materialize_dyn(lv);
    llvm::Value* shape_addr = builder_.CreateExtractValue(proto_val, {0});
    llvm::Value* expected = emit_builtin_shape_addr_const(BuiltinShapeKind::Prototype);
    emit_trap_if(builder_.CreateICmpNE(shape_addr, expected), trap_msg);
    llvm::Value* data_ptr = builder_.CreateExtractValue(proto_val, {1});
    return builder_.CreateLoad(ptr_ty_, data_ptr, "proto.fn");
}

LoweredVal HybridLowerer::emit_direct_proto_and_check_break(llvm::Function* fn) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* res = builder_.CreateCall(fn, {rt_ctx_arg(), get_or_create_sub_brk_slot()});
    return emit_check_sub_break(DynVal{res});
}

LoweredVal HybridLowerer::emit_eval_proto_and_check_break(llvm::Value* fn_ptr) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::FunctionType* fn_ty = llvm::FunctionType::get(lang_val_ty_, {ptr_ty_, ptr_ty_}, false);
    llvm::Value* res = builder_.CreateCall(fn_ty, fn_ptr, {rt_ctx_arg(), get_or_create_sub_brk_slot()});
    return emit_check_sub_break(DynVal{res});
}

llvm::Function* HybridLowerer::try_monomorphic_target(const Ast::Expr* expr, int branch_idx) {
    std::optional<int32_t> pid;
    if (branch_idx == 0) {
        if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
            if (b->kind == Ast::BuiltinKind::Evaluate) pid = analysis_.monomorphic_eval_proto(expr);
            else if (b->kind == Ast::BuiltinKind::Block) pid = analysis_.monomorphic_block_proto(expr);
        }
    } else {
        pid = analysis_.monomorphic_branch_proto(expr, branch_idx);
    }
    return pid ? resolve_direct_proto_fn(*pid) : nullptr;
}

bool HybridLowerer::emit_proto_expr_side_effects(const Ast::ExprPtr& proto_expr) {
    const Ast::ExprPtr* target = &proto_expr;
    if (const auto* b = std::get_if<Ast::BuiltinExpr>(&proto_expr->node);
        b && b->kind == Ast::BuiltinKind::Proto && b->args.size() == 1) {
        target = &b->args[0];
    }
    ScratchScope sc(*this);
    if (!lower_expr(*target, EvalCtx::Discard)) return false;
    sc.reset_now();
    return true;
}

std::optional<int32_t> HybridLowerer::try_syntactic_proto_id(const Ast::Expr* proto_expr) const {
    if (!analysis_.index || !proto_expr) return std::nullopt;
    const auto* b = std::get_if<Ast::BuiltinExpr>(&proto_expr->node);
    if (!b || b->kind != Ast::BuiltinKind::Proto || b->args.size() != 1) return std::nullopt;
    const auto* v = std::get_if<Ast::ValueExpr>(&b->args[0]->node);
    if (!v) return std::nullopt;
    if (!std::holds_alternative<Ast::AstProtoVal>(v->value.data) &&
        !std::holds_alternative<Ast::IntrinsicVal>(v->value.data)) {
        return std::nullopt;
    }
    return analysis_.index->value_id(v->value);
}

std::optional<LoweredVal> HybridLowerer::emit_eval_proto_expr(
    const Ast::ExprPtr& proto_expr, const Ast::Expr* call_expr, int branch_idx, EvalCtx eval_ctx) {
    if (fn_ctx_.cur_sf_id > 0) {
        auto pid = (branch_idx == 0)
            ? analysis_.monomorphic_eval_proto(call_expr)
            : analysis_.monomorphic_branch_proto(call_expr, branch_idx);
        if (pid) {
            if (!emit_proto_expr_side_effects(proto_expr)) return std::nullopt;
            return emit_monomorphic_proto_in_static_frame(*pid, call_expr, eval_ctx);
        }
    }
    llvm::Function* direct_fn = try_monomorphic_target(call_expr, branch_idx);
    if (!direct_fn && branch_idx == 0) {
        if (auto pid = try_syntactic_proto_id(proto_expr.get())) {
            direct_fn = resolve_direct_proto_fn(*pid);
        }
    }
    if (direct_fn) {
        if (!emit_proto_expr_side_effects(proto_expr)) return std::nullopt;
        return emit_direct_proto_and_check_break(direct_fn);
    }
    auto pv = lower_expr(proto_expr);
    if (!pv) return std::nullopt;
    return emit_eval_proto_and_check_break(
        emit_unbox_proto_fn(*pv, "#evaluate: argument must be a Prototype"));
}

std::optional<LoweredVal> HybridLowerer::try_lower_static_frame_builtin(
    const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled) {
    using K = Ast::BuiltinKind;
    handled = false;
    if (fn_ctx_.cur_sf_id <= 0) return std::nullopt;

    if (b.kind == K::This) {
        handled = true;
        const Opt::AbstractFrameShape* fsh = nullptr;
        if (const Opt::AbstractValue* av = cp_expr_summary(expr); av && cp_ && cp_->rt) {
            if (const auto* sf = std::get_if<Opt::SymbolicFrame>(&av->data)) {
                fsh = sf->shape.get();
            }
        }
        return StaticPlace{fn_ctx_.cur_sf_id, 0, 0, 1, /*is_frame=*/true, /*is_subfield=*/false, fn_ctx_.cur_sf_ptr, fsh};
    }
    if (b.kind == K::Field) {
        handled = true;
        auto base = lower_expr(b.args[0]);
        if (!base) return std::nullopt;
        auto sym = lower_expr(b.args[1]);
        if (!sym) return std::nullopt;
        if (const auto* sp = std::get_if<StaticPlace>(&*base)) {
            auto field_name = try_const_symbol(*sym);
            if (!field_name) field_name = cp_const_symbol(b.args[1].get());
            if (field_name) {
                if (auto stepped = try_step_static_field(*sp, *field_name)) return *stepped;
            }
        }
        return emit_lowered_field(*base, *sym);
    }
    if (b.kind == K::Bind) {
        handled = true;
        if (!lower_expr(b.args[0])) return std::nullopt;
        if (!lower_expr(b.args[1])) return std::nullopt;
        if (cp_ && cp_->rt) {
            if (auto ok = cp_->const_as<uint8_t>(expr, cp_->rt->shapes.raw1_shape)) {
                return ConstAstVal{*ok ? &true_raw1_ast_val_ : &false_raw1_ast_val_};
            }
        }
        return ConstAstVal{&true_raw1_ast_val_};
    }
    if (b.kind == K::Touch) {
        handled = true;
        auto arg0 = lower_expr(b.args[0]);
        if (!arg0) return std::nullopt;
        if (const auto* sp = std::get_if<StaticPlace>(&*arg0); sp && !sp->is_frame && !sp->is_subfield) {
            return ConstAstVal{&unit_ast_val_};
        }
        builder_.CreateCall(
            rt_fn("lang_rt_touch", void_ty_, {ptr_ty_, lang_val_ty_}),
            {rt_ctx_arg(), materialize_dyn(*arg0)});
        return ConstAstVal{&unit_ast_val_};
    }
    if (b.kind == K::Allocate || b.kind == K::AllocateVal) {
        if (const Opt::AbstractValue* av = cp_expr_summary(expr)) {
            if (const auto* ss = std::get_if<Opt::SymbolicSlot>(&av->data);
                ss && ss->alloc_id != 0 && ss->target_shape && ss->frame_id == fn_ctx_.cur_sf_cp_fid) {
                handled = true;
                auto arg0 = lower_expr(b.args[0]);
                if (!arg0) return std::nullopt;
                auto m = lower_expr(b.args[1]);
                if (!m) return std::nullopt;
                const int32_t sh_id = intern_cp_shape(ss->target_shape);
                if (b.kind == K::AllocateVal) {
                    emit_store_lowered_to_ptr(emit_sf_offset_ptr(fn_ctx_.cur_sf_ptr, ss->offset, "sf.alloc"), sh_id, *arg0);
                }
                return StaticPlace{
                    fn_ctx_.cur_sf_id, ss->offset, sh_id, ss->mutability,
                    /*is_frame=*/false, /*is_subfield=*/false, fn_ctx_.cur_sf_ptr, nullptr,
                };
            }
        }
    }
    return std::nullopt;
}

std::optional<LoweredVal> HybridLowerer::lower_memory_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr) {
    using K = Ast::BuiltinKind;
    if (b.kind == K::Deref) {
        auto ptr_val = lower_expr(b.args[0]);
        if (!ptr_val) return std::nullopt;
        if (const auto* sp = std::get_if<StaticPlace>(&*ptr_val); sp && !sp->is_frame) {
            if (const Opt::AbstractValue* av = cp_expr_summary(expr); av && cp_ && cp_->rt) {
                if (const auto* sf = std::get_if<Opt::SymbolicFrame>(&av->data);
                    sf && sf->shape && sf->shape->is_complete()) {
                    if (auto fit = cp_fid_to_eid_.find(sf->frame_id);
                        fit != cp_fid_to_eid_.end() && fit->second > 0 && analysis_.static_frames.contains(fit->second)) {
                        llvm::Value* slot_ptr = emit_static_place_ptr(*sp);
                        llvm::Value* p_addr = builder_.CreateLoad(i64_ty_, slot_ptr, "sf.deref.faddr");
                        llvm::Value* p_ptr = builder_.CreateIntToPtr(p_addr, ptr_ty_, "sf.deref.fptr");
                        return StaticPlace{
                            fit->second, 0, 0, 1, /*is_frame=*/true, /*is_subfield=*/false, p_ptr,
                            sf->shape.get(),
                        };
                    }
                }
            }
            return emit_load_static_place(*sp);
        }
        if (const auto* tv = std::get_if<TypedVal>(&*ptr_val)) {
            if (auto res = try_emit_proven_deref(*tv, expr)) return *res;
        }
        ++fn_ctx_.scratch_ops_counter;
        return DynVal{builder_.CreateCall(
            rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
            {rt_ctx_arg(), materialize_dyn(*ptr_val)})};
    }

    if (b.kind == K::Write) {
        auto ptr_val = lower_expr(b.args[0]);
        if (!ptr_val) return std::nullopt;
        auto rhs_val = lower_expr(b.args[1]);
        if (!rhs_val) return std::nullopt;
        if (const auto* sp = std::get_if<StaticPlace>(&*ptr_val); sp && !sp->is_frame) {
            emit_store_static_place(*sp, *rhs_val);
            return ConstAstVal{&unit_ast_val_};
        }
        if (const auto* tv = std::get_if<TypedVal>(&*ptr_val);
            tv && try_emit_proven_write(*tv, *rhs_val, expr)) {
            return ConstAstVal{&unit_ast_val_};
        }
        builder_.CreateCall(
            rt_fn("lang_rt_write", void_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
            {rt_ctx_arg(), materialize_dyn(*ptr_val), materialize_dyn(*rhs_val)});
        return ConstAstVal{&unit_ast_val_};
    }

    auto ptr_val = lower_expr(b.args[0]);
    if (!ptr_val) return std::nullopt;
    if (b.kind == K::Move) {
        if (const auto* sp = std::get_if<StaticPlace>(&*ptr_val);
            sp && !sp->is_frame && !sp->is_subfield) {
            return emit_load_static_place(*sp);
        }
        ++fn_ctx_.scratch_ops_counter;
        return DynVal{builder_.CreateCall(
            rt_fn("lang_rt_move", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
            {rt_ctx_arg(), materialize_dyn(*ptr_val)})};
    }
    if (const auto* sp = std::get_if<StaticPlace>(&*ptr_val);
        sp && !sp->is_frame && !sp->is_subfield) {
        return ConstAstVal{&unit_ast_val_};
    }
    builder_.CreateCall(
        rt_fn("lang_rt_drop", void_ty_, {ptr_ty_, lang_val_ty_}),
        {rt_ctx_arg(), materialize_dyn(*ptr_val)});
    return ConstAstVal{&unit_ast_val_};
}

std::optional<LoweredVal> HybridLowerer::lower_control_builtin(
    const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled, EvalCtx eval_ctx) {
    using K = Ast::BuiltinKind;
    handled = false;

    if (b.kind == K::Evaluate) {
        handled = true;
        return emit_eval_proto_expr(b.args[0], expr, 0, eval_ctx);
    }

    if (b.kind == K::Block) {
        handled = true;
        return emit_block_unified(b, expr);
    }

    if (b.kind == K::Branch) {
        handled = true;
        ScratchScope cond_sc(*this);
        auto cond_val = lower_expr(b.args[0]);
        if (!cond_val) return std::nullopt;
        std::optional<uint8_t> const_cond = try_const_raw1(*cond_val);
        if (!const_cond && cp_ && cp_->rt) {
            const_cond = cp_->const_as<uint8_t>(b.args[0].get(), cp_->rt->shapes.raw1_shape);
        }
        if (const_cond) {
            cond_sc.reset_now();
            const int live_arm = (*const_cond != 0) ? 1 : 2;
            return emit_eval_proto_expr(b.args[static_cast<size_t>(live_arm)], expr, live_arm, eval_ctx);
        }
        llvm::Value* cond_i8 = emit_read_i8(*cond_val);
        llvm::Value* cond_i1 = builder_.CreateICmpNE(cond_i8, llvm::ConstantInt::get(i8_ty_, 0), "br.cond");
        cond_sc.reset_now();

        auto* then_bb = llvm::BasicBlock::Create(ctx_, "br.then", current_fn());
        auto* else_bb = llvm::BasicBlock::Create(ctx_, "br.else", current_fn());
        builder_.CreateCondBr(cond_i1, then_bb, else_bb);

        builder_.SetInsertPoint(then_bb);
        auto then_val = emit_eval_proto_expr(b.args[1], expr, 1, eval_ctx);
        llvm::BasicBlock* then_end = builder_.GetInsertBlock();
        bool then_live = then_val.has_value() && !then_end->getTerminator();

        builder_.SetInsertPoint(else_bb);
        auto else_val = emit_eval_proto_expr(b.args[2], expr, 2, eval_ctx);
        llvm::BasicBlock* else_end = builder_.GetInsertBlock();
        bool else_live = else_val.has_value() && !else_end->getTerminator();

        if (!then_live && !else_live) return std::nullopt;
        if (then_live && !else_live) { builder_.SetInsertPoint(then_end); return eval_ctx == EvalCtx::Discard ? ConstAstVal{&unit_ast_val_} : *then_val; }
        if (!then_live && else_live) { builder_.SetInsertPoint(else_end); return eval_ctx == EvalCtx::Discard ? ConstAstVal{&unit_ast_val_} : *else_val; }
        auto* merge_bb = llvm::BasicBlock::Create(ctx_, "br.merge", current_fn());
        if (eval_ctx == EvalCtx::Discard) {
            builder_.SetInsertPoint(then_end); builder_.CreateBr(merge_bb);
            builder_.SetInsertPoint(else_end); builder_.CreateBr(merge_bb);
            builder_.SetInsertPoint(merge_bb);
            return ConstAstVal{&unit_ast_val_};
        }
        return emit_join_lowered(then_end, *then_val, else_end, *else_val, merge_bb, "br.res");
    }

    if (b.kind == K::Break) {
        handled = true;
        auto v = lower_expr(b.args[0]);
        if (!v) return std::nullopt;
        emit_fn_return(1, *v);
        return std::nullopt;
    }

    return std::nullopt;
}

HybridLowerer::PackedBlockSeeds HybridLowerer::emit_pack_block_seeds(llvm::ArrayRef<LoweredVal> seed_args) {
    const uint32_t n = static_cast<uint32_t>(seed_args.size() / 3);
    llvm::Value* null_p = llvm::ConstantPointerNull::get(ptr_ty_);
    if (n == 0) {
        return PackedBlockSeeds{llvm::ConstantInt::get(i32_ty_, 0), null_p, null_p, null_p};
    }
    llvm::AllocaInst* syms_arr = create_entry_alloca(llvm::ArrayType::get(i64_ty_, n), "blk.seed.syms");
    llvm::AllocaInst* vals_arr = create_entry_alloca(llvm::ArrayType::get(lang_val_ty_, n), "blk.seed.vals");
    llvm::AllocaInst* muts_arr = create_entry_alloca(llvm::ArrayType::get(i8_ty_, n), "blk.seed.muts");
    for (uint32_t i = 0; i < n; ++i) {
        const size_t base = static_cast<size_t>(i) * 3;
        llvm::Value* sym_i64 = nullptr;
        if (auto sname = try_const_symbol(seed_args[base])) {
            sym_i64 = llvm::ConstantInt::get(i64_ty_, Utility::hash_symbol(*sname));
        }
        if (!sym_i64) {
            if (const auto* tv = std::get_if<TypedVal>(&seed_args[base])) {
                sym_i64 = builder_.CreateLoad(i64_ty_, tv->ptr);
            } else {
                llvm::Value* dv = materialize_dyn(seed_args[base]);
                sym_i64 = emit_read_scalar(dv, i64_ty_);
            }
        }
        llvm::Value* val_v = materialize_dyn(seed_args[base + 1]);
        llvm::Value* mut_i8 = emit_read_i8(seed_args[base + 2]);

        llvm::Value* idx_v = llvm::ConstantInt::get(i64_ty_, i);
        builder_.CreateStore(sym_i64, builder_.CreateInBoundsGEP(i64_ty_, syms_arr, idx_v));
        builder_.CreateStore(val_v, builder_.CreateInBoundsGEP(lang_val_ty_, vals_arr, idx_v));
        builder_.CreateStore(mut_i8, builder_.CreateInBoundsGEP(i8_ty_, muts_arr, idx_v));
    }
    return PackedBlockSeeds{llvm::ConstantInt::get(i32_ty_, n), syms_arr, vals_arr, muts_arr};
}

std::optional<LoweredVal> HybridLowerer::lower_dynamic_builtin(const Ast::BuiltinExpr& b) {
    using K = Ast::BuiltinKind;
    std::vector<LoweredVal> args;
    args.reserve(b.args.size());
    for (const auto& arg_expr : b.args) {
        auto av = lower_expr(arg_expr);
        if (!av) return std::nullopt;
        args.push_back(std::move(*av));
    }

    switch (b.kind) {
        case K::This:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg()})};
        case K::Caller:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(rt_fn("lang_rt_caller", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg()})};
        case K::In:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(rt_fn("lang_rt_in", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg()})};
        case K::Field:
            return emit_lowered_field(args[0], args[1]);
        case K::Shape:
            return emit_lowered_shape(args[0]);
        case K::Allocate: {
            llvm::Value* sh_v = materialize_dyn(args[0]);
            llvm::Value* is_mut = emit_read_i8(args[1]);
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_alloc", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg(), sh_v, is_mut})};
        }
        case K::AllocateVal: {
            llvm::Value* val_v = materialize_dyn(args[0]);
            llvm::Value* is_mut = emit_read_i8(args[1]);
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg(), val_v, is_mut})};
        }
        case K::Touch:
            builder_.CreateCall(
                rt_fn("lang_rt_touch", void_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(args[0])});
            return ConstAstVal{&unit_ast_val_};
        case K::Bind:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_bind", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(args[0]), materialize_dyn(args[1])})};
        case K::Evaluate:
        case K::Block:
            break;
        case K::Destroy:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_destroy", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(args[0])})};
        case K::CoroRootFrame:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_coro_root_frame", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(args[0])})};
        case K::New:
        case K::Resume:
            throw std::runtime_error(
                "LlvmBackend: coroutine #new/#resume lowering is not yet implemented");
        case K::Deref:
        case K::Write:
        case K::Drop:
        case K::Move:
        case K::Branch:
        case K::Break:
            break;
        case K::Proto: {
            const LoweredVal& arg = args[0];
            llvm::Value* desc_addr = nullptr;
            if (const auto* cv = std::get_if<ConstAstVal>(&arg); cv && cv->val) {
                if (const auto* ap = std::get_if<Ast::AstProtoVal>(&cv->val->data); ap && ap->ast) {
                    llvm::Value* fn_i64 = builder_.CreatePtrToInt(
                        get_or_emit_ast_proto_fn(ap->ast), i64_ty_, "proto.fn");
                    return emit_typed_scalar(Analysis::SH_PROTOTYPE, fn_i64);
                }
                if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&cv->val->data)) {
                    llvm::Value* fn_i64 = builder_.CreatePtrToInt(
                        get_or_emit_intrinsic_fn(*iv), i64_ty_, "proto.fn");
                    return emit_typed_scalar(Analysis::SH_PROTOTYPE, fn_i64);
                }
                if (analysis_.index && analysis_.index->shape_of_value(*cv->val) == Analysis::SH_PROTO_DESC) {
                    llvm::Value* slot_ptr = emit_const_entry_data_ptr(const_entries_[intern_const_value(*cv->val)]);
                    desc_addr = builder_.CreateLoad(i64_ty_, slot_ptr, "proto.desc");
                }
            } else if (const auto* tv = std::get_if<TypedVal>(&arg); tv && tv->shape_id == Analysis::SH_PROTO_DESC) {
                desc_addr = builder_.CreateLoad(i64_ty_, tv->ptr, "proto.desc");
            }
            if (desc_addr) {
                llvm::Value* paddr = builder_.CreateCall(
                    rt_fn("lang_rt_proto_from_desc_addr", i64_ty_, {ptr_ty_, i64_ty_}),
                    {rt_ctx_arg(), desc_addr});
                return emit_typed_scalar(Analysis::SH_PROTOTYPE, paddr);
            }
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_make_proto", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(arg)})};
        }
    }
    throw std::runtime_error("LlvmBackend: unhandled BuiltinKind");
}

std::optional<LoweredVal> HybridLowerer::lower_builtin(
    const Ast::BuiltinExpr& b, const Ast::Expr* expr, EvalCtx eval_ctx) {
    using K = Ast::BuiltinKind;
    bool handled = false;
    if (auto res = try_lower_static_frame_builtin(b, expr, handled); handled) {
        return res;
    }
    if (b.kind == K::Deref || b.kind == K::Write || b.kind == K::Drop || b.kind == K::Move) {
        return lower_memory_builtin(b, expr);
    }
    if (auto res = lower_control_builtin(b, expr, handled, eval_ctx); handled) {
        return res;
    }
    return lower_dynamic_builtin(b);
}

std::optional<LoweredVal> HybridLowerer::lower_expr(const Ast::ExprPtr& expr, EvalCtx eval_ctx) {
    if (!expr) {
        throw std::runtime_error("LlvmBackend: null ExprPtr");
    }
    if (!std::holds_alternative<Ast::ValueExpr>(expr->node) && cp_ && cp_->rt) {
        if (const Opt::ExprInfo* ei = cp_->info(expr.get()); ei && ei->is_pure && ei->value.is_const()) {
            try {
                auto av = std::make_unique<Ast::AstValue>(
                    Runtime::reify_ast_value(*cp_->rt, std::get<Runtime::Value>(ei->value.data)));
                const Ast::AstValue* ptr = av.get();
                cp_folded_vals_.push_back(std::move(av));
                return ConstAstVal{ptr};
            } catch (const std::runtime_error&) {}
        }
    }
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::ValueExpr& node) -> std::optional<LoweredVal> {
                return ConstAstVal{&node.value};
            },
            [&](const Ast::SequenceExpr& node) -> std::optional<LoweredVal> {
                if (node.items.empty()) {
                    return ConstAstVal{&unit_ast_val_};
                }
                std::optional<LoweredVal> last;
                for (size_t i = 0; i < node.items.size(); ++i) {
                    const bool is_last = (i + 1 == node.items.size());
                    ScratchScope stmt_sc(*this);
                    auto v = lower_expr(node.items[i], is_last ? eval_ctx : EvalCtx::Discard);
                    if (!v) {
                        return std::nullopt;
                    }
                    if (!is_last) {
                        stmt_sc.reset_now();
                    } else {
                        last = std::move(*v);
                    }
                }
                return last;
            },
            [&](const Ast::BuiltinExpr& node) -> std::optional<LoweredVal> {
                return lower_builtin(node, expr.get(), eval_ctx);
            },
        },
        expr->node);
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)

namespace reverSilly::Lang::Backend {

#if !defined(LANG_HAS_LLVM)

bool llvm_backend_available() noexcept {
    return false;
}

std::string llvm_backend_version() {
    return {};
}

LlvmEmitResult emit_llvm(const Ast::ExprPtr&, const LlvmEmitOptions&, const Opt::ConstPropAnalysis*) {
    throw std::runtime_error(
        "LLVM backend is not enabled in this build (configure CMake with -DLANG_ENABLE_LLVM=ON)");
}

#else // defined(LANG_HAS_LLVM)

namespace {

void ensure_llvm_native_target_initialized() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
    });
}

const llvm::Target* lookup_target_compat(const llvm::Triple& triple, std::string& err) {
#if LLVM_VERSION_MAJOR >= 21
    return llvm::TargetRegistry::lookupTarget(triple, err);
#else
    return llvm::TargetRegistry::lookupTarget(triple.str(), err);
#endif
}

std::unique_ptr<llvm::TargetMachine> create_target_machine_compat(
    const llvm::Target* target,
    const llvm::Triple& triple,
    const llvm::TargetOptions& opt,
    std::optional<llvm::Reloc::Model> reloc) {
#if LLVM_VERSION_MAJOR >= 21
    return std::unique_ptr<llvm::TargetMachine>(
        target->createTargetMachine(triple, "generic", "", opt, reloc));
#else
    return std::unique_ptr<llvm::TargetMachine>(
        target->createTargetMachine(triple.str(), "generic", "", opt, reloc));
#endif
}

void set_module_triple_compat(llvm::Module& mod, const llvm::Triple& triple) {
#if LLVM_VERSION_MAJOR >= 21
    mod.setTargetTriple(triple);
#else
    mod.setTargetTriple(triple.str());
#endif
}

std::string normalize_arch(const llvm::Triple& triple) {
    switch (triple.getArch()) {
        case llvm::Triple::x86_64:  return "x86_64";
        case llvm::Triple::aarch64: return "aarch64";
        case llvm::Triple::riscv64: return "riscv64";
        default:                    return std::string(triple.getArchName());
    }
}

std::string normalize_os(const llvm::Triple& triple) {
    if (triple.isOSLinux())   return "linux";
    if (triple.isOSDarwin())  return "macos";
    if (triple.isOSWindows()) return "windows";
    return std::string(triple.getOSName());
}

std::string normalize_abi(const llvm::Triple& triple) {
    if (triple.isOSDarwin()) return "apple";
    if (triple.isKnownWindowsMSVCEnvironment()) return "msvc";
    if (triple.isMusl()) return "musl";
    if (triple.isGNUEnvironment()) return "gnu";
    return std::string(triple.getEnvironmentName());
}

std::string object_format_name(const llvm::Triple& triple) {
    switch (triple.getObjectFormat()) {
        case llvm::Triple::ELF:   return "elf";
        case llvm::Triple::MachO: return "macho";
        case llvm::Triple::COFF:  return "coff";
        case llvm::Triple::Wasm:  return "wasm";
        default:                  return "unknown";
    }
}

void run_opt_pipeline(llvm::Module& mod, llvm::TargetMachine* tm, uint8_t opt_level) {
    if (opt_level == 0) {
        return;
    }
    llvm::OptimizationLevel level = llvm::OptimizationLevel::O2;
    switch (opt_level) {
        case 1:  level = llvm::OptimizationLevel::O1; break;
        case 2:  level = llvm::OptimizationLevel::O2; break;
        case 3:  level = llvm::OptimizationLevel::O3; break;
        default:
            throw std::runtime_error(
                "LlvmBackend: invalid opt_level " + std::to_string(opt_level) + " (expected 0..3)");
    }

    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;

    llvm::PassBuilder pb(tm);
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    llvm::ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(level);
    mpm.run(mod, mam);
}

} // namespace

bool llvm_backend_available() noexcept {
    return true;
}

std::string llvm_backend_version() {
    return LLVM_VERSION_STRING;
}

LlvmEmitResult emit_llvm(const Ast::ExprPtr& ast, const LlvmEmitOptions& opts, const Opt::ConstPropAnalysis* analysis) {
    ensure_llvm_native_target_initialized();

    const std::string triple_str = opts.target_triple.empty()
        ? llvm::sys::getDefaultTargetTriple()
        : opts.target_triple;
    const llvm::Triple triple(llvm::Triple::normalize(triple_str));

    std::string target_err;
    const llvm::Target* target = lookup_target_compat(triple, target_err);
    if (!target) {
        throw std::runtime_error(
            "LlvmBackend: failed to lookup target '" + triple.str() + "': " + target_err);
    }

    llvm::TargetOptions target_opts;
    auto tm = create_target_machine_compat(target, triple, target_opts, llvm::Reloc::PIC_);
    if (!tm) {
        throw std::runtime_error(
            "LlvmBackend: failed to create TargetMachine for '" + triple.str() + "'");
    }

    llvm::LLVMContext ctx;
    llvm::Module mod("lang_aot_module", ctx);
    set_module_triple_compat(mod, triple);
    mod.setDataLayout(tm->createDataLayout());

    if (opts.frame_bytes == 0 || opts.scratch_bytes == 0) {
        throw std::runtime_error("LlvmBackend: frame_bytes and scratch_bytes must be > 0");
    }
    llvm::Type* i64_ty = llvm::Type::getInt64Ty(ctx);
    new llvm::GlobalVariable(
        mod, i64_ty, /*isConstant=*/true, llvm::GlobalValue::ExternalLinkage,
        llvm::ConstantInt::get(i64_ty, opts.frame_bytes), "lang_root_frame_bytes");
    new llvm::GlobalVariable(
        mod, i64_ty, /*isConstant=*/true, llvm::GlobalValue::ExternalLinkage,
        llvm::ConstantInt::get(i64_ty, opts.scratch_bytes), "lang_root_scratch_bytes");

    Detail::HybridLowerer lowerer(ctx, mod);
    lowerer.emit_entry(ast, analysis);

#ifndef NDEBUG
    std::string verify_err;
    llvm::raw_string_ostream verify_os(verify_err);
    if (llvm::verifyModule(mod, &verify_os)) {
        verify_os.flush();
        throw std::runtime_error("LlvmBackend: LLVM module verification failed:\n" + verify_err);
    }
#endif

    // Link needed @lang_bc_* definitions from embedded_ops.bc (ADR-0003 Decision 3).
    {
        auto bc_span = embedded_pure_ops_bc();
        llvm::StringRef bc_ref(reinterpret_cast<const char*>(bc_span.data()), bc_span.size());
        auto bc_buf = llvm::MemoryBuffer::getMemBuffer(bc_ref, "embedded_ops.bc", /*RequiresNullTerminator=*/false);
        auto bc_or_err = llvm::parseBitcodeFile(bc_buf->getMemBufferRef(), ctx);
        if (!bc_or_err) {
            throw std::runtime_error(
                "LlvmBackend: failed to parse embedded_ops.bc: " + llvm::toString(bc_or_err.takeError()));
        }
        std::unique_ptr<llvm::Module> bc_mod = std::move(*bc_or_err);
        set_module_triple_compat(*bc_mod, triple);
        bc_mod->setDataLayout(mod.getDataLayout());
        for (llvm::Function& f : *bc_mod) {
            f.removeFnAttr("target-cpu");
            f.removeFnAttr("target-features");
        }
        if (llvm::Linker::linkModules(mod, std::move(bc_mod), llvm::Linker::Flags::LinkOnlyNeeded)) {
            throw std::runtime_error("LlvmBackend: failed to link embedded_ops.bc into user module");
        }
        for (llvm::Function& f : mod) {
            if (!f.isDeclaration() && f.getName().starts_with("lang_bc_")) {
                f.setLinkage(llvm::GlobalValue::InternalLinkage);
            }
        }
#ifndef NDEBUG
        verify_err.clear();
        if (llvm::verifyModule(mod, &verify_os)) {
            verify_os.flush();
            throw std::runtime_error("LlvmBackend: LLVM module verification failed after linking pure ops:\n" + verify_err);
        }
#endif
    }

    run_opt_pipeline(mod, tm.get(), opts.opt_level);

    LlvmEmitResult res;
    res.kind = opts.kind;
    res.triple = triple.str();
    res.arch = normalize_arch(triple);
    res.os = normalize_os(triple);
    res.abi = normalize_abi(triple);

    if (opts.kind == LlvmEmitKind::Ir) {
        std::string ir_text;
        llvm::raw_string_ostream ir_os(ir_text);
        mod.print(ir_os, nullptr);
        ir_os.flush();
        res.format = "llvm_ir";
        res.bytes.assign(
            reinterpret_cast<const uint8_t*>(ir_text.data()),
            reinterpret_cast<const uint8_t*>(ir_text.data()) + ir_text.size());
        return res;
    }

    llvm::SmallVector<char, 0> obj_buf;
    llvm::raw_svector_ostream obj_os(obj_buf);
    llvm::legacy::PassManager codegen_pm;
    if (tm->addPassesToEmitFile(codegen_pm, obj_os, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        throw std::runtime_error(
            "LlvmBackend: TargetMachine cannot emit object file for '" + triple.str() + "'");
    }
    codegen_pm.run(mod);

    res.format = object_format_name(triple);
    res.bytes.assign(
        reinterpret_cast<const uint8_t*>(obj_buf.data()),
        reinterpret_cast<const uint8_t*>(obj_buf.data()) + obj_buf.size());
    return res;
}

#endif // defined(LANG_HAS_LLVM)

} // namespace reverSilly::Lang::Backend
