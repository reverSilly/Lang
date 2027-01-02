#include "LlvmLowerer.h"
#include "../runtime/AstValueBridge.h"

#if defined(LANG_HAS_LLVM)

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace reverSilly::Lang::Backend::Detail {

const Opt::AbstractValue* HybridLowerer::cp_expr_summary(const Ast::Expr* expr) const {
    if (!cp_ || !expr) return nullptr;
    if (fn_ctx_.cur_sf_cp_fid > 0 && !std::holds_alternative<Ast::ValueExpr>(expr->node)) {
        return cp_->frame_expr(fn_ctx_.cur_sf_cp_fid, expr);
    }
    const Opt::ExprInfo* ei = cp_->info(expr);
    return ei ? &ei->value : nullptr;
}

void HybridLowerer::index_cp_frames() {
    cp_fid_to_eid_.clear();
    alloca_cp_fids_.clear();
    if (!cp_) return;
    cp_fid_to_eid_.emplace(0u, 0);
    for (const auto& [blk_e, ei] : cp_->exprs) {
        if (!ei.frame) continue;
        if (auto eid = analysis_.index ? analysis_.index->expr_id(blk_e) : std::nullopt) {
            cp_fid_to_eid_.emplace(ei.frame->frame_id, *eid);
            if (analysis_.is_static_frame_alloca_by_id(*eid) &&
                !ei.frame->frame_escaped &&
                ei.frame->body_size <= kMaxAllocaFrameBytes) {
                alloca_cp_fids_.insert(ei.frame->frame_id);
            }
        }
    }
}

int32_t HybridLowerer::intern_cp_shape(const Runtime::ShapeLayout* sl) {
    if (!sl || !analysis_.index || !cp_ || !cp_->rt) return 0;
    if (auto it = cp_shape_id_cache_.find(sl); it != cp_shape_id_cache_.end()) {
        return it->second;
    }
    const int32_t id = analysis_.index->intern_shape(Runtime::reify_shape(cp_->rt->symbols, sl));
    cp_shape_id_cache_.emplace(sl, id);
    return id;
}

llvm::Value* HybridLowerer::emit_cp_shape_addr(const Runtime::ShapeLayout* sl) {
    if (!sl || !cp_ || !cp_->rt) {
        return emit_builtin_shape_addr_const(BuiltinShapeKind::Unit);
    }
    llvm::GlobalVariable* gv = emit_static_shape_gv(Runtime::reify_shape(cp_->rt->symbols, sl));
    return llvm::ConstantExpr::getPtrToInt(gv, i64_ty_);
}

std::optional<std::string_view> HybridLowerer::cp_const_symbol(const Ast::Expr* expr) const {
    if (!cp_ || !cp_->rt) return std::nullopt;
    auto sid = cp_->const_as<Runtime::SymbolId>(expr, cp_->rt->shapes.symbol_shape);
    return sid ? std::optional<std::string_view>(cp_->rt->symbols.name(*sid)) : std::nullopt;
}

int32_t HybridLowerer::compute_proto_sret_shape(const Ast::Expr* blk_expr, const Ast::Expr* proto_root) {
    if (!cp_ || !cp_->rt || !proto_root) return 0;
    const Runtime::ShapeLayout* brk_sl = nullptr;
    if (const Opt::FrameSummary* fsum = cp_->frame(blk_expr)) {
        brk_sl = fsum->break_shape;
    }
    const Opt::AbstractValue* rav = cp_expr_summary(proto_root);
    if (!rav) return 0;
    if (rav->is_bottom()) {
        return brk_sl ? intern_cp_shape(brk_sl) : 0;
    }
    const Runtime::ShapeLayout* root_sl = rav->shape_layout(cp_->rt->shapes);
    if (!root_sl) return 0;
    if (brk_sl && brk_sl != root_sl) return 0;
    return intern_cp_shape(root_sl);
}

llvm::Value* HybridLowerer::emit_sf_offset_ptr(llvm::Value* frame_ptr, uint64_t offset, const char* name) {
    if (offset == 0) return frame_ptr;
    return builder_.CreateInBoundsGEP(i8_ty_, frame_ptr, llvm::ConstantInt::get(i64_ty_, offset), name);
}

llvm::Value* HybridLowerer::emit_static_place_ptr(const StaticPlace& place) {
    if (!place.frame_ptr) {
        throw std::runtime_error("LlvmBackend: StaticPlace has null frame_ptr");
    }
    if (place.is_frame || place.byte_offset == 0) {
        return place.frame_ptr;
    }
    return builder_.CreateInBoundsGEP(
        i8_ty_, place.frame_ptr, llvm::ConstantInt::get(i64_ty_, place.byte_offset));
}

TypedVal HybridLowerer::emit_load_static_place(const StaticPlace& place) {
    const Ast::AstShape* sh = analysis_.shape_layout(place.target_shape_id);
    llvm::Type* ty = llvm_type_for_shape(place.target_shape_id);
    llvm::AllocaInst* dst = create_entry_alloca(ty, "sf.val");
    if (sh && sh->size > 0) {
        const uint64_t align = sh->align ? sh->align : 1;
        emit_copy_typed_value(dst, align, emit_static_place_ptr(place), align, place.target_shape_id, sh->size);
    }
    return TypedVal{place.target_shape_id, dst};
}

void HybridLowerer::emit_store_static_place(const StaticPlace& place, const LoweredVal& val) {
    const Ast::AstShape* sh = analysis_.shape_layout(place.target_shape_id);
    if (!sh || sh->size == 0) return;
    llvm::Value* dst_ptr = emit_static_place_ptr(place);
    emit_store_lowered_to_ptr(dst_ptr, place.target_shape_id, val);
}

std::optional<LoweredVal> HybridLowerer::try_emit_proven_deref(const TypedVal& ptr_tv, const Ast::Expr* expr) {
    if (ptr_tv.shape_id != Analysis::SH_POINTER || fn_ctx_.cur_sf_id <= 0 || !cp_) return std::nullopt;
    const Opt::MemAccessProof* mp = cp_->mem_proof(fn_ctx_.cur_sf_cp_fid, expr);
    if (!mp || mp->kind != Opt::MemSafetyKind::DerefDirect || !mp->target_shape) return std::nullopt;
    const int32_t sh_id = intern_cp_shape(mp->target_shape);
    const Ast::AstShape* sh = analysis_.shape_layout(sh_id);
    llvm::AllocaInst* dst = create_entry_alloca(llvm_type_for_shape(sh_id), "sf.deref.val");
    if (sh && sh->size > 0) {
        llvm::Value* addr_i64 = builder_.CreateLoad(i64_ty_, ptr_tv.ptr, "sf.deref.addr");
        llvm::Value* raw_ptr = builder_.CreateIntToPtr(addr_i64, ptr_ty_, "sf.deref.ptr");
        const uint64_t align = sh->align ? sh->align : 1;
        emit_copy_typed_value(dst, align, raw_ptr, align, sh_id, sh->size);
    }
    return TypedVal{sh_id, dst};
}

bool HybridLowerer::try_emit_proven_write(
    const TypedVal& ptr_tv, const LoweredVal& rhs_val, const Ast::Expr* expr) {
    if (ptr_tv.shape_id != Analysis::SH_POINTER || fn_ctx_.cur_sf_id <= 0 || !cp_) return false;
    const Opt::MemAccessProof* mp = cp_->mem_proof(fn_ctx_.cur_sf_cp_fid, expr);
    if (!mp || !mp->target_shape) return false;
    const bool safe = mp->kind == Opt::MemSafetyKind::WriteDirectLive ||
                      (mp->kind == Opt::MemSafetyKind::WriteDirectAlloca &&
                       alloca_cp_fids_.contains(mp->target_frame_id));
    if (!safe) return false;
    const int32_t sh_id = intern_cp_shape(mp->target_shape);
    const Ast::AstShape* sh = analysis_.shape_layout(sh_id);
    if (sh && sh->size > 0) {
        llvm::Value* addr_i64 = builder_.CreateLoad(i64_ty_, ptr_tv.ptr, "sf.wr.addr");
        llvm::Value* raw_ptr = builder_.CreateIntToPtr(addr_i64, ptr_ty_, "sf.wr.ptr");
        emit_store_lowered_to_ptr(raw_ptr, sh_id, rhs_val);
    }
    return true;
}

std::optional<StaticPlace> HybridLowerer::try_step_static_field(
    const StaticPlace& base, std::string_view field_name) {
    if (base.is_frame) {
        if (!base.frame_shape || !cp_ || !cp_->rt) return std::nullopt;
        const Runtime::SymbolId sym = cp_->rt->symbols.intern(field_name);
        const Runtime::FieldEntry* fe = base.frame_shape->dyn.field(sym);
        if (!fe) return std::nullopt;
        const auto* sub_sl = reinterpret_cast<const Runtime::ShapeLayout*>(fe->sub_shape_addr());
        return StaticPlace{
            base.frame_id, fe->offset(), intern_cp_shape(sub_sl), fe->mutability(),
            /*is_frame=*/false, /*is_subfield=*/false, base.frame_ptr, nullptr,
        };
    }

    const Ast::AstShape* cur_sh = analysis_.shape_layout(base.target_shape_id);
    if (!cur_sh) return std::nullopt;
    for (const auto& f : cur_sh->fields) {
        if (f.name == field_name) {
            const int32_t child_sh_id = analysis_.index->intern_shape(f.shape);
            return StaticPlace{
                base.frame_id, base.byte_offset + f.offset, child_sh_id,
                static_cast<uint8_t>((base.mutability && f.mutability) ? 1 : 0),
                /*is_frame=*/false, /*is_subfield=*/true, base.frame_ptr, nullptr,
            };
        }
    }
    return std::nullopt;
}

std::optional<StaticPlace> HybridLowerer::find_current_intrinsic_slot(std::string_view slot_name) {
    if (fn_ctx_.cur_sf_id <= 0 || !fn_ctx_.cur_intr_shape || !cp_ || !cp_->rt) return std::nullopt;
    const Runtime::SymbolId sym = cp_->rt->symbols.intern(slot_name);
    const Runtime::FieldEntry* fe = fn_ctx_.cur_intr_shape->fields.find(sym);
    if (!fe) return std::nullopt;
    const auto* sub_sl = reinterpret_cast<const Runtime::ShapeLayout*>(fe->sub_shape_addr());
    return StaticPlace{
        fn_ctx_.cur_sf_id, fe->offset(), intern_cp_shape(sub_sl), fe->mutability(),
        /*is_frame=*/false, /*is_subfield=*/false, fn_ctx_.cur_sf_ptr, nullptr,
    };
}

llvm::Value* HybridLowerer::emit_read_slot_data_ptr(std::string_view slot_name) {
    if (auto sp = find_current_intrinsic_slot(slot_name)) {
        return emit_static_place_ptr(*sp);
    }
    return builder_.CreateExtractValue(emit_read_slot_dyn_val(slot_name), {1});
}

llvm::Value* HybridLowerer::emit_read_slot_scalar(std::string_view slot_name, llvm::Type* ty) {
    return builder_.CreateLoad(ty, emit_read_slot_data_ptr(slot_name));
}

llvm::Value* HybridLowerer::emit_read_slot_dyn_val(std::string_view slot_name) {
    if (auto sp = find_current_intrinsic_slot(slot_name)) {
        return materialize_dyn(emit_load_static_place(*sp));
    }
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* self_ptr = builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg()});
    llvm::AllocaInst* f_out = create_entry_alloca(llvm_type_for_shape(Analysis::SH_POINTER), "slot.ptr");
    (void)intern_const_sym(slot_name);
    llvm::CallInst* call = builder_.CreateCall(
        rt_fn("lang_bc_field", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_}),
        {builder_.CreateExtractValue(self_ptr, {1}),
         llvm::ConstantInt::get(i64_ty_, Utility::hash_symbol(slot_name)),
         f_out});
    call->addFnAttr(llvm::Attribute::NoInline);
    llvm::Value* f_ptr = make_lang_val(emit_builtin_shape_addr_const(BuiltinShapeKind::Pointer), f_out);
    return builder_.CreateCall(
        rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
        {rt_ctx_arg(), f_ptr});
}

const Ast::AstValue* HybridLowerer::lookup_proto_val(int32_t proto_id) const {
    return analysis_.index ? analysis_.index->value(proto_id) : nullptr;
}

void HybridLowerer::emit_alloca_frame_close(
    llvm::Value* this_sf, const Opt::FrameSummary& fsum, llvm::Value* dst_ptr) {
    const Runtime::ShapeLayout* closed = fsum.closed_shape;
    if (!closed) {
        throw std::runtime_error("LlvmBackend: static frame missing FrameSummary::closed_shape");
    }
    if (closed->size == 0) return;
    if (fsum.closed_src_offsets.size() != closed->fields.count) {
        throw std::runtime_error("LlvmBackend: static frame closed_src_offsets count mismatch");
    }
    const uint64_t closed_align = closed->align ? closed->align : 1;
    builder_.CreateMemSet(
        dst_ptr, builder_.getInt8(0), closed->size, llvm::MaybeAlign(static_cast<unsigned>(closed_align)));
    const Runtime::FieldEntry* entries = closed->fields.entries_begin();
    for (uint32_t i = 0; i < closed->fields.count; ++i) {
        const Runtime::FieldEntry& fe = entries[i];
        const auto* sub_sl = reinterpret_cast<const Runtime::ShapeLayout*>(fe.sub_shape_addr());
        if (!sub_sl || sub_sl->size == 0) continue;
        const uint64_t falign = sub_sl->align ? sub_sl->align : 1;
        builder_.CreateMemCpy(
            emit_sf_offset_ptr(dst_ptr, fe.offset(), "sf.close.dst"),
            llvm::MaybeAlign(static_cast<unsigned>(falign)),
            emit_sf_offset_ptr(this_sf, fsum.closed_src_offsets[i], "sf.close.src"),
            llvm::MaybeAlign(static_cast<unsigned>(falign)),
            llvm::ConstantInt::get(i64_ty_, sub_sl->size));
    }
}

llvm::Function* HybridLowerer::get_or_emit_sf_proto_fn(
    int32_t frame_id,
    const Ast::Expr* block_expr,
    uint32_t cp_fid,
    const Ast::ExprPtr& body,
    int32_t sret_shape_id,
    bool is_block_body,
    bool omit_break_flag,
    bool void_block_body) {
    const int32_t body_pid = (analysis_.index && body) ? analysis_.index->ast_proto_id(body.get()).value_or(0) : 0;
    std::string key = std::to_string(frame_id) + (is_block_body ? (void_block_body ? ":BV:" : ":B:") : ":P:")
        + std::to_string(sret_shape_id) + ":" + (omit_break_flag ? "1:" : "0:") + std::to_string(body_pid);

    if (auto it = sf_proto_fn_cache_.find(key); it != sf_proto_fn_cache_.end()) {
        return it->second;
    }

    const unsigned sf_arg_idx = (sret_shape_id > 0) ? 3u : 2u;
    std::vector<llvm::Type*> param_tys;
    param_tys.reserve(sf_arg_idx + 1);
    param_tys.push_back(ptr_ty_); // arg 0: ctx
    param_tys.push_back(ptr_ty_); // arg 1: out_is_break
    if (sret_shape_id > 0) {
        param_tys.push_back(ptr_ty_); // arg 2: out_val (sret)
    }
    param_tys.push_back(ptr_ty_); // this_sf

    llvm::Type* ret_ty = (sret_shape_id > 0 || void_block_body) ? void_ty_ : static_cast<llvm::Type*>(lang_val_ty_);
    auto* fn_ty = llvm::FunctionType::get(ret_ty, param_tys, false);
    uint32_t dup_idx = sf_proto_name_count_[body_pid]++;
    std::string fn_name = (body_pid > 0)
        ? (dup_idx == 0 ? ("lang_sf_proto_" + std::to_string(body_pid))
                        : ("lang_sf_proto_" + std::to_string(body_pid) + "_f" + std::to_string(frame_id)))
        : ("lang_sf_proto_synth_" + std::to_string(synth_fn_counter_++));
    auto* fn = llvm::Function::Create(fn_ty, llvm::Function::InternalLinkage, fn_name, &mod_);
    fn->getArg(0)->setName("ctx");
    fn->getArg(1)->setName("out_is_break");
    if (sret_shape_id > 0) {
        fn->getArg(2)->setName("out_val");
    }
    fn->getArg(sf_arg_idx)->setName("this_sf");

    // Forward-register before lowering body so self- and mutual-recursive calls hit the cache.
    sf_proto_fn_cache_.emplace(std::move(key), fn);

    {
        FnScopeGuard guard(*this, fn, /*init_break_flag=*/!omit_break_flag, sret_shape_id);
        fn_ctx_.cur_sf_id = frame_id;
        fn_ctx_.cur_sf_block_expr = block_expr;
        fn_ctx_.cur_sf_cp_fid = cp_fid;
        fn_ctx_.cur_sf_ptr = fn->getArg(sf_arg_idx);
        fn_ctx_.omit_break_store = omit_break_flag;
        auto result = lower_expr(body, is_block_body ? EvalCtx::Discard : EvalCtx::Tail);
        if (result.has_value() && !builder_.GetInsertBlock()->getTerminator()) {
            emit_fn_return(0, *result, /*skip_sret_store=*/is_block_body);
        }
    }
    return fn;
}

std::optional<LoweredVal> HybridLowerer::emit_call_sf_proto(
    llvm::Function* sf_fn,
    int32_t sret_shape_id,
    llvm::Value* this_sf_ptr,
    bool propagate_break,
    bool omit_break_arg,
    bool void_ret,
    EvalCtx eval_ctx) {
    if (eval_ctx == EvalCtx::Tail && propagate_break && !omit_break_arg && !fn_ctx_.omit_break_store &&
        !void_ret && sret_shape_id == fn_ctx_.sret_shape_id &&
        sf_fn->getFunctionType() == current_fn()->getFunctionType()) {
        if (fn_ctx_.scratch_ops_counter > 0) {
            builder_.CreateCall(
                rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, ptr_ty_}),
                {rt_ctx_arg(), get_or_create_entry_mark()});
        }
        std::vector<llvm::Value*> call_args;
        call_args.reserve(sret_shape_id > 0 ? 4u : 3u);
        call_args.push_back(rt_ctx_arg());
        call_args.push_back(out_is_break_arg());
        if (sret_shape_id > 0) {
            call_args.push_back(current_fn()->getArg(2));
        }
        call_args.push_back(this_sf_ptr);
        llvm::CallInst* ci = builder_.CreateCall(sf_fn, call_args);
        ci->setTailCall(true);
        if (sret_shape_id > 0) {
            builder_.CreateRetVoid();
        } else {
            builder_.CreateRet(ci);
        }
        return std::nullopt;
    }

    std::vector<llvm::Value*> call_args;
    call_args.reserve(sret_shape_id > 0 ? 4u : 3u);
    call_args.push_back(rt_ctx_arg());
    call_args.push_back(omit_break_arg
        ? static_cast<llvm::Value*>(llvm::PoisonValue::get(ptr_ty_))
        : static_cast<llvm::Value*>(get_or_create_sub_brk_slot()));

    llvm::AllocaInst* sret_alloca = nullptr;
    if (sret_shape_id > 0) {
        sret_alloca = create_entry_alloca(llvm_type_for_shape(sret_shape_id), "sf.ret");
        call_args.push_back(sret_alloca);
    }
    call_args.push_back(this_sf_ptr);

    llvm::Value* raw_res = builder_.CreateCall(sf_fn, call_args);
    LoweredVal res = (sret_shape_id > 0)
        ? LoweredVal(TypedVal{sret_shape_id, sret_alloca})
        : LoweredVal(DynVal{void_ret ? static_cast<llvm::Value*>(llvm::UndefValue::get(lang_val_ty_)) : raw_res});
    if (sret_shape_id == 0 && !void_ret) {
        ++fn_ctx_.scratch_ops_counter;
    }
    if (propagate_break) {
        return emit_check_sub_break(res);
    }
    return res;
}

llvm::Value* HybridLowerer::emit_static_block_placed(
    const Ast::BuiltinExpr& /*b*/,
    const Ast::Expr* block_expr,
    const Ast::ExprPtr& body,
    llvm::ArrayRef<LoweredVal> seed_args,
    llvm::Value* dst_ptr,
    int32_t parent_target_shape_id,
    bool use_alloca,
    llvm::Value* dyn_is_mut,
    ScratchScope* args_sc) {
    const int32_t b_id = *analysis_.index->expr_id(block_expr);
    const Opt::FrameSummary& fsum = *cp_->frame(block_expr);
    const uint64_t body_size = std::max<uint64_t>(1, fsum.body_size);
    const uint64_t body_align = fsum.body_align ? fsum.body_align : 1;

    llvm::Value* this_sf = nullptr;
    if (use_alloca) {
        auto* arr_ty = llvm::ArrayType::get(i8_ty_, body_size);
        llvm::AllocaInst* frame_alloca = create_entry_alloca(arr_ty, ("sf.alloca." + std::to_string(b_id)).c_str());
        frame_alloca->setAlignment(llvm::Align(body_align));
        this_sf = frame_alloca;
    } else {
        // Pass nullptr open_shape: static frames materialize #this lazily from cp_ snapshots (RFC-006).
        this_sf = builder_.CreateCall(
            rt_fn("lang_rt_push_static_frame", ptr_ty_, {ptr_ty_, i64_ty_, i64_ty_, ptr_ty_}),
            {rt_ctx_arg(),
             llvm::ConstantInt::get(i64_ty_, body_size),
             llvm::ConstantInt::get(i64_ty_, body_align),
             llvm::ConstantPointerNull::get(ptr_ty_)},
            ("sf.frame." + std::to_string(b_id)).c_str());
    }

    // Store pre-evaluated seeds into exact offsets/shapes computed by AstConstProp::eval_block.
    // Never silently skip a seed: leaving a static-frame seed slot uninitialized causes UB.
    const size_t num_seeds = seed_args.size() / 3;
    if (fsum.seed_offsets.size() != num_seeds || fsum.seed_shapes.size() != num_seeds) {
        throw std::runtime_error("LlvmBackend: static frame seed metadata count mismatch");
    }
    for (size_t seed_idx = 0; seed_idx < num_seeds; ++seed_idx) {
        const Runtime::ShapeLayout* sl = fsum.seed_shapes[seed_idx];
        if (!sl) {
            throw std::runtime_error("LlvmBackend: static frame seed missing ShapeLayout");
        }
        emit_store_lowered_to_ptr(
            emit_sf_offset_ptr(this_sf, fsum.seed_offsets[seed_idx], "sf.seed"),
            intern_cp_shape(sl),
            seed_args[seed_idx * 3 + 1]);
    }

    const int32_t sret_shape_id = fsum.break_shape
        ? intern_cp_shape(fsum.break_shape)
        : 0;
    const bool always_breaks = analysis_.frame_always_breaks_by_id(b_id);
    const bool void_block_body = !always_breaks && sret_shape_id == 0 && !fsum.has_break;
    const bool omit_break = always_breaks || void_block_body;
    llvm::Function* sf_fn = get_or_emit_sf_proto_fn(
        b_id, block_expr, fsum.frame_id, body, sret_shape_id,
        /*is_block_body=*/true, /*omit_break_flag=*/omit_break, /*void_block_body=*/void_block_body);

    if (args_sc) {
        args_sc->reset_now();
    }

    // Call @lang_sf_proto_<N> with propagate_break=false: this #block absorbs any #break.
    LoweredVal break_val = *emit_call_sf_proto(
        sf_fn, sret_shape_id, this_sf, /*propagate_break=*/false,
        /*omit_break_arg=*/omit_break, /*void_ret=*/void_block_body);

    auto emit_finish_brk = [&]() -> llvm::Value* {
        if (use_alloca) {
            if (fn_ctx_.cur_sf_id > 0) {
                const int32_t copy_sh = (sret_shape_id > 0) ? sret_shape_id : parent_target_shape_id;
                emit_store_lowered_to_ptr(dst_ptr, copy_sh, break_val);
                return llvm::UndefValue::get(lang_val_ty_);
            }
            llvm::Value* bval = materialize_dyn(break_val);
            ++fn_ctx_.scratch_ops_counter;
            return builder_.CreateCall(
                rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg(), bval, dyn_is_mut});
        }
        if (fn_ctx_.cur_sf_id > 0) {
            const int32_t copy_sh = (sret_shape_id > 0) ? sret_shape_id : parent_target_shape_id;
            emit_store_lowered_to_ptr(dst_ptr, copy_sh, break_val);
            builder_.CreateCall(rt_fn("lang_rt_pop_frame", void_ty_, {ptr_ty_}), {rt_ctx_arg()});
            return llvm::UndefValue::get(lang_val_ty_);
        }
        llvm::Value* bval = materialize_dyn(break_val);
        ++fn_ctx_.scratch_ops_counter;
        return builder_.CreateCall(
            rt_fn("lang_rt_finish_frame_break", lang_val_ty_, {ptr_ty_, lang_val_ty_, ptr_ty_}),
            {rt_ctx_arg(), bval, dst_ptr});
    };

    if (always_breaks) {
        return emit_finish_brk();
    }

    auto emit_finish_ft = [&]() -> llvm::Value* {
        if (!fsum.closed_shape) {
            throw std::runtime_error("LlvmBackend: static frame missing FrameSummary::closed_shape");
        }
        llvm::GlobalVariable* closed_gv = emit_static_shape_gv(
            Runtime::reify_shape(cp_->rt->symbols, fsum.closed_shape));
        if (use_alloca) {
            if (fn_ctx_.cur_sf_id > 0) {
                emit_alloca_frame_close(this_sf, fsum, dst_ptr);
                return llvm::UndefValue::get(lang_val_ty_);
            }
            llvm::Value* tmp_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
            if (fsum.closed_shape->size > 0) {
                auto* tmp_ty = llvm::ArrayType::get(i8_ty_, fsum.closed_shape->size);
                llvm::AllocaInst* tmp = create_entry_alloca(tmp_ty, "sf.close.tmp");
                tmp->setAlignment(llvm::Align(fsum.closed_shape->align ? fsum.closed_shape->align : 1));
                emit_alloca_frame_close(this_sf, fsum, tmp);
                tmp_ptr = tmp;
            }
            llvm::Value* closed_val = make_lang_val(builder_.CreatePtrToInt(closed_gv, i64_ty_), tmp_ptr);
            ++fn_ctx_.scratch_ops_counter;
            return builder_.CreateCall(
                rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg(), closed_val, dyn_is_mut});
        }
        if (fn_ctx_.cur_sf_id > 0) {
            emit_alloca_frame_close(this_sf, fsum, dst_ptr);
            builder_.CreateCall(rt_fn("lang_rt_pop_frame", void_ty_, {ptr_ty_}), {rt_ctx_arg()});
            return llvm::UndefValue::get(lang_val_ty_);
        }
        llvm::Value* offs_ptr = emit_u64_array_global(fsum.closed_src_offsets, ".sf.offs");
        return builder_.CreateCall(
            rt_fn("lang_rt_finish_static_frame_close", lang_val_ty_, {ptr_ty_, ptr_ty_, i32_ty_, ptr_ty_, ptr_ty_}),
            {rt_ctx_arg(),
             closed_gv,
             llvm::ConstantInt::get(i32_ty_, static_cast<uint32_t>(fsum.closed_src_offsets.size())),
             offs_ptr,
             dst_ptr});
    };

    if (void_block_body) {
        return emit_finish_ft();
    }

    // Body may break or fall through: branch on sub_brk (1 -> break exit, 0 -> closed struct exit).
    llvm::Value* brk_flag = builder_.CreateLoad(i8_ty_, get_or_create_sub_brk_slot());
    llvm::Value* did_break = builder_.CreateICmpNE(brk_flag, llvm::ConstantInt::get(i8_ty_, 0), "sf.did_brk");

    auto* brk_bb = llvm::BasicBlock::Create(ctx_, "sf.brk", current_fn());
    auto* ft_bb = llvm::BasicBlock::Create(ctx_, "sf.ft", current_fn());
    auto* merge_bb = llvm::BasicBlock::Create(ctx_, "sf.merge", current_fn());
    builder_.CreateCondBr(did_break, brk_bb, ft_bb);

    builder_.SetInsertPoint(brk_bb);
    llvm::Value* placed_brk = emit_finish_brk();
    llvm::BasicBlock* brk_end = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(ft_bb);
    llvm::Value* placed_ft = emit_finish_ft();
    llvm::BasicBlock* ft_end = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(merge_bb);
    if (fn_ctx_.cur_sf_id > 0) {
        return nullptr;
    }
    llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "sf.placed");
    phi->addIncoming(placed_brk, brk_end);
    phi->addIncoming(placed_ft, ft_end);
    return phi;
}

std::optional<LoweredVal> HybridLowerer::emit_block_unified(
    const Ast::BuiltinExpr& b,
    const Ast::Expr* expr) {
    // 0. Resolve static/direct monomorphic target before lowering arg 0 so pure `#proto(desc)`
    //    doesn't emit a dead `@lang_rt_proto_from_desc_addr` or unused `@lang_proto_N` wrapper.
    bool child_is_static = false;
    bool has_direct_proto = false;
    Ast::ExprPtr static_body;
    int32_t resolved_pid = 0;
    auto can_resolve_direct = [&](int32_t pid) {
        const Ast::AstValue* av = lookup_proto_val(pid);
        if (!av) return false;
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) return ap->ast != nullptr;
        return std::holds_alternative<Ast::IntrinsicVal>(av->data);
    };
    if (auto pid = analysis_.monomorphic_block_proto(expr)) {
        resolved_pid = *pid;
        if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                if (analysis_.is_static_frame(expr) && cp_ && cp_->frame(expr)) {
                    child_is_static = true;
                    static_body = ap->ast;
                }
            }
        }
        if (!child_is_static) {
            has_direct_proto = can_resolve_direct(*pid);
        }
    } else if (auto pid = try_syntactic_proto_id(b.args[0].get())) {
        resolved_pid = *pid;
        has_direct_proto = can_resolve_direct(*pid);
    }

    // 1. Evaluate all #block arguments strictly left-to-right in parent context.
    ScratchScope args_sc(*this);
    std::optional<LoweredVal> proto_lv;
    if (child_is_static || has_direct_proto) {
        if (!emit_proto_expr_side_effects(b.args[0])) return std::nullopt;
    } else {
        proto_lv = lower_expr(b.args[0]);
        if (!proto_lv) return std::nullopt;
    }
    auto mut_lv = lower_expr(b.args[1]);
    if (!mut_lv) return std::nullopt;

    std::vector<LoweredVal> seed_args;
    seed_args.reserve(b.args.size() > 2 ? b.args.size() - 2 : 0);
    for (size_t i = 2; i < b.args.size(); ++i) {
        auto sv = lower_expr(b.args[i]);
        if (!sv) return std::nullopt;
        seed_args.push_back(*sv);
    }

    // 2. Parent side (orthogonal to child): resolve dst_ptr from cp_ SymbolicSlot.
    const Opt::SymbolicSlot* parent_ss = nullptr;
    llvm::Value* dst_ptr = nullptr;
    if (fn_ctx_.cur_sf_id > 0) {
        if (const Opt::AbstractValue* av = cp_expr_summary(expr)) {
            parent_ss = std::get_if<Opt::SymbolicSlot>(&av->data);
        }
        if (!parent_ss || parent_ss->frame_id != fn_ctx_.cur_sf_cp_fid) {
            throw std::runtime_error("LlvmBackend: missing SymbolicSlot for #block in static frame");
        }
        dst_ptr = emit_sf_offset_ptr(fn_ctx_.cur_sf_ptr, parent_ss->offset, "sf.blk.dst");
    }

    // 2b. Fast path: pure scalar intrinsic (direct or 1-line p_eval_op trampoline) bypasses
    //     frame push/pop, seed packing, lang_rt_this, lang_bc_field, and lang_rt_deref.
    if (resolved_pid > 0 && (fn_ctx_.cur_sf_id <= 0 || (parent_ss && parent_ss->target_shape))) {
        if (auto intr_res = try_emit_direct_intrinsic_block(b, resolved_pid, seed_args)) {
            if (fn_ctx_.cur_sf_id > 0) {
                const int32_t dst_sh = intern_cp_shape(parent_ss->target_shape);
                emit_store_lowered_to_ptr(dst_ptr, dst_sh, *intr_res);
                args_sc.reset_now();
                return StaticPlace{
                    fn_ctx_.cur_sf_id, parent_ss->offset, dst_sh,
                    parent_ss->mutability, /*is_frame=*/false, /*is_subfield=*/false, fn_ctx_.cur_sf_ptr, nullptr,
                };
            }
            llvm::Value* dyn_is_mut = emit_read_i8(*mut_lv);
            llvm::Value* placed = materialize_dyn(*intr_res);
            // Copy off the scratch stack onto the current frame before args_sc resets.
            llvm::Value* slot_ptr = builder_.CreateCall(
                rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                {rt_ctx_arg(), placed, dyn_is_mut});
            args_sc.reset_now();
            return DynVal{slot_ptr};
        }
    }

    bool child_uses_alloca = false;
    if (child_is_static) {
        const Opt::FrameSummary& fsum = *cp_->frame(expr);
        const int32_t b_id = *analysis_.index->expr_id(expr);
        child_uses_alloca = analysis_.is_static_frame_alloca_by_id(b_id) &&
                            !fsum.frame_escaped &&
                            fsum.body_size <= kMaxAllocaFrameBytes;
    }

    if (fn_ctx_.cur_sf_id <= 0 && !child_uses_alloca) {
        dst_ptr = builder_.CreateCall(
            rt_fn("lang_rt_frame_stack_mark", ptr_ty_, {ptr_ty_}),
            {rt_ctx_arg()});
    }

    // 3. Child side (orthogonal to parent): execute child and place result at dst_ptr.
    llvm::Value* placed_val = nullptr;
    llvm::Value* dyn_is_mut = (fn_ctx_.cur_sf_id > 0) ? nullptr : emit_read_i8(*mut_lv);
    if (child_is_static) {
        const int32_t parent_target_sh = (fn_ctx_.cur_sf_id > 0) ? intern_cp_shape(parent_ss->target_shape) : 0;
        placed_val = emit_static_block_placed(
            b, expr, static_body, seed_args, dst_ptr, parent_target_sh,
            child_uses_alloca, dyn_is_mut, &args_sc);
    } else {
        llvm::Function* direct_fn = has_direct_proto ? resolve_direct_proto_fn(resolved_pid) : nullptr;
        llvm::Value* target_fn = direct_fn
            ? static_cast<llvm::Value*>(direct_fn)
            : emit_unbox_proto_fn(*proto_lv, "#block: first argument must be a Prototype");
        PackedBlockSeeds packed = emit_pack_block_seeds(seed_args);
        ++fn_ctx_.scratch_ops_counter;
        placed_val = builder_.CreateCall(
            rt_fn("lang_rt_block_fn", lang_val_ty_,
                  {ptr_ty_, ptr_ty_, i32_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
            {rt_ctx_arg(), target_fn, packed.count, packed.syms, packed.vals, packed.muts, dst_ptr});
    }

    // 4. Parent side fatptr wrap (orthogonal to child).
    if (fn_ctx_.cur_sf_id > 0) {
        return StaticPlace{
            fn_ctx_.cur_sf_id, parent_ss->offset, intern_cp_shape(parent_ss->target_shape),
            parent_ss->mutability, /*is_frame=*/false, /*is_subfield=*/false, fn_ctx_.cur_sf_ptr, nullptr,
        };
    }
    if (child_uses_alloca) {
        return DynVal{placed_val};
    }

    ++fn_ctx_.scratch_ops_counter;
    return DynVal{builder_.CreateCall(
        rt_fn("lang_rt_register_live_slot", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
        {rt_ctx_arg(), placed_val, dyn_is_mut})};
}

std::optional<LoweredVal> HybridLowerer::emit_monomorphic_proto_in_static_frame(
    int32_t proto_id, const Ast::Expr* call_expr, EvalCtx eval_ctx) {
    const Ast::AstValue* av = lookup_proto_val(proto_id);
    if (!av) return std::nullopt;
    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
        const Runtime::ShapeLayout* prev_shape = fn_ctx_.cur_intr_shape;
        fn_ctx_.cur_intr_shape = cp_ ? cp_->intrinsic_frame(fn_ctx_.cur_sf_cp_fid, call_expr) : nullptr;
        LoweredVal out = emit_intrinsic_body(*iv);
        fn_ctx_.cur_intr_shape = prev_shape;
        return out;
    }
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
        if (!ap->ast) return std::nullopt;
        const int32_t sret_shape_id = compute_proto_sret_shape(fn_ctx_.cur_sf_block_expr, ap->ast.get());
        llvm::Function* sf_fn = get_or_emit_sf_proto_fn(
            fn_ctx_.cur_sf_id, fn_ctx_.cur_sf_block_expr, fn_ctx_.cur_sf_cp_fid, ap->ast, sret_shape_id);
        return emit_call_sf_proto(sf_fn, sret_shape_id, fn_ctx_.cur_sf_ptr, /*propagate_break=*/true,
                                  /*omit_break_arg=*/false, /*void_ret=*/false, eval_ctx);
    }
    return std::nullopt;
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
