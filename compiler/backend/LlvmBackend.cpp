#include "LlvmLowerer.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

#if defined(LANG_HAS_LLVM)

#include <llvm/Config/llvm-config.h>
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
      lang_val_ty_(llvm::StructType::create(ctx, {i64_ty_, i64_ty_}, "LangVal")) {}

void HybridLowerer::emit_entry(const Ast::ExprPtr& root) {
    if (!root) {
        throw std::runtime_error("LlvmBackend: null AST root");
    }
    analysis_ = Analysis::analyze_ast(root);

    const_ctx_gv_ = new llvm::GlobalVariable(
        mod_, ptr_ty_, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantPointerNull::get(ptr_ty_), ".lang_const_ctx");
    const_shapes_gv_ = new llvm::GlobalVariable(
        mod_, i64_ty_, false, llvm::GlobalValue::InternalLinkage, nullptr, ".lang_const_shapes.tmp");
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
        self.fn_ctx_.sret_out_ptr = fn->getArg(2);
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

llvm::Value* HybridLowerer::get_or_create_entry_mark() {
    if (!fn_ctx_.entry_mark) {
        llvm::BasicBlock& entry_bb = current_fn()->getEntryBlock();
        llvm::IRBuilder<> eb(&entry_bb, entry_bb.getFirstInsertionPt());
        fn_ctx_.entry_mark = eb.CreateCall(
            rt_fn("lang_rt_scratch_mark", i64_ty_, {ptr_ty_}),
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
        rt_fn("lang_rt_scratch_commit", lang_val_ty_, {ptr_ty_, i64_ty_, lang_val_ty_}),
        {rt_ctx_arg(), get_or_create_entry_mark(), lang_val});
    builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, is_break), out_is_break_arg());
    builder_.CreateRet(committed);
}

void HybridLowerer::emit_fn_return(uint8_t is_break, const LoweredVal& val, bool skip_sret_store) {
    if (fn_ctx_.sret_shape_id > 0) {
        if (!skip_sret_store) {
            emit_store_lowered_to_ptr(fn_ctx_.sret_out_ptr, fn_ctx_.sret_shape_id, val);
        }
        if (fn_ctx_.scratch_ops_counter > 0) {
            builder_.CreateCall(
                rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, i64_ty_}),
                {rt_ctx_arg(), get_or_create_entry_mark()});
        }
        builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, is_break), out_is_break_arg());
        builder_.CreateRetVoid();
        return;
    }
    emit_return(is_break, materialize_dyn(val));
}

llvm::Function* HybridLowerer::emit_function(
    const std::string& name,
    llvm::GlobalValue::LinkageTypes linkage,
    const Ast::ExprPtr& body) {
    llvm::Function* fn = create_proto_fn(name, linkage);
    FnScopeGuard guard(*this, fn);
    std::optional<LoweredVal> result = lower_expr(body);
    if (result.has_value() && !builder_.GetInsertBlock()->getTerminator()) {
        emit_fn_return(0, *result);
    }
    return fn;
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
        case Analysis::SH_RAW4:
        case Analysis::SH_SYMBOL:    return i32_ty_;
        case Analysis::SH_RAW8:
        case Analysis::SH_PROTOTYPE:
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

int32_t HybridLowerer::shape_id_of_ast_value(const Ast::AstValue& av) {
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::RawBytes& v) -> int32_t {
                const uint64_t n = v.bytes.size();
                const uint64_t a = v.align ? v.align : 1;
                if (n == 0 && a == 1) return Analysis::SH_UNIT;
                if (n == 1 && a == 1) return Analysis::SH_RAW1;
                if (n == 2 && a == 2) return Analysis::SH_RAW2;
                if (n == 4 && a == 4) return Analysis::SH_RAW4;
                if (n == 8 && a == 8) return Analysis::SH_RAW8;
                return analysis_.shapes.intern(Ast::AstShape{n, a, {}});
            },
            [&](const Ast::SymbolVal&) -> int32_t { return Analysis::SH_SYMBOL; },
            [&](const Ast::ShapeVal&) -> int32_t { return Analysis::SH_POINTER; },
            [&](const Ast::AstProtoVal&) -> int32_t { return Analysis::SH_PROTOTYPE; },
            [&](const Ast::IntrinsicVal&) -> int32_t { return Analysis::SH_PROTOTYPE; },
            [&](const Ast::FfiExternVal&) -> int32_t { return Analysis::SH_PROTOTYPE; },
            [&](const Ast::FfiBindPtrVal&) -> int32_t { return Analysis::SH_PROTOTYPE; },
            [&](const Ast::StructVal& v) -> int32_t {
                Ast::AstShape sh;
                sh.size = v.size;
                sh.align = v.align ? v.align : 1;
                sh.fields.reserve(v.fields.size());
                for (const auto& f : v.fields) {
                    const int32_t cid = shape_id_of_ast_value(f.value);
                    const Ast::AstShape* csh = analysis_.shape_layout(cid);
                    sh.fields.push_back(Ast::AstField{f.name, f.offset, csh ? *csh : Ast::AstShape{}, f.mutability});
                }
                return analysis_.shapes.intern(sh);
            },
        },
        av.data);
}

int32_t HybridLowerer::shape_id_of_intrinsic(const Ast::IntrinsicVal& iv) const {
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::AstIntBinOp& op) -> int32_t { return raw_shape_id_for_width(op.width); },
            [&](const Ast::AstIntUnaryOp& op) -> int32_t { return raw_shape_id_for_width(op.width); },
            [&](const Ast::AstFloatBinOp& op) -> int32_t { return raw_shape_id_for_width(op.width); },
            [&](const Ast::AstCastOp& op) -> int32_t {
                if (op.op == Ast::CastKind::FPExt) return Analysis::SH_RAW8;
                if (op.op == Ast::CastKind::FPTrunc) return Analysis::SH_RAW4;
                return raw_shape_id_for_width(op.to_width);
            },
            [&](const Ast::AstCmpOp&) -> int32_t { return Analysis::SH_RAW1; },
            [&](const Ast::AstRuntimeOp&) -> int32_t { return 0; },
        },
        iv.spec);
}

std::optional<int32_t> HybridLowerer::shape_id_of_lowered(const LoweredVal& lv) {
    return std::visit(
        Utility::Overloaded{
            [&](const ConstAstVal& c) -> std::optional<int32_t> {
                return c.val ? std::optional<int32_t>(shape_id_of_ast_value(*c.val)) : std::nullopt;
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
    return mod_.getOrInsertFunction(name, ft);
}

llvm::Value* HybridLowerer::make_lang_val(llvm::Value* shape_addr, llvm::Value* offset) {
    llvm::Value* v = llvm::UndefValue::get(lang_val_ty_);
    v = builder_.CreateInsertValue(v, shape_addr, {0});
    v = builder_.CreateInsertValue(v, offset, {1});
    return v;
}

llvm::Value* HybridLowerer::scratch_base_ptr() {
    return builder_.CreateCall(rt_fn("lang_rt_scratch_base", ptr_ty_, {ptr_ty_}), {rt_ctx_arg()});
}

llvm::Value* HybridLowerer::scratch_data_ptr(llvm::Value* offset) {
    return builder_.CreateInBoundsGEP(i8_ty_, scratch_base_ptr(), offset);
}

llvm::Value* HybridLowerer::emit_read_scalar(llvm::Value* lang_val, llvm::Type* ty) {
    llvm::Value* off = builder_.CreateExtractValue(lang_val, {1});
    llvm::Value* ptr = scratch_data_ptr(off);
    return builder_.CreateLoad(ty, ptr);
}

llvm::Value* HybridLowerer::emit_push_scalar(
    llvm::Value* shape_addr, llvm::Value* scalar_val, uint64_t size, uint64_t align) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* off = builder_.CreateCall(
        rt_fn("lang_rt_scratch_alloc", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
        {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
    llvm::Value* ptr = scratch_data_ptr(off);
    builder_.CreateStore(scalar_val, ptr);
    return make_lang_val(shape_addr, off);
}

llvm::Value* HybridLowerer::emit_push_bytes(
    llvm::Value* shape_addr, llvm::Value* src_ptr, uint64_t size, uint64_t align) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* off = builder_.CreateCall(
        rt_fn("lang_rt_scratch_push", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_}),
        {rt_ctx_arg(), src_ptr, llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
    return make_lang_val(shape_addr, off);
}

llvm::Value* HybridLowerer::emit_shape_for_raw_width(uint8_t width) {
    const char* fn_name = nullptr;
    switch (width) {
        case 1: fn_name = "lang_rt_shape_raw1"; break;
        case 2: fn_name = "lang_rt_shape_raw2"; break;
        case 4: fn_name = "lang_rt_shape_raw4"; break;
        case 8: fn_name = "lang_rt_shape_raw8"; break;
        default:
            throw std::runtime_error("LlvmBackend: unsupported raw width " + std::to_string(width));
    }
    return builder_.CreateCall(rt_fn(fn_name, i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
}

llvm::Value* HybridLowerer::emit_builtin_shape_addr(int32_t shape_id) {
    switch (shape_id) {
        case Analysis::SH_UNIT:      return builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_RAW1:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw1", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_RAW2:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw2", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_RAW4:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw4", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_RAW8:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw8", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_SYMBOL:    return builder_.CreateCall(rt_fn("lang_rt_shape_symbol", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_POINTER:   return builder_.CreateCall(rt_fn("lang_rt_shape_pointer", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_PROTOTYPE: return builder_.CreateCall(rt_fn("lang_rt_shape_proto", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        case Analysis::SH_HANDLE:    return builder_.CreateCall(rt_fn("lang_rt_shape_handle", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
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
    uint32_t cid = intern_const_value(Ast::AstValue(Ast::ShapeVal{*sh}));
    const ConstEntry& e = const_entries_[cid];
    llvm::Value* sh_slot = builder_.CreateInBoundsGEP(
        i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, e.data_off));
    return builder_.CreateLoad(i64_ty_, sh_slot, "sh.cached");
}

llvm::Value* HybridLowerer::emit_read_i8(const LoweredVal& lv) {
    return std::visit(
        Utility::Overloaded{
            [&](const ConstAstVal& c) -> llvm::Value* {
                if (const auto* rb = std::get_if<Ast::RawBytes>(&c.val->data); rb && rb->bytes.size() == 1) {
                    return llvm::ConstantInt::get(i8_ty_, rb->bytes[0]);
                }
                return emit_read_scalar(materialize_dyn(lv), i8_ty_);
            },
            [&](const TypedVal& t) -> llvm::Value* {
                return builder_.CreateLoad(i8_ty_, t.ptr);
            },
            [&](const StaticPlace&) -> llvm::Value* {
                return emit_read_scalar(materialize_dyn(lv), i8_ty_);
            },
            [&](const DynVal& d) -> llvm::Value* {
                return emit_read_scalar(d.lang_val, i8_ty_);
            },
        },
        lv);
}

TypedVal HybridLowerer::emit_typed_scalar(int32_t shape_id, llvm::Value* scalar_val) {
    llvm::AllocaInst* slot = create_entry_alloca(llvm_type_for_shape(shape_id), "tv");
    builder_.CreateStore(scalar_val, slot);
    return TypedVal{shape_id, slot};
}

void HybridLowerer::emit_store_lowered_to_ptr(
    llvm::Value* dst_ptr, int32_t expected_shape_id, const LoweredVal& val) {
    const Ast::AstShape* sh = analysis_.shape_layout(expected_shape_id);
    if (!sh || sh->size == 0) {
        return;
    }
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
                        ro, llvm::MaybeAlign(1),
                        llvm::ConstantInt::get(i64_ty_, size));
                    return;
                }
                uint32_t cid = intern_const_value(*c.val);
                const ConstEntry& e = const_entries_[cid];
                llvm::Value* src_ptr = e.is_rodata
                    ? e.rodata_ptr
                    : builder_.CreateInBoundsGEP(
                          i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, e.data_off));
                if (scalar_ty) {
                    llvm::Value* sv = builder_.CreateLoad(scalar_ty, src_ptr);
                    builder_.CreateStore(sv, dst_ptr);
                } else {
                    builder_.CreateMemCpy(
                        dst_ptr, llvm::MaybeAlign(static_cast<unsigned>(align)),
                        src_ptr, llvm::MaybeAlign(1),
                        llvm::ConstantInt::get(i64_ty_, size));
                }
            },
            [&](const TypedVal& t) {
                if (scalar_ty) {
                    llvm::Value* sv = builder_.CreateLoad(scalar_ty, t.ptr);
                    builder_.CreateStore(sv, dst_ptr);
                } else {
                    builder_.CreateMemCpy(
                        dst_ptr, llvm::MaybeAlign(static_cast<unsigned>(align)),
                        t.ptr, llvm::MaybeAlign(static_cast<unsigned>(align)),
                        llvm::ConstantInt::get(i64_ty_, size));
                }
            },
            [&](const StaticPlace& p) {
                llvm::Value* ptr = emit_static_place_ptr(p);
                llvm::Value* addr_i64 = builder_.CreatePtrToInt(ptr, i64_ty_);
                llvm::Value* target_sh = p.is_frame
                    ? emit_sf_shape_addr(p.frame_id)
                    : emit_runtime_shape_addr(p.target_shape_id);
                builder_.CreateStore(addr_i64, dst_ptr);
                builder_.CreateStore(
                    target_sh,
                    builder_.CreateInBoundsGEP(i8_ty_, dst_ptr, llvm::ConstantInt::get(i64_ty_, 8)));
                builder_.CreateStore(
                    llvm::ConstantInt::get(i64_ty_, p.mutability),
                    builder_.CreateInBoundsGEP(i8_ty_, dst_ptr, llvm::ConstantInt::get(i64_ty_, 16)));
            },
            [&](const DynVal& d) {
                if (scalar_ty) {
                    llvm::Value* sv = emit_read_scalar(d.lang_val, scalar_ty);
                    builder_.CreateStore(sv, dst_ptr);
                } else {
                    llvm::Value* off = builder_.CreateExtractValue(d.lang_val, {1});
                    llvm::Value* src_ptr = scratch_data_ptr(off);
                    builder_.CreateMemCpy(
                        dst_ptr, llvm::MaybeAlign(static_cast<unsigned>(align)),
                        src_ptr, llvm::MaybeAlign(1),
                        llvm::ConstantInt::get(i64_ty_, size));
                }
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
                    return make_lang_val(sh_addr, llvm::ConstantInt::get(i64_ty_, 0));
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
                llvm::Value* ptr = emit_static_place_ptr(p);
                llvm::Value* addr_i64 = builder_.CreatePtrToInt(ptr, i64_ty_);
                llvm::Value* target_sh = p.is_frame
                    ? emit_sf_shape_addr(p.frame_id)
                    : emit_runtime_shape_addr(p.target_shape_id);
                llvm::Value* off = builder_.CreateCall(
                    rt_fn("lang_rt_scratch_alloc", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                    {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, 24), llvm::ConstantInt::get(i64_ty_, 8)});
                llvm::Value* dst = scratch_data_ptr(off);
                builder_.CreateStore(addr_i64, dst);
                builder_.CreateStore(
                    target_sh,
                    builder_.CreateInBoundsGEP(i8_ty_, dst, llvm::ConstantInt::get(i64_ty_, 8)));
                builder_.CreateStore(
                    llvm::ConstantInt::get(i64_ty_, p.mutability),
                    builder_.CreateInBoundsGEP(i8_ty_, dst, llvm::ConstantInt::get(i64_ty_, 16)));
                llvm::Value* ptr_sh = builder_.CreateCall(
                    rt_fn("lang_rt_shape_pointer", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
                return make_lang_val(ptr_sh, off);
            },
        },
        val);
}

void HybridLowerer::emit_trap_if(llvm::Value* cond_i1, const char* msg) {
    auto* trap_bb = llvm::BasicBlock::Create(ctx_, "trap", current_fn());
    auto* ok_bb = llvm::BasicBlock::Create(ctx_, "ok", current_fn());
    builder_.CreateCondBr(cond_i1, trap_bb, ok_bb);

    builder_.SetInsertPoint(trap_bb);
    llvm::Value* msg_ptr = emit_cstr_global(msg, ".trap");
    builder_.CreateCall(rt_fn("lang_rt_trap", void_ty_, {ptr_ty_}), {msg_ptr});
    builder_.CreateUnreachable();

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
    if (proto_id <= 0 || static_cast<size_t>(proto_id) >= analysis_.proto_val_by_id.size()) {
        return nullptr;
    }
    const Ast::AstValue* av = analysis_.proto_val_by_id[static_cast<size_t>(proto_id)];
    if (!av) return nullptr;
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
        return ap->ast ? get_or_emit_ast_proto_fn(ap->ast) : nullptr;
    }
    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
        if (std::holds_alternative<Ast::AstRuntimeOp>(iv->spec)) {
            return nullptr;
        }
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

LoweredVal HybridLowerer::emit_direct_proto_and_check_break(llvm::Function* fn) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* res = builder_.CreateCall(fn, {rt_ctx_arg(), get_or_create_sub_brk_slot()});
    return emit_check_sub_break(DynVal{res});
}

LoweredVal HybridLowerer::emit_eval_proto_and_check_break(llvm::Value* proto_val) {
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* res = builder_.CreateCall(
        rt_fn("lang_rt_eval_proto", lang_val_ty_, {ptr_ty_, lang_val_ty_, ptr_ty_}),
        {rt_ctx_arg(), proto_val, get_or_create_sub_brk_slot()});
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

std::optional<LoweredVal> HybridLowerer::lower_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr) {
    using K = Ast::BuiltinKind;

    // Static-frame native lowering for frame/slot/field/bind primitives.
    if (!fn_ctx_.active_static_frames.empty()) {
        if (b.kind == K::This) {
            const auto& cur = fn_ctx_.active_static_frames.back();
            return StaticPlace{cur.frame_id, 0, 0, 0, 1, /*is_frame=*/true, /*is_subfield=*/false, cur.frame_ptr};
        }
        if (b.kind == K::Parent) {
            auto base = lower_expr(b.args[0]);
            if (!base) return std::nullopt;
            if (const auto* sp = std::get_if<StaticPlace>(&*base); sp && sp->is_frame) {
                llvm::Value* base_ptr = emit_static_place_ptr(*sp);
                llvm::Value* parent_hdr = builder_.CreateInBoundsGEP(
                    i8_ty_, base_ptr, llvm::ConstantInt::getSigned(i64_ty_, -24), "sf.parent.hdr");
                if (auto pit = analysis_.frame_static_parents.find(sp->frame_id);
                    pit != analysis_.frame_static_parents.end() &&
                    pit->second > 0 &&
                    analysis_.static_frames.count(pit->second) != 0) {
                    llvm::Value* p_addr = builder_.CreateLoad(i64_ty_, parent_hdr, "sf.parent.addr");
                    llvm::Value* p_ptr = builder_.CreateIntToPtr(p_addr, ptr_ty_, "sf.parent.ptr");
                    return StaticPlace{pit->second, 0, 0, 0, 1, /*is_frame=*/true, /*is_subfield=*/false, p_ptr};
                }
                ++fn_ctx_.scratch_ops_counter;
                llvm::Value* ptr_sh = builder_.CreateCall(
                    rt_fn("lang_rt_shape_pointer", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
                return DynVal{emit_push_bytes(ptr_sh, parent_hdr, 24, 8)};
            }
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_parent", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(*base)})};
        }
        if (b.kind == K::Field) {
            auto base = lower_expr(b.args[0]);
            if (!base) return std::nullopt;
            auto sym = lower_expr(b.args[1]);
            if (!sym) return std::nullopt;
            if (const auto* sp = std::get_if<StaticPlace>(&*base)) {
                std::optional<std::string_view> field_name;
                if (const auto* cv = std::get_if<ConstAstVal>(&*sym); cv && cv->val) {
                    if (const auto* sv = std::get_if<Ast::SymbolVal>(&cv->val->data)) {
                        field_name = sv->name;
                    }
                }
                if (!field_name) {
                    field_name = analysis_.expr_const_symbol(b.args[1].get());
                }
                if (field_name) {
                    if (auto stepped = try_step_static_field(*sp, *field_name)) {
                        return *stepped;
                    }
                }
            }
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(*base), materialize_dyn(*sym)})};
        }
        if (b.kind == K::Bind) {
            auto eit = analysis_.id_by_expr.find(b.args[0].get());
            if (eit != analysis_.id_by_expr.end()) {
                auto sit = analysis_.expr_const_syms.find(eit->second);
                auto& cur_slots = fn_ctx_.active_static_frames.back().slots;
                if (sit != analysis_.expr_const_syms.end()) {
                    auto slot_it = cur_slots.find(sit->second);
                    const auto* alloc_b = std::get_if<Ast::BuiltinExpr>(&b.args[1]->node);
                    if (slot_it != cur_slots.end() && alloc_b &&
                        (alloc_b->kind == K::AllocateVal || alloc_b->kind == K::Allocate)) {
                        StaticSlotInfo& slot = slot_it->second;
                        if (alloc_b->kind == K::AllocateVal) {
                            auto v = lower_expr(alloc_b->args[0]);
                            if (!v) return std::nullopt;
                            auto m = lower_expr(alloc_b->args[1]);
                            if (!m) return std::nullopt;
                            if (const auto* mv = std::get_if<ConstAstVal>(&*m); mv && mv->val) {
                                if (const auto* rb = std::get_if<Ast::RawBytes>(&mv->val->data);
                                    rb && rb->bytes.size() == 1) {
                                    slot.mutability = rb->bytes[0] ? 1 : 0;
                                }
                            }
                            emit_store_lowered_to_ptr(slot.data_ptr, slot.shape_id, *v);
                        } else {
                            auto sh_v = lower_expr(alloc_b->args[0]);
                            if (!sh_v) return std::nullopt;
                            auto m = lower_expr(alloc_b->args[1]);
                            if (!m) return std::nullopt;
                            if (const auto* mv = std::get_if<ConstAstVal>(&*m); mv && mv->val) {
                                if (const auto* rb = std::get_if<Ast::RawBytes>(&mv->val->data);
                                    rb && rb->bytes.size() == 1) {
                                    slot.mutability = rb->bytes[0] ? 1 : 0;
                                }
                            }
                            if (slot.size > 0) {
                                if (slot.scalar_ty) {
                                    builder_.CreateStore(llvm::Constant::getNullValue(slot.scalar_ty), slot.data_ptr);
                                } else {
                                    builder_.CreateMemSet(
                                        slot.data_ptr, llvm::ConstantInt::get(i8_ty_, 0),
                                        llvm::ConstantInt::get(i64_ty_, slot.size),
                                        llvm::MaybeAlign(static_cast<unsigned>(slot.align)));
                                }
                            }
                        }
                        return ConstAstVal{&true_raw1_ast_val_};
                    }
                }
            }
            // Statically ill-formed #bind in a static frame (e.g. non-allocate pointer):
            // evaluate arguments for side effects/breaks, then trap (preserving dead-branch equivalence).
            if (!lower_expr(b.args[0])) return std::nullopt;
            if (!lower_expr(b.args[1])) return std::nullopt;
            llvm::Value* msg_ptr = emit_cstr_global("#bind: invalid pointer in static frame", ".trap");
            builder_.CreateCall(rt_fn("lang_rt_trap", void_ty_, {ptr_ty_}), {msg_ptr});
            builder_.CreateUnreachable();
            return std::nullopt;
        }
    }

    // Fused #deref(#block(...)) static frame elimination.
    if (b.kind == K::Deref) {
        if (const auto* inner_b = std::get_if<Ast::BuiltinExpr>(&b.args[0]->node);
            inner_b && inner_b->kind == K::Block) {
            if (auto res = try_emit_static_block(*inner_b, b.args[0].get(), /*unwrap_deref=*/true)) {
                return res;
            }
        }
        auto ptr_val = lower_expr(b.args[0]);
        if (!ptr_val) return std::nullopt;
        if (const auto* sp = std::get_if<StaticPlace>(&*ptr_val); sp && !sp->is_frame) {
            return emit_load_static_place(*sp);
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
        builder_.CreateCall(
            rt_fn("lang_rt_write", void_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
            {rt_ctx_arg(), materialize_dyn(*ptr_val), materialize_dyn(*rhs_val)});
        return ConstAstVal{&unit_ast_val_};
    }

    if (b.kind == K::Drop) {
        auto ptr_val = lower_expr(b.args[0]);
        if (!ptr_val) return std::nullopt;
        if (const auto* sp = std::get_if<StaticPlace>(&*ptr_val);
            sp && !sp->is_frame && !sp->is_subfield) {
            return ConstAstVal{&unit_ast_val_};
        }
        builder_.CreateCall(
            rt_fn("lang_rt_drop", void_ty_, {ptr_ty_, lang_val_ty_}),
            {rt_ctx_arg(), materialize_dyn(*ptr_val)});
        return ConstAstVal{&unit_ast_val_};
    }

    if (b.kind == K::Evaluate) {
        if (!fn_ctx_.active_static_frames.empty()) {
            if (auto pid = analysis_.monomorphic_eval_proto(expr)) {
                if (!lower_expr(b.args[0])) return std::nullopt;
                return emit_monomorphic_proto_in_static_frame(*pid);
            }
        }
        if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
            if (!lower_expr(b.args[0])) return std::nullopt;
            return emit_direct_proto_and_check_break(direct_fn);
        }
    } else if (b.kind == K::Block) {
        if (auto res = try_emit_static_block(b, expr, /*unwrap_deref=*/false)) {
            return res;
        }
        if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
            if (!lower_expr(b.args[0])) return std::nullopt;
            auto mut_val = lower_expr(b.args[1]);
            if (!mut_val) return std::nullopt;
            llvm::Value* is_mut = emit_read_i8(*mut_val);
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_block_fn", lang_val_ty_, {ptr_ty_, ptr_ty_, i8_ty_}),
                {rt_ctx_arg(), direct_fn, is_mut})};
        }
    } else if (b.kind == K::Branch) {
        auto cond_val = lower_expr(b.args[0]);
        if (!cond_val) return std::nullopt;
        llvm::Value* cond_i8 = emit_read_i8(*cond_val);
        llvm::Value* cond_i1 = builder_.CreateICmpNE(cond_i8, llvm::ConstantInt::get(i8_ty_, 0), "br.cond");

        auto* then_bb = llvm::BasicBlock::Create(ctx_, "br.then", current_fn());
        auto* else_bb = llvm::BasicBlock::Create(ctx_, "br.else", current_fn());
        builder_.CreateCondBr(cond_i1, then_bb, else_bb);

        auto lower_branch_arm = [&](const Ast::ExprPtr& arm_expr, int branch_idx) -> std::optional<LoweredVal> {
            if (!fn_ctx_.active_static_frames.empty()) {
                if (auto pid = analysis_.monomorphic_branch_proto(expr, branch_idx)) {
                    if (!lower_expr(arm_expr)) return std::nullopt;
                    return emit_monomorphic_proto_in_static_frame(*pid);
                }
            }
            if (llvm::Function* direct_fn = try_monomorphic_target(expr, branch_idx)) {
                if (!lower_expr(arm_expr)) return std::nullopt;
                return emit_direct_proto_and_check_break(direct_fn);
            }
            auto pv = lower_expr(arm_expr);
            if (!pv) return std::nullopt;
            return emit_eval_proto_and_check_break(materialize_dyn(*pv));
        };

        builder_.SetInsertPoint(then_bb);
        auto then_val = lower_branch_arm(b.args[1], 1);
        llvm::BasicBlock* then_end = builder_.GetInsertBlock();
        bool then_live = then_val.has_value() && !then_end->getTerminator();

        builder_.SetInsertPoint(else_bb);
        auto else_val = lower_branch_arm(b.args[2], 2);
        llvm::BasicBlock* else_end = builder_.GetInsertBlock();
        bool else_live = else_val.has_value() && !else_end->getTerminator();

        if (!then_live && !else_live) {
            return std::nullopt;
        }
        if (then_live && !else_live) {
            builder_.SetInsertPoint(then_end);
            return *then_val;
        }
        if (!then_live && else_live) {
            builder_.SetInsertPoint(else_end);
            return *else_val;
        }

        auto* merge_bb = llvm::BasicBlock::Create(ctx_, "br.merge", current_fn());

        // Join rule 1: identical StaticPlace on both arms.
        if (const auto* tp = std::get_if<StaticPlace>(&*then_val)) {
            if (const auto* ep = std::get_if<StaticPlace>(&*else_val); ep && *tp == *ep) {
                builder_.SetInsertPoint(then_end);
                builder_.CreateBr(merge_bb);
                builder_.SetInsertPoint(else_end);
                builder_.CreateBr(merge_bb);
                builder_.SetInsertPoint(merge_bb);
                return *tp;
            }
        }

        // Join rule 2: same static ShapeId on both arms -> typed alloca merge (zero boxing).
        auto then_sh = shape_id_of_lowered(*then_val);
        auto else_sh = shape_id_of_lowered(*else_val);
        if (then_sh && else_sh && *then_sh == *else_sh) {
            const int32_t sh_id = *then_sh;
            llvm::AllocaInst* res_alloca = create_entry_alloca(llvm_type_for_shape(sh_id), "br.res");
            builder_.SetInsertPoint(then_end);
            emit_store_lowered_to_ptr(res_alloca, sh_id, *then_val);
            builder_.CreateBr(merge_bb);
            builder_.SetInsertPoint(else_end);
            emit_store_lowered_to_ptr(res_alloca, sh_id, *else_val);
            builder_.CreateBr(merge_bb);
            builder_.SetInsertPoint(merge_bb);
            return TypedVal{sh_id, res_alloca};
        }

        // Join rule 3 (boundary): heterogeneous arms -> materialize both to DynVal and PHI.
        builder_.SetInsertPoint(then_end);
        llvm::Value* tv = materialize_dyn(*then_val);
        llvm::BasicBlock* t_from = builder_.GetInsertBlock();
        builder_.CreateBr(merge_bb);

        builder_.SetInsertPoint(else_end);
        llvm::Value* ev = materialize_dyn(*else_val);
        llvm::BasicBlock* e_from = builder_.GetInsertBlock();
        builder_.CreateBr(merge_bb);

        builder_.SetInsertPoint(merge_bb);
        llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "br.res");
        phi->addIncoming(tv, t_from);
        phi->addIncoming(ev, e_from);
        return DynVal{phi};
    } else if (b.kind == K::Break) {
        auto v = lower_expr(b.args[0]);
        if (!v) return std::nullopt;
        emit_fn_return(1, *v);
        return std::nullopt;
    }

    // Generic dynamic fallback: evaluate remaining arguments left-to-right.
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

        case K::Parent:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_parent", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(args[0])})};
        case K::Field:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(args[0]), materialize_dyn(args[1])})};
        case K::Shape:
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_shape", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg(), materialize_dyn(args[0])})};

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
            return emit_eval_proto_and_check_break(materialize_dyn(args[0]));
        case K::Block: {
            llvm::Value* pv = materialize_dyn(args[0]);
            llvm::Value* is_mut = emit_read_i8(args[1]);
            ++fn_ctx_.scratch_ops_counter;
            return DynVal{builder_.CreateCall(
                rt_fn("lang_rt_block", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg(), pv, is_mut})};
        }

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
        case K::Branch:
        case K::Break:
            break;
    }
    throw std::runtime_error("LlvmBackend: unhandled BuiltinKind");
}

std::optional<LoweredVal> HybridLowerer::lower_expr(const Ast::ExprPtr& expr) {
    if (!expr) {
        throw std::runtime_error("LlvmBackend: null ExprPtr");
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
                    const uint64_t before_scratch_ops = fn_ctx_.scratch_ops_counter;
                    llvm::BasicBlock* start_bb = builder_.GetInsertBlock();
                    llvm::Instruction* before_inst = start_bb->empty() ? nullptr : &start_bb->back();

                    auto v = lower_expr(node.items[i]);
                    if (!v) {
                        return std::nullopt;
                    }
                    if (!is_last) {
                        if (fn_ctx_.scratch_ops_counter != before_scratch_ops) {
                            llvm::IRBuilder<> mark_builder(ctx_);
                            if (before_inst) {
                                mark_builder.SetInsertPoint(start_bb, std::next(before_inst->getIterator()));
                            } else {
                                mark_builder.SetInsertPoint(start_bb, start_bb->begin());
                            }
                            llvm::Value* stmt_mark = mark_builder.CreateCall(
                                rt_fn("lang_rt_scratch_mark", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
                            builder_.CreateCall(
                                rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, i64_ty_}),
                                {rt_ctx_arg(), stmt_mark});
                        }
                    } else {
                        last = std::move(*v);
                    }
                }
                return last;
            },
            [&](const Ast::BuiltinExpr& node) -> std::optional<LoweredVal> {
                return lower_builtin(node, expr.get());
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

LlvmEmitResult emit_llvm(const Ast::ExprPtr&, const LlvmEmitOptions&) {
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

LlvmEmitResult emit_llvm(const Ast::ExprPtr& ast, const LlvmEmitOptions& opts) {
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

    Detail::HybridLowerer lowerer(ctx, mod);
    lowerer.emit_entry(ast);

    std::string verify_err;
    llvm::raw_string_ostream verify_os(verify_err);
    if (llvm::verifyModule(mod, &verify_os)) {
        verify_os.flush();
        throw std::runtime_error("LlvmBackend: LLVM module verification failed:\n" + verify_err);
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
