#include "LlvmLowerer.h"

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

void HybridLowerer::emit_entry(const Ast::ExprPtr& root) {
    if (!root) {
        throw std::runtime_error("LlvmBackend: null AST root");
    }
    analysis_ = Analysis::analyze_ast(root);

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
                rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, ptr_ty_}),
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
        case Analysis::SH_RAW4:      return i32_ty_;
        case Analysis::SH_RAW8:
        case Analysis::SH_SYMBOL:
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
            [&](const Ast::AstRuntimeOp& op) -> int32_t {
                using K = Ast::RuntimeIntrinsicKind;
                switch (op.op) {
                    case K::FieldMapIsEmpty:
                    case K::SymbolByteAt:
                    case K::BytesAt:           return Analysis::SH_RAW1;
                    case K::FieldMapCount:
                    case K::SymbolByteLen:     return Analysis::SH_RAW8;
                    case K::FieldMapGet:
                    case K::FieldMapPtrShape:
                    case K::InternShape:       return Analysis::SH_POINTER;
                    case K::SymbolInternBytes: return Analysis::SH_SYMBOL;
                    default:                   return 0;
                }
            },
        },
        iv.spec);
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
    return mod_.getOrInsertFunction(name, ft);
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

llvm::Value* HybridLowerer::emit_shape_for_raw_width(uint8_t width) {
    switch (width) {
        case 1: return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw1);
        case 2: return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw2);
        case 4: return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw4);
        case 8: return emit_builtin_shape_addr_const(BuiltinShapeKind::Raw8);
        default:
            throw std::runtime_error("LlvmBackend: unsupported raw width " + std::to_string(width));
    }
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
        case Analysis::SH_PROTOTYPE: return emit_builtin_shape_addr_const(BuiltinShapeKind::Prototype);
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
                emit_store_pointer_layout(
                    dst_ptr, addr_i64, target_sh, llvm::ConstantInt::get(i64_ty_, p.mutability));
            },
            [&](const DynVal& d) {
                if (scalar_ty) {
                    llvm::Value* sv = emit_read_scalar(d.lang_val, scalar_ty);
                    builder_.CreateStore(sv, dst_ptr);
                } else {
                    llvm::Value* src_ptr = builder_.CreateExtractValue(d.lang_val, {1});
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
                llvm::Value* ptr = emit_static_place_ptr(p);
                llvm::Value* addr_i64 = builder_.CreatePtrToInt(ptr, i64_ty_);
                llvm::Value* target_sh = p.is_frame
                    ? emit_sf_shape_addr(p.frame_id)
                    : emit_runtime_shape_addr(p.target_shape_id);
                llvm::Value* dst = builder_.CreateCall(
                    rt_fn("lang_rt_scratch_alloc", ptr_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                    {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, 24), llvm::ConstantInt::get(i64_ty_, 8)});
                emit_store_pointer_layout(
                    dst, addr_i64, target_sh, llvm::ConstantInt::get(i64_ty_, p.mutability));
                llvm::Value* ptr_sh = emit_builtin_shape_addr_const(BuiltinShapeKind::Pointer);
                return make_lang_val(ptr_sh, dst);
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
        llvm::Value* addr_i64 = builder_.CreatePtrToInt(emit_static_place_ptr(*sp), i64_ty_);
        llvm::Value* target_sh = sp->is_frame
            ? emit_sf_shape_addr(sp->frame_id)
            : emit_runtime_shape_addr(sp->target_shape_id);
        emit_store_pointer_layout(tmp, addr_i64, target_sh, llvm::ConstantInt::get(i64_ty_, sp->mutability));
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
    if (const auto* cv = std::get_if<ConstAstVal>(&sym); cv && cv->val) {
        if (const auto* sv = std::get_if<Ast::SymbolVal>(&cv->val->data)) {
            (void)intern_const_sym(sv->name);
            sym_i64 = llvm::ConstantInt::get(i64_ty_, Utility::hash_symbol(sv->name));
        }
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
    builder_.CreateCall(
        rt_fn("lang_bc_shape_field_of", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_}),
        {base_ptr_layout, sym_i64, out});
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

std::optional<LoweredVal> HybridLowerer::try_lower_static_frame_builtin(
    const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled) {
    using K = Ast::BuiltinKind;
    handled = false;
    if (fn_ctx_.cur_sf_id <= 0) return std::nullopt;

    if (b.kind == K::This) {
        handled = true;
        return StaticPlace{fn_ctx_.cur_sf_id, 0, 0, 0, 1, /*is_frame=*/true, /*is_subfield=*/false, fn_ctx_.cur_sf_ptr};
    }
    if (b.kind == K::Field) {
        handled = true;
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
        return emit_lowered_field(*base, *sym);
    }
    if (b.kind == K::Bind) {
        handled = true;
        if (auto eid = analysis_.index ? analysis_.index->expr_id(b.args[0].get()) : std::nullopt) {
            auto sit = analysis_.expr_const_syms.find(*eid);
            if (sit != analysis_.expr_const_syms.end()) {
                const StaticSlotLayout* slot = find_static_slot(fn_ctx_.cur_sf_id, sit->second);
                const auto* rhs_b = std::get_if<Ast::BuiltinExpr>(&b.args[1]->node);
                if (slot && rhs_b &&
                    (rhs_b->kind == K::AllocateVal || rhs_b->kind == K::Allocate || rhs_b->kind == K::Block)) {
                    if (rhs_b->kind == K::Block) {
                        if (!emit_block_unified(*rhs_b, b.args[1].get(), slot)) return std::nullopt;
                        return ConstAstVal{&true_raw1_ast_val_};
                    }
                    auto record_mut = [&](const LoweredVal& m) {
                        if (const auto* mv = std::get_if<ConstAstVal>(&m); mv && mv->val) {
                            if (const auto* rb = std::get_if<Ast::RawBytes>(&mv->val->data);
                                rb && rb->bytes.size() == 1) {
                                fn_ctx_.cur_sf_slot_mut[slot->sym_id] = rb->bytes[0] ? 1 : 0;
                            }
                        }
                    };
                    llvm::Value* data_ptr = emit_sf_slot_ptr(fn_ctx_.cur_sf_ptr, *slot);
                    if (rhs_b->kind == K::AllocateVal) {
                        auto v = lower_expr(rhs_b->args[0]);
                        if (!v) return std::nullopt;
                        auto m = lower_expr(rhs_b->args[1]);
                        if (!m) return std::nullopt;
                        record_mut(*m);
                        emit_store_lowered_to_ptr(data_ptr, slot->shape_id, *v);
                    } else {
                        auto sh_v = lower_expr(rhs_b->args[0]);
                        if (!sh_v) return std::nullopt;
                        auto m = lower_expr(rhs_b->args[1]);
                        if (!m) return std::nullopt;
                        record_mut(*m);
                        if (slot->size > 0) {
                            if (slot->scalar_ty) {
                                builder_.CreateStore(llvm::Constant::getNullValue(slot->scalar_ty), data_ptr);
                            } else {
                                builder_.CreateMemSet(
                                    data_ptr, llvm::ConstantInt::get(i8_ty_, 0),
                                    llvm::ConstantInt::get(i64_ty_, slot->size),
                                    llvm::MaybeAlign(static_cast<unsigned>(slot->align)));
                            }
                        }
                    }
                    return ConstAstVal{&true_raw1_ast_val_};
                }
            }
        }
        // Statically ill-formed #bind in a static frame: evaluate args for side effects/breaks, then trap.
        if (!lower_expr(b.args[0])) return std::nullopt;
        if (!lower_expr(b.args[1])) return std::nullopt;
        llvm::Value* msg_ptr = emit_cstr_global("#bind: invalid pointer in static frame", ".trap");
        builder_.CreateCall(rt_fn("lang_rt_trap", void_ty_, {ptr_ty_}), {msg_ptr});
        builder_.CreateUnreachable();
        return std::nullopt;
    }
    if (b.kind == K::Allocate || b.kind == K::AllocateVal) {
        if (auto eid = analysis_.index ? analysis_.index->expr_id(expr) : std::nullopt) {
            if (const StaticSlotLayout* slot = find_static_anon_slot(fn_ctx_.cur_sf_id, *eid)) {
                handled = true;
                llvm::Value* data_ptr = emit_sf_slot_ptr(fn_ctx_.cur_sf_ptr, *slot);
                uint8_t mut_u8 = slot->mutability;
                auto extract_mut = [&](const LoweredVal& m) {
                    if (const auto* mv = std::get_if<ConstAstVal>(&m); mv && mv->val) {
                        if (const auto* rb = std::get_if<Ast::RawBytes>(&mv->val->data); rb && rb->bytes.size() == 1) {
                            mut_u8 = rb->bytes[0] ? 1 : 0;
                        }
                    }
                };
                if (b.kind == K::AllocateVal) {
                    auto v = lower_expr(b.args[0]);
                    if (!v) return std::nullopt;
                    auto m = lower_expr(b.args[1]);
                    if (!m) return std::nullopt;
                    extract_mut(*m);
                    emit_store_lowered_to_ptr(data_ptr, slot->shape_id, *v);
                } else {
                    auto sh_v = lower_expr(b.args[0]);
                    if (!sh_v) return std::nullopt;
                    auto m = lower_expr(b.args[1]);
                    if (!m) return std::nullopt;
                    extract_mut(*m);
                    if (slot->size > 0) {
                        if (slot->scalar_ty) {
                            builder_.CreateStore(llvm::Constant::getNullValue(slot->scalar_ty), data_ptr);
                        } else {
                            builder_.CreateMemSet(
                                data_ptr, llvm::ConstantInt::get(i8_ty_, 0),
                                llvm::ConstantInt::get(i64_ty_, slot->size),
                                llvm::MaybeAlign(static_cast<unsigned>(slot->align)));
                        }
                    }
                }
                return StaticPlace{
                    fn_ctx_.cur_sf_id,
                    slot->offset,
                    0,
                    slot->shape_id,
                    mut_u8,
                    /*is_frame=*/false,
                    /*is_subfield=*/false,
                    fn_ctx_.cur_sf_ptr,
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
            if (auto target_f = analysis_.expr_static_frame(expr);
                target_f && *target_f > 0 && analysis_.static_frames.count(*target_f) != 0) {
                // PointerLayout.addr is at offset 0 of the slot -> load directly as StaticPlace frame pointer.
                llvm::Value* slot_ptr = emit_static_place_ptr(*sp);
                llvm::Value* p_addr = builder_.CreateLoad(i64_ty_, slot_ptr, "sf.deref.faddr");
                llvm::Value* p_ptr = builder_.CreateIntToPtr(p_addr, ptr_ty_, "sf.deref.fptr");
                return StaticPlace{*target_f, 0, 0, 0, 1, /*is_frame=*/true, /*is_subfield=*/false, p_ptr};
            }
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

std::optional<LoweredVal> HybridLowerer::lower_control_builtin(
    const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled) {
    using K = Ast::BuiltinKind;
    handled = false;

    if (b.kind == K::Evaluate) {
        if (fn_ctx_.cur_sf_id > 0) {
            if (auto pid = analysis_.monomorphic_eval_proto(expr)) {
                handled = true;
                if (!lower_expr(b.args[0])) return std::nullopt;
                return emit_monomorphic_proto_in_static_frame(*pid);
            }
        }
        if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
            handled = true;
            if (!lower_expr(b.args[0])) return std::nullopt;
            return emit_direct_proto_and_check_break(direct_fn);
        }
        return std::nullopt;
    }

    if (b.kind == K::Block) {
        handled = true;
        return emit_block_unified(b, expr, nullptr);
    }

    if (b.kind == K::Branch) {
        handled = true;
        auto cond_val = lower_expr(b.args[0]);
        if (!cond_val) return std::nullopt;
        llvm::Value* cond_i8 = emit_read_i8(*cond_val);
        llvm::Value* cond_i1 = builder_.CreateICmpNE(cond_i8, llvm::ConstantInt::get(i8_ty_, 0), "br.cond");

        auto* then_bb = llvm::BasicBlock::Create(ctx_, "br.then", current_fn());
        auto* else_bb = llvm::BasicBlock::Create(ctx_, "br.else", current_fn());
        builder_.CreateCondBr(cond_i1, then_bb, else_bb);

        auto lower_branch_arm = [&](const Ast::ExprPtr& arm_expr, int branch_idx) -> std::optional<LoweredVal> {
            if (fn_ctx_.cur_sf_id > 0) {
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

        if (!then_live && !else_live) return std::nullopt;
        if (then_live && !else_live) {
            builder_.SetInsertPoint(then_end);
            return *then_val;
        }
        if (!then_live && else_live) {
            builder_.SetInsertPoint(else_end);
            return *else_val;
        }
        auto* merge_bb = llvm::BasicBlock::Create(ctx_, "br.merge", current_fn());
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
        if (const auto* cv = std::get_if<ConstAstVal>(&seed_args[base]); cv && cv->val) {
            if (const auto* sv = std::get_if<Ast::SymbolVal>(&cv->val->data)) {
                sym_i64 = llvm::ConstantInt::get(i64_ty_, Utility::hash_symbol(sv->name));
            }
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
            return emit_eval_proto_and_check_break(materialize_dyn(args[0]));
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
        case K::Branch:
        case K::Break:
            break;
    }
    throw std::runtime_error("LlvmBackend: unhandled BuiltinKind");
}

std::optional<LoweredVal> HybridLowerer::lower_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr) {
    using K = Ast::BuiltinKind;
    bool handled = false;
    if (auto res = try_lower_static_frame_builtin(b, expr, handled); handled) {
        return res;
    }
    if (b.kind == K::Deref || b.kind == K::Write || b.kind == K::Drop) {
        return lower_memory_builtin(b, expr);
    }
    if (auto res = lower_control_builtin(b, expr, handled); handled) {
        return res;
    }
    return lower_dynamic_builtin(b);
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
                                rt_fn("lang_rt_scratch_mark", ptr_ty_, {ptr_ty_}), {rt_ctx_arg()});
                            builder_.CreateCall(
                                rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, ptr_ty_}),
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

    Ast::ExprPtr lowered_ast = opts.inline_opts.enabled
        ? Opt::inline_small_protos(ast, opts.inline_opts).root
        : ast;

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
    lowerer.emit_entry(lowered_ast);

    std::string verify_err;
    llvm::raw_string_ostream verify_os(verify_err);
    if (llvm::verifyModule(mod, &verify_os)) {
        verify_os.flush();
        throw std::runtime_error("LlvmBackend: LLVM module verification failed:\n" + verify_err);
    }

    // Link needed @lang_bc_* and @lang_rt_* runtime definitions from embedded_ops.bc.
    {
        std::unordered_set<std::string> user_defined_fns;
        for (const llvm::Function& f : mod) {
            if (!f.isDeclaration()) {
                user_defined_fns.insert(f.getName().str());
            }
        }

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
            f.removeFnAttr("tune-cpu");
        }
        // Builtin ShapeLayout globals must resolve to liblang_runtime's single canonical address;
        // drop their definitions in bc_mod so mod's available_externally declarations remain intact.
        for (llvm::GlobalVariable& gv : bc_mod->globals()) {
            if (!gv.isDeclaration() && gv.getName().starts_with("lang_builtin_shape_")) {
                gv.setInitializer(nullptr);
                gv.setLinkage(llvm::GlobalValue::ExternalLinkage);
                gv.setComdat(nullptr);
            }
        }
        if (llvm::Linker::linkModules(mod, std::move(bc_mod), llvm::Linker::Flags::LinkOnlyNeeded)) {
            throw std::runtime_error("LlvmBackend: failed to link embedded_ops.bc into user module");
        }
        for (llvm::Function& f : mod) {
            if (!f.isDeclaration() && user_defined_fns.find(f.getName().str()) == user_defined_fns.end()) {
                f.setComdat(nullptr);
                f.setLinkage(llvm::GlobalValue::InternalLinkage);
            }
        }
        verify_err.clear();
        if (llvm::verifyModule(mod, &verify_os)) {
            verify_os.flush();
            throw std::runtime_error("LlvmBackend: LLVM module verification failed after linking runtime bitcode:\n" + verify_err);
        }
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
