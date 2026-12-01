#include "LlvmLowerer.h"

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

#include <memory>
#include <mutex>
#include <optional>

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
      lang_val_ty_(llvm::StructType::create(ctx, {i64_ty_, i64_ty_}, "LangVal")) {}

void HybridLowerer::emit_entry(const Ast::ExprPtr& root) {
    if (!root) {
        throw std::runtime_error("LlvmBackend: null AST root");
    }
    analysis_ = Analysis::analyze_ast(root);

    // Create module-private constant table placeholders & init function upfront.
    // Replaced with exact-sized [K x i64] / [TOTAL_BYTES x i8] globals after lowering.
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

        // Idempotent module-level constant interning guard (safe for repeated calls & dynamic loading)
        llvm::Value* cur_ctx = builder_.CreateLoad(ptr_ty_, const_ctx_gv_, "const.ctx");
        llvm::Value* need_init = builder_.CreateICmpNE(cur_ctx, rt_ctx_arg_, "const.need_init");
        auto* init_bb = llvm::BasicBlock::Create(ctx_, "const.init", main_fn);
        auto* ready_bb = llvm::BasicBlock::Create(ctx_, "const.ready", main_fn);
        builder_.CreateCondBr(need_init, init_bb, ready_bb);

        builder_.SetInsertPoint(init_bb);
        builder_.CreateCall(const_init_fn_, {rt_ctx_arg_});
        builder_.CreateStore(rt_ctx_arg_, const_ctx_gv_);
        builder_.CreateBr(ready_bb);

        builder_.SetInsertPoint(ready_bb);

        llvm::Value* result = lower_expr(root);
        if (result != nullptr && !builder_.GetInsertBlock()->getTerminator()) {
            emit_return(0, result);
        }
    }

    finalize_const_table_and_emit_init();
}

HybridLowerer::FnScopeGuard::FnScopeGuard(HybridLowerer& s, llvm::Function* fn)
    : self(s),
      saved_bb(s.builder_.GetInsertBlock()),
      saved_ctx(s.rt_ctx_arg_),
      saved_brk_out(s.out_is_break_arg_),
      saved_sub_brk(s.sub_brk_slot_),
      saved_mark(s.entry_mark_),
      saved_fn(s.current_fn_),
      saved_static_frames(std::move(s.active_static_frames_)),
      saved_inline_protos(std::move(s.active_inline_protos_)) {
    self.active_static_frames_.clear();
    self.active_inline_protos_.clear();
    self.current_fn_ = fn;
    self.rt_ctx_arg_ = fn->getArg(0);
    self.out_is_break_arg_ = fn->getArg(1);

    auto* entry_bb = llvm::BasicBlock::Create(self.ctx_, "entry", fn);
    self.builder_.SetInsertPoint(entry_bb);
    self.builder_.CreateStore(llvm::ConstantInt::get(self.i8_ty_, 0), self.out_is_break_arg_);
    self.sub_brk_slot_ = self.builder_.CreateAlloca(self.i8_ty_, nullptr, "sub.brk");
    self.entry_mark_ = self.builder_.CreateCall(
        self.rt_fn("lang_rt_scratch_mark", self.i64_ty_, {self.ptr_ty_}),
        {self.rt_ctx_arg_});
}

HybridLowerer::FnScopeGuard::~FnScopeGuard() {
    if (saved_bb) {
        self.builder_.SetInsertPoint(saved_bb);
    }
    self.rt_ctx_arg_ = saved_ctx;
    self.out_is_break_arg_ = saved_brk_out;
    self.sub_brk_slot_ = saved_sub_brk;
    self.entry_mark_ = saved_mark;
    self.current_fn_ = saved_fn;
    self.active_static_frames_ = std::move(saved_static_frames);
    self.active_inline_protos_ = std::move(saved_inline_protos);
}

HybridLowerer::ConstInitScopeGuard::ConstInitScopeGuard(HybridLowerer& s, llvm::Function* fn)
    : self(s),
      saved_bb(s.builder_.GetInsertBlock()),
      saved_ctx(s.rt_ctx_arg_),
      saved_brk_out(s.out_is_break_arg_),
      saved_sub_brk(s.sub_brk_slot_),
      saved_mark(s.entry_mark_),
      saved_fn(s.current_fn_) {
    self.current_fn_ = fn;
    self.rt_ctx_arg_ = fn->getArg(0);
    self.out_is_break_arg_ = nullptr;
    self.sub_brk_slot_ = nullptr;
    self.entry_mark_ = nullptr;
    auto* entry_bb = llvm::BasicBlock::Create(self.ctx_, "entry", fn);
    self.builder_.SetInsertPoint(entry_bb);
}

HybridLowerer::ConstInitScopeGuard::~ConstInitScopeGuard() {
    if (saved_bb) {
        self.builder_.SetInsertPoint(saved_bb);
    }
    self.rt_ctx_arg_ = saved_ctx;
    self.out_is_break_arg_ = saved_brk_out;
    self.sub_brk_slot_ = saved_sub_brk;
    self.entry_mark_ = saved_mark;
    self.current_fn_ = saved_fn;
}

llvm::Function* HybridLowerer::create_proto_fn(
    const std::string& name, llvm::GlobalValue::LinkageTypes linkage) {
    auto* fn_ty = llvm::FunctionType::get(lang_val_ty_, {ptr_ty_, ptr_ty_}, false);
    auto* fn = llvm::Function::Create(fn_ty, linkage, name, &mod_);
    fn->getArg(0)->setName("ctx");
    fn->getArg(1)->setName("out_is_break");
    return fn;
}

void HybridLowerer::emit_return(uint8_t is_break, llvm::Value* val) {
    llvm::Value* committed = builder_.CreateCall(
        rt_fn("lang_rt_scratch_commit", lang_val_ty_, {ptr_ty_, i64_ty_, lang_val_ty_}),
        {rt_ctx_arg_, entry_mark_, val});
    builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, is_break), out_is_break_arg_);
    builder_.CreateRet(committed);
}

llvm::Function* HybridLowerer::emit_function(
    const std::string& name,
    llvm::GlobalValue::LinkageTypes linkage,
    const Ast::ExprPtr& body) {
    llvm::Function* fn = create_proto_fn(name, linkage);
    FnScopeGuard guard(*this, fn);
    llvm::Value* result = lower_expr(body);
    if (result != nullptr && !builder_.GetInsertBlock()->getTerminator()) {
        emit_return(0, result);
    }
    return fn;
}

llvm::IntegerType* HybridLowerer::int_ty_for_width(uint8_t width) {
    switch (width) {
        case 1: return i8_ty_;
        case 2: return i16_ty_;
        case 4: return i32_ty_;
        case 8: return i64_ty_;
        default:
            throw std::runtime_error("LlvmBackend: unsupported integer byte width " + std::to_string(width));
    }
}

llvm::Type* HybridLowerer::float_ty_for_width(uint8_t width) {
    switch (width) {
        case 4: return f32_ty_;
        case 8: return f64_ty_;
        default:
            throw std::runtime_error("LlvmBackend: unsupported float byte width " + std::to_string(width));
    }
}

llvm::AllocaInst* HybridLowerer::create_entry_alloca(llvm::Type* ty, const char* name) {
    llvm::IRBuilder<> eb(&current_fn_->getEntryBlock(), current_fn_->getEntryBlock().begin());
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
    return builder_.CreateCall(rt_fn("lang_rt_scratch_base", ptr_ty_, {ptr_ty_}), {rt_ctx_arg_});
}

llvm::Value* HybridLowerer::scratch_data_ptr(llvm::Value* offset) {
    return builder_.CreateInBoundsGEP(i8_ty_, scratch_base_ptr(), offset);
}

llvm::Value* HybridLowerer::emit_read_scalar(llvm::Value* val, llvm::Type* ty) {
    llvm::Value* off = builder_.CreateExtractValue(val, {1});
    llvm::Value* ptr = scratch_data_ptr(off);
    return builder_.CreateLoad(ty, ptr);
}

llvm::Value* HybridLowerer::emit_push_scalar(
    llvm::Value* shape_addr, llvm::Value* scalar_val, uint64_t size, uint64_t align) {
    llvm::Value* off = builder_.CreateCall(
        rt_fn("lang_rt_scratch_alloc", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
        {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
    llvm::Value* ptr = scratch_data_ptr(off);
    builder_.CreateStore(scalar_val, ptr);
    return make_lang_val(shape_addr, off);
}

llvm::Value* HybridLowerer::emit_push_bytes(
    llvm::Value* shape_addr, llvm::Value* src_ptr, uint64_t size, uint64_t align) {
    llvm::Value* off = builder_.CreateCall(
        rt_fn("lang_rt_scratch_push", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_}),
        {rt_ctx_arg_, src_ptr, llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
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
    return builder_.CreateCall(rt_fn(fn_name, i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
}

llvm::Value* HybridLowerer::emit_builtin_shape_addr(int32_t shape_id) {
    switch (shape_id) {
        case Analysis::SH_UNIT:      return builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_RAW1:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw1", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_RAW2:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw2", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_RAW4:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw4", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_RAW8:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw8", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_SYMBOL:    return builder_.CreateCall(rt_fn("lang_rt_shape_symbol", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_POINTER:   return builder_.CreateCall(rt_fn("lang_rt_shape_pointer", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_PROTOTYPE: return builder_.CreateCall(rt_fn("lang_rt_shape_proto", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case Analysis::SH_HANDLE:    return builder_.CreateCall(rt_fn("lang_rt_shape_handle", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
        default:                     return nullptr;
    }
}

void HybridLowerer::emit_trap_if(llvm::Value* cond_i1, const char* msg) {
    auto* trap_bb = llvm::BasicBlock::Create(ctx_, "trap", current_fn_);
    auto* ok_bb = llvm::BasicBlock::Create(ctx_, "ok", current_fn_);
    builder_.CreateCondBr(cond_i1, trap_bb, ok_bb);

    builder_.SetInsertPoint(trap_bb);
    llvm::Value* msg_ptr = emit_cstr_global(msg, ".trap");
    builder_.CreateCall(rt_fn("lang_rt_trap", void_ty_, {ptr_ty_}), {msg_ptr});
    builder_.CreateUnreachable();

    builder_.SetInsertPoint(ok_bb);
}

llvm::Function* HybridLowerer::get_or_emit_ast_proto_fn(const Ast::ExprPtr& ast) {
    const uint64_t body_id = expr_struct_id(ast);
    if (auto it = ast_proto_fn_cache_.find(body_id); it != ast_proto_fn_cache_.end()) {
        return it->second;
    }
    // Forward-declare and insert into cache BEFORE lowering body so self- and
    // mutual-recursive monomorphic calls resolve cleanly without infinite recursion.
    std::string fn_name = "lang_proto_" + std::to_string(proto_counter_++);
    llvm::Function* pfn = create_proto_fn(fn_name, llvm::Function::InternalLinkage);
    ast_proto_fn_cache_.emplace(body_id, pfn);
    {
        FnScopeGuard guard(*this, pfn);
        llvm::Value* result = lower_expr(ast);
        if (result != nullptr && !builder_.GetInsertBlock()->getTerminator()) {
            emit_return(0, result);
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

llvm::Value* HybridLowerer::emit_check_sub_break(llvm::Value* res) {
    llvm::Value* brk = builder_.CreateLoad(i8_ty_, sub_brk_slot_);
    llvm::Value* is_brk = builder_.CreateICmpNE(brk, llvm::ConstantInt::get(i8_ty_, 0), "is.brk");

    auto* brk_bb = llvm::BasicBlock::Create(ctx_, "eval.brk", current_fn_);
    auto* cont_bb = llvm::BasicBlock::Create(ctx_, "eval.cont", current_fn_);
    builder_.CreateCondBr(is_brk, brk_bb, cont_bb);

    builder_.SetInsertPoint(brk_bb);
    emit_break_current(res);

    builder_.SetInsertPoint(cont_bb);
    return res;
}

llvm::Value* HybridLowerer::emit_direct_proto_and_check_break(llvm::Function* fn) {
    llvm::Value* res = builder_.CreateCall(fn, {rt_ctx_arg_, sub_brk_slot_});
    return emit_check_sub_break(res);
}

llvm::Value* HybridLowerer::emit_eval_proto_and_check_break(llvm::Value* proto_val) {
    llvm::Value* res = builder_.CreateCall(
        rt_fn("lang_rt_eval_proto", lang_val_ty_, {ptr_ty_, lang_val_ty_, ptr_ty_}),
        {rt_ctx_arg_, proto_val, sub_brk_slot_});
    return emit_check_sub_break(res);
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

llvm::Value* HybridLowerer::lower_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr) {
    using K = Ast::BuiltinKind;

    if (!active_static_frames_.empty()) {
        if (b.kind == K::Parent && resolve_active_static_frame_idx(expr) == -2) {
            return builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
        }
        if (b.kind == K::Bind) {
            auto eit = analysis_.id_by_expr.find(b.args[0].get());
            const int32_t sym_id = analysis_.expr_const_syms.at(eit->second);
            StaticSlotInfo& slot = active_static_frames_.back().slots.at(sym_id);
            const auto& alloc_b = std::get<Ast::BuiltinExpr>(b.args[1]->node);
            if (alloc_b.kind == K::AllocateVal) {
                llvm::Value* v = lower_expr(alloc_b.args[0]);
                if (!v) return nullptr;
                if (!std::holds_alternative<Ast::ValueExpr>(alloc_b.args[1]->node)) {
                    if (!lower_expr(alloc_b.args[1])) return nullptr;
                }
                emit_store_static_slot(slot, v);
            } else {
                llvm::Value* sh_ptr_val = lower_expr(alloc_b.args[0]);
                if (!sh_ptr_val) return nullptr;
                if (!std::holds_alternative<Ast::ValueExpr>(alloc_b.args[1]->node)) {
                    if (!lower_expr(alloc_b.args[1])) return nullptr;
                }
                if (slot.size > 0) {
                    llvm::Value* target_sh = emit_read_scalar(sh_ptr_val, i64_ty_);
                    builder_.CreateStore(target_sh, slot.shape_alloca);
                    if (slot.scalar_ty) {
                        builder_.CreateStore(llvm::Constant::getNullValue(slot.scalar_ty), slot.data_alloca);
                    } else {
                        builder_.CreateMemSet(
                            slot.data_alloca, llvm::ConstantInt::get(i8_ty_, 0),
                            llvm::ConstantInt::get(i64_ty_, slot.size),
                            llvm::MaybeAlign(static_cast<unsigned>(slot.align)));
                    }
                }
            }
            return emit_make_raw1(1);
        }
        if (b.kind == K::Deref) {
            if (auto ft = resolve_static_field_chain(b.args[0].get())) {
                return emit_load_static_field(*ft);
            }
        }
        if (b.kind == K::Write) {
            if (auto ft = resolve_static_field_chain(b.args[0].get())) {
                llvm::Value* v = lower_expr(b.args[1]);
                if (!v) return nullptr;
                emit_store_static_field(*ft, v);
                return emit_make_unit();
            }
        }
        if (b.kind == K::Drop) {
            if (resolve_static_slot_target(b.args[0].get()) != nullptr) {
                return emit_make_unit();
            }
        }
    }

    if (b.kind == K::Deref) {
        if (const auto* inner_b = std::get_if<Ast::BuiltinExpr>(&b.args[0]->node);
            inner_b && inner_b->kind == K::Block) {
            if (llvm::Value* res = try_emit_inline_static_block(*inner_b, b.args[0].get(), /*unwrap_deref=*/true)) {
                return res;
            }
        }
    }

    if (b.kind == K::Evaluate) {
        if (!active_static_frames_.empty()) {
            if (auto pid = analysis_.monomorphic_eval_proto(expr)) {
                if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                    if (!lower_expr(b.args[0])) return nullptr;
                }
                return emit_inline_monomorphic_proto_in_static_frame(*pid);
            }
        }
        if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
            if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                if (!lower_expr(b.args[0])) return nullptr;
            }
            return emit_direct_proto_and_check_break(direct_fn);
        }
    } else if (b.kind == K::Block) {
        if (llvm::Value* res = try_emit_inline_static_block(b, expr, /*unwrap_deref=*/false)) {
            return res;
        }
        if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
            if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                if (!lower_expr(b.args[0])) return nullptr;
            }
            llvm::Value* mut_val = lower_expr(b.args[1]);
            if (!mut_val) return nullptr;
            llvm::Value* is_mut = emit_read_scalar(mut_val, i8_ty_);
            return builder_.CreateCall(
                rt_fn("lang_rt_block_fn", lang_val_ty_, {ptr_ty_, ptr_ty_, i8_ty_}),
                {rt_ctx_arg_, direct_fn, is_mut});
        }
    } else if (b.kind == K::Branch) {
        llvm::Value* cond_val = lower_expr(b.args[0]);
        if (!cond_val) return nullptr;
        llvm::Value* cond_i8 = emit_read_scalar(cond_val, i8_ty_);
        llvm::Value* cond_i1 = builder_.CreateICmpNE(cond_i8, llvm::ConstantInt::get(i8_ty_, 0), "br.cond");

        auto* then_bb = llvm::BasicBlock::Create(ctx_, "br.then", current_fn_);
        auto* else_bb = llvm::BasicBlock::Create(ctx_, "br.else", current_fn_);
        auto* merge_bb = llvm::BasicBlock::Create(ctx_, "br.merge", current_fn_);
        builder_.CreateCondBr(cond_i1, then_bb, else_bb);

        auto lower_branch_arm = [&](const Ast::ExprPtr& arm_expr, int branch_idx) -> llvm::Value* {
            if (!active_static_frames_.empty()) {
                if (auto pid = analysis_.monomorphic_branch_proto(expr, branch_idx)) {
                    if (!std::holds_alternative<Ast::ValueExpr>(arm_expr->node)) {
                        if (!lower_expr(arm_expr)) return nullptr;
                    }
                    return emit_inline_monomorphic_proto_in_static_frame(*pid);
                }
            }
            if (llvm::Function* direct_fn = try_monomorphic_target(expr, branch_idx)) {
                if (!std::holds_alternative<Ast::ValueExpr>(arm_expr->node)) {
                    if (!lower_expr(arm_expr)) return nullptr;
                }
                return emit_direct_proto_and_check_break(direct_fn);
            }
            llvm::Value* pv = lower_expr(arm_expr);
            if (!pv) return nullptr;
            return emit_eval_proto_and_check_break(pv);
        };

        builder_.SetInsertPoint(then_bb);
        llvm::Value* then_val = lower_branch_arm(b.args[1], 1);
        llvm::BasicBlock* then_end = builder_.GetInsertBlock();
        bool then_falls_to_merge = false;
        if (then_val && !then_end->getTerminator()) {
            builder_.CreateBr(merge_bb);
            then_falls_to_merge = true;
        }

        builder_.SetInsertPoint(else_bb);
        llvm::Value* else_val = lower_branch_arm(b.args[2], 2);
        llvm::BasicBlock* else_end = builder_.GetInsertBlock();
        bool else_falls_to_merge = false;
        if (else_val && !else_end->getTerminator()) {
            builder_.CreateBr(merge_bb);
            else_falls_to_merge = true;
        }

        builder_.SetInsertPoint(merge_bb);
        llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "br.res");
        if (then_falls_to_merge) {
            phi->addIncoming(then_val, then_end);
        }
        if (else_falls_to_merge) {
            phi->addIncoming(else_val, else_end);
        }
        if (phi->getNumIncomingValues() == 0) {
            phi->eraseFromParent();
            builder_.CreateUnreachable();
            return nullptr;
        }
        return phi;
    }

    std::vector<llvm::Value*> args;
    args.reserve(b.args.size());
    for (const auto& arg_expr : b.args) {
        llvm::Value* av = lower_expr(arg_expr);
        if (!av) {
            return nullptr;
        }
        args.push_back(av);
    }

    switch (b.kind) {
        case K::This:
            return builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case K::Caller:
            return builder_.CreateCall(rt_fn("lang_rt_caller", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
        case K::In:
            return builder_.CreateCall(rt_fn("lang_rt_in", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});

        case K::Parent:
            return builder_.CreateCall(
                rt_fn("lang_rt_parent", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0]});
        case K::Field:
            return builder_.CreateCall(
                rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0], args[1]});
        case K::Shape:
            return builder_.CreateCall(
                rt_fn("lang_rt_shape", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0]});

        case K::Allocate: {
            llvm::Value* is_mut = emit_read_scalar(args[1], i8_ty_);
            return builder_.CreateCall(
                rt_fn("lang_rt_alloc", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg_, args[0], is_mut});
        }
        case K::AllocateVal: {
            llvm::Value* is_mut = emit_read_scalar(args[1], i8_ty_);
            return builder_.CreateCall(
                rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg_, args[0], is_mut});
        }
        case K::Touch:
            builder_.CreateCall(rt_fn("lang_rt_touch", void_ty_, {ptr_ty_, lang_val_ty_}), {rt_ctx_arg_, args[0]});
            return emit_make_unit();
        case K::Bind:
            return builder_.CreateCall(
                rt_fn("lang_rt_bind", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0], args[1]});
        case K::Drop:
            builder_.CreateCall(rt_fn("lang_rt_drop", void_ty_, {ptr_ty_, lang_val_ty_}), {rt_ctx_arg_, args[0]});
            return emit_make_unit();

        case K::Deref:
            return builder_.CreateCall(
                rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0]});
        case K::Write:
            builder_.CreateCall(
                rt_fn("lang_rt_write", void_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0], args[1]});
            return emit_make_unit();

        case K::Evaluate:
            return emit_eval_proto_and_check_break(args[0]);
        case K::Block: {
            llvm::Value* is_mut = emit_read_scalar(args[1], i8_ty_);
            return builder_.CreateCall(
                rt_fn("lang_rt_block", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg_, args[0], is_mut});
        }
        case K::Branch: {
            llvm::Value* cond_i8 = emit_read_scalar(args[0], i8_ty_);
            llvm::Value* cond_i1 = builder_.CreateICmpNE(cond_i8, llvm::ConstantInt::get(i8_ty_, 0), "br.cond");

            auto* then_bb = llvm::BasicBlock::Create(ctx_, "br.then", current_fn_);
            auto* else_bb = llvm::BasicBlock::Create(ctx_, "br.else", current_fn_);
            auto* merge_bb = llvm::BasicBlock::Create(ctx_, "br.merge", current_fn_);
            builder_.CreateCondBr(cond_i1, then_bb, else_bb);

            builder_.SetInsertPoint(then_bb);
            llvm::Value* then_val = emit_eval_proto_and_check_break(args[1]);
            llvm::BasicBlock* then_end = builder_.GetInsertBlock();
            builder_.CreateBr(merge_bb);

            builder_.SetInsertPoint(else_bb);
            llvm::Value* else_val = emit_eval_proto_and_check_break(args[2]);
            llvm::BasicBlock* else_end = builder_.GetInsertBlock();
            builder_.CreateBr(merge_bb);

            builder_.SetInsertPoint(merge_bb);
            llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "br.res");
            phi->addIncoming(then_val, then_end);
            phi->addIncoming(else_val, else_end);
            return phi;
        }
        case K::Break:
            emit_break_current(args[0]);
            return nullptr;

        case K::Destroy:
            return builder_.CreateCall(
                rt_fn("lang_rt_destroy", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0]});
        case K::CoroRootFrame:
            return builder_.CreateCall(
                rt_fn("lang_rt_coro_root_frame", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                {rt_ctx_arg_, args[0]});

        case K::New:
        case K::Resume:
            throw std::runtime_error(
                "LlvmBackend (Step 0c): coroutine #new/#resume lowering lands in Slice 3");
    }
    throw std::runtime_error("LlvmBackend: unknown BuiltinKind");
}

llvm::Value* HybridLowerer::lower_expr(const Ast::ExprPtr& expr) {
    if (!expr) {
        throw std::runtime_error("LlvmBackend: null ExprPtr");
    }
    return std::visit(
        [&](const auto& node) -> llvm::Value* {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, Ast::ValueExpr>) {
                return lower_value(node.value);
            } else if constexpr (std::is_same_v<T, Ast::SequenceExpr>) {
                if (node.items.empty()) {
                    return emit_make_unit();
                }
                llvm::Value* last = nullptr;
                for (size_t i = 0; i < node.items.size(); ++i) {
                    const bool is_last = (i + 1 == node.items.size());
                    llvm::Value* stmt_mark = nullptr;
                    if (!is_last) {
                        stmt_mark = builder_.CreateCall(
                            rt_fn("lang_rt_scratch_mark", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
                    }
                    llvm::Value* v = lower_expr(node.items[i]);
                    if (!v) {
                        return nullptr;
                    }
                    if (!is_last) {
                        builder_.CreateCall(
                            rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, i64_ty_}),
                            {rt_ctx_arg_, stmt_mark});
                    } else {
                        last = v;
                    }
                }
                return last;
            } else if constexpr (std::is_same_v<T, Ast::BuiltinExpr>) {
                return lower_builtin(node, expr.get());
            }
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
