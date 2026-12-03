#include "LlvmLowerer.h"

#if defined(LANG_HAS_LLVM)

#include <algorithm>
#include <stdexcept>

namespace reverSilly::Lang::Backend::Detail {

const HybridLowerer::StaticFrameLayout& HybridLowerer::get_or_create_static_frame_layout(int32_t frame_id) {
    if (auto it = sf_layout_cache_.find(frame_id); it != sf_layout_cache_.end()) {
        return it->second;
    }

    StaticFrameLayout layout;
    layout.frame_id = frame_id;
    layout.max_align = 1;

    std::vector<std::pair<int32_t, int32_t>> sorted_slots;
    if (auto it = analysis_.frame_static_slots.find(frame_id); it != analysis_.frame_static_slots.end()) {
        sorted_slots = it->second;
    }
    std::sort(sorted_slots.begin(), sorted_slots.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });

    uint64_t cur_off = 0;
    for (const auto& [sym_id, shape_id] : sorted_slots) {
        const Ast::AstShape* sh = analysis_.shape_layout(shape_id);
        if (!sh) continue;

        StaticSlotLayout sl;
        sl.sym_id = sym_id;
        sl.shape_id = shape_id;
        sl.name = std::string(analysis_.index->sym_name(sym_id));
        sl.size = sh->size;
        sl.align = sh->align ? sh->align : 1;
        sl.mutability = 1;
        sl.llvm_ty = llvm_type_for_shape(shape_id);
        sl.scalar_ty = scalar_ty_for_builtin_shape(shape_id);
        if (sl.align > layout.max_align) layout.max_align = sl.align;

        cur_off = align_up(cur_off, sl.align);
        sl.offset = cur_off;
        cur_off += sl.size;

        const size_t idx = layout.slots.size();
        layout.sym_id_to_idx.emplace(sl.sym_id, idx);
        layout.sym_name_to_idx.emplace(sl.name, static_cast<int32_t>(idx));
        layout.slots.push_back(std::move(sl));
    }

    // Unified flat open-frame layout: all seeded & bound slots start at offset 0 (no negative header).
    layout.body_size = std::max<uint64_t>(1, align_up(cur_off, layout.max_align));
    layout.alloc_size = layout.body_size;

    auto [ins_it, _] = sf_layout_cache_.emplace(frame_id, std::move(layout));
    return ins_it->second;
}

const HybridLowerer::StaticSlotLayout* HybridLowerer::find_static_slot(int32_t frame_id, int32_t sym_id) {
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(frame_id);
    auto it = layout.sym_id_to_idx.find(sym_id);
    return (it != layout.sym_id_to_idx.end()) ? &layout.slots[it->second] : nullptr;
}

const HybridLowerer::StaticSlotLayout* HybridLowerer::find_current_static_slot_by_name(std::string_view slot_name) {
    if (fn_ctx_.cur_sf_id <= 0) return nullptr;
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(fn_ctx_.cur_sf_id);
    auto nit = layout.sym_name_to_idx.find(slot_name);
    return (nit != layout.sym_name_to_idx.end()) ? &layout.slots[static_cast<size_t>(nit->second)] : nullptr;
}

llvm::Value* HybridLowerer::emit_sf_slot_ptr(llvm::Value* frame_ptr, const StaticSlotLayout& sl) {
    if (sl.offset == 0) return frame_ptr;
    return builder_.CreateInBoundsGEP(
        i8_ty_, frame_ptr, llvm::ConstantInt::get(i64_ty_, sl.offset), ("sf." + sl.name).c_str());
}

llvm::Value* HybridLowerer::emit_static_place_ptr(const StaticPlace& place) {
    llvm::Value* base_ptr = place.frame_ptr;
    if (!base_ptr) {
        throw std::runtime_error("LlvmBackend: StaticPlace has null frame_ptr");
    }
    if (place.is_frame || place.byte_offset == 0) {
        return base_ptr;
    }
    return builder_.CreateInBoundsGEP(
        i8_ty_, base_ptr, llvm::ConstantInt::get(i64_ty_, place.byte_offset));
}

TypedVal HybridLowerer::emit_load_static_place(const StaticPlace& place) {
    const Ast::AstShape* sh = analysis_.shape_layout(place.target_shape_id);
    llvm::Type* ty = llvm_type_for_shape(place.target_shape_id);
    llvm::AllocaInst* dst = create_entry_alloca(ty, "sf.val");
    if (sh && sh->size > 0) {
        const uint64_t align = sh->align ? sh->align : 1;
        llvm::Value* src_ptr = emit_static_place_ptr(place);
        if (llvm::Type* sty = scalar_ty_for_builtin_shape(place.target_shape_id)) {
            llvm::Value* sv = builder_.CreateLoad(sty, src_ptr);
            builder_.CreateStore(sv, dst);
        } else {
            builder_.CreateMemCpy(
                dst, llvm::MaybeAlign(static_cast<unsigned>(align)),
                src_ptr, llvm::MaybeAlign(static_cast<unsigned>(align)),
                llvm::ConstantInt::get(i64_ty_, sh->size));
        }
    }
    return TypedVal{place.target_shape_id, dst};
}

void HybridLowerer::emit_store_static_place(const StaticPlace& place, const LoweredVal& val) {
    const Ast::AstShape* sh = analysis_.shape_layout(place.target_shape_id);
    if (!sh || sh->size == 0) return;
    llvm::Value* dst_ptr = emit_static_place_ptr(place);
    emit_store_lowered_to_ptr(dst_ptr, place.target_shape_id, val);
}

std::optional<StaticPlace> HybridLowerer::try_step_static_field(
    const StaticPlace& base, std::string_view field_name) {
    if (base.is_frame) {
        const StaticFrameLayout& layout = get_or_create_static_frame_layout(base.frame_id);
        auto nit = layout.sym_name_to_idx.find(field_name);
        if (nit == layout.sym_name_to_idx.end()) return std::nullopt;
        const StaticSlotLayout& sl = layout.slots[static_cast<size_t>(nit->second)];
        uint8_t mut = sl.mutability;
        if (fn_ctx_.cur_sf_id == base.frame_id) {
            if (auto mit = fn_ctx_.cur_sf_slot_mut.find(sl.sym_id); mit != fn_ctx_.cur_sf_slot_mut.end()) {
                mut = mit->second;
            }
        }
        return StaticPlace{
            base.frame_id,
            sl.offset,
            sl.sym_id,
            sl.shape_id,
            mut,
            /*is_frame=*/false,
            /*is_subfield=*/false,
            base.frame_ptr,
        };
    }

    const Ast::AstShape* cur_sh = analysis_.shape_layout(base.target_shape_id);
    if (!cur_sh) return std::nullopt;
    for (const auto& f : cur_sh->fields) {
        if (f.name == field_name) {
            const int32_t child_sh_id = analysis_.index->shapes_mut().intern(f.shape);
            return StaticPlace{
                base.frame_id,
                base.byte_offset + f.offset,
                base.sym_id,
                child_sh_id,
                static_cast<uint8_t>((base.mutability && f.mutability) ? 1 : 0),
                /*is_frame=*/false,
                /*is_subfield=*/true,
                base.frame_ptr,
            };
        }
    }
    return std::nullopt;
}

llvm::Value* HybridLowerer::emit_read_slot_data_ptr(std::string_view slot_name) {
    if (const StaticSlotLayout* slot = find_current_static_slot_by_name(slot_name)) {
        return emit_sf_slot_ptr(fn_ctx_.cur_sf_ptr, *slot);
    }
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* self_ptr = builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg()});
    llvm::Value* sym_val = emit_make_sym(slot_name);
    llvm::Value* f_ptr = builder_.CreateCall(
        rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
        {rt_ctx_arg(), self_ptr, sym_val});
    llvm::Value* v = builder_.CreateCall(
        rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
        {rt_ctx_arg(), f_ptr});
    return scratch_data_ptr(builder_.CreateExtractValue(v, {1}));
}

llvm::Value* HybridLowerer::emit_read_slot_scalar(std::string_view slot_name, llvm::Type* ty) {
    return builder_.CreateLoad(ty, emit_read_slot_data_ptr(slot_name));
}

llvm::Value* HybridLowerer::emit_read_slot_dyn_val(std::string_view slot_name) {
    if (const StaticSlotLayout* slot = find_current_static_slot_by_name(slot_name)) {
        StaticPlace place{
            fn_ctx_.cur_sf_id,
            slot->offset,
            slot->sym_id,
            slot->shape_id,
            slot->mutability,
            /*is_frame=*/false,
            /*is_subfield=*/false,
            fn_ctx_.cur_sf_ptr,
        };
        return materialize_dyn(emit_load_static_place(place));
    }
    ++fn_ctx_.scratch_ops_counter;
    llvm::Value* self_ptr = builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg()});
    llvm::Value* sym_val = emit_make_sym(slot_name);
    llvm::Value* f_ptr = builder_.CreateCall(
        rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
        {rt_ctx_arg(), self_ptr, sym_val});
    return builder_.CreateCall(
        rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
        {rt_ctx_arg(), f_ptr});
}

const Ast::AstValue* HybridLowerer::lookup_proto_val(int32_t proto_id) const {
    return analysis_.index ? analysis_.index->value(proto_id) : nullptr;
}

llvm::Function* HybridLowerer::get_or_emit_sf_proto_fn(
    int32_t frame_id,
    const Ast::ExprPtr& body,
    int32_t sret_shape_id,
    bool is_block_body) {
    const int32_t body_pid = (analysis_.index && body) ? analysis_.index->ast_proto_id(body.get()).value_or(0) : 0;
    const uint64_t body_sid = static_cast<uint64_t>(body_pid);
    std::string key = std::to_string(frame_id);
    key.push_back(':');
    key.push_back(is_block_body ? 'B' : 'P');
    key.push_back(':');
    key += std::to_string(sret_shape_id);
    key.push_back(':');
    key += std::to_string(body_sid);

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

    llvm::Type* ret_ty = (sret_shape_id > 0) ? void_ty_ : static_cast<llvm::Type*>(lang_val_ty_);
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
        FnScopeGuard guard(*this, fn, /*init_break_flag=*/true, sret_shape_id);
        fn_ctx_.cur_sf_id = frame_id;
        fn_ctx_.cur_sf_ptr = fn->getArg(sf_arg_idx);
        auto result = lower_expr(body);
        if (result.has_value() && !builder_.GetInsertBlock()->getTerminator()) {
            emit_fn_return(0, *result, /*skip_sret_store=*/is_block_body);
        }
    }
    return fn;
}

LoweredVal HybridLowerer::emit_call_sf_proto(
    llvm::Function* sf_fn,
    int32_t sret_shape_id,
    llvm::Value* this_sf_ptr,
    bool propagate_break) {
    std::vector<llvm::Value*> call_args;
    call_args.reserve(sret_shape_id > 0 ? 4u : 3u);
    call_args.push_back(rt_ctx_arg());
    call_args.push_back(get_or_create_sub_brk_slot());

    llvm::AllocaInst* sret_alloca = nullptr;
    if (sret_shape_id > 0) {
        sret_alloca = create_entry_alloca(llvm_type_for_shape(sret_shape_id), "sf.ret");
        call_args.push_back(sret_alloca);
    }
    call_args.push_back(this_sf_ptr);

    llvm::Value* raw_res = builder_.CreateCall(sf_fn, call_args);
    LoweredVal res = (sret_shape_id > 0)
        ? LoweredVal(TypedVal{sret_shape_id, sret_alloca})
        : LoweredVal(DynVal{raw_res});
    if (sret_shape_id == 0) {
        ++fn_ctx_.scratch_ops_counter;
    }
    if (propagate_break) {
        return emit_check_sub_break(res);
    }
    return res;
}

std::optional<LoweredVal> HybridLowerer::emit_static_block_call(
    const Ast::BuiltinExpr& b, const Ast::Expr* block_expr, const Ast::ExprPtr& body) {
    const int32_t b_id = *analysis_.index->expr_id(block_expr);
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(b_id);

    // Evaluate all (sym_i, val_i, mut_i) seeds in parent context before entering child frame.
    struct EvalSeed {
        const StaticSlotLayout* slot;
        LoweredVal val;
    };
    std::vector<EvalSeed> eval_seeds;
    for (size_t i = 2; i + 2 < b.args.size(); i += 3) {
        if (!lower_expr(b.args[i])) return std::nullopt;
        auto val = lower_expr(b.args[i + 1]);
        if (!val) return std::nullopt;
        if (!lower_expr(b.args[i + 2])) return std::nullopt;
        if (auto sym_name = analysis_.expr_const_symbol(b.args[i].get())) {
            auto nit = layout.sym_name_to_idx.find(*sym_name);
            if (nit != layout.sym_name_to_idx.end()) {
                eval_seeds.push_back(EvalSeed{&layout.slots[static_cast<size_t>(nit->second)], *val});
            }
        }
    }

    auto* backing_ty = llvm::ArrayType::get(i8_ty_, layout.alloc_size);
    llvm::AllocaInst* backing = create_entry_alloca(backing_ty, ("sf.frame." + std::to_string(b_id)).c_str());
    backing->setAlignment(llvm::Align(layout.max_align));
    llvm::Value* this_sf = backing;

    for (const auto& seed : eval_seeds) {
        llvm::Value* slot_ptr = emit_sf_slot_ptr(this_sf, *seed.slot);
        emit_store_lowered_to_ptr(slot_ptr, seed.slot->shape_id, seed.val);
    }

    const int32_t sret_shape_id = analysis_.frame_break_sret_shape(b_id);
    llvm::Function* sf_fn = get_or_emit_sf_proto_fn(b_id, body, sret_shape_id, /*is_block_body=*/true);

    // Call @lang_sf_proto_<N> with propagate_break=false: this #block absorbs any #break.
    LoweredVal break_val = emit_call_sf_proto(sf_fn, sret_shape_id, this_sf, /*propagate_break=*/false);

    if (analysis_.frame_always_breaks_by_id(b_id)) {
        return break_val;
    }

    // Body may fall through: branch on sub_brk (1 -> break_val, 0 -> pack closed struct from this_sf).
    llvm::Value* brk_flag = builder_.CreateLoad(i8_ty_, get_or_create_sub_brk_slot());
    llvm::Value* did_break = builder_.CreateICmpNE(brk_flag, llvm::ConstantInt::get(i8_ty_, 0), "sf.did_brk");

    auto* brk_bb = llvm::BasicBlock::Create(ctx_, "sf.brk", current_fn());
    auto* ft_bb = llvm::BasicBlock::Create(ctx_, "sf.ft", current_fn());
    auto* merge_bb = llvm::BasicBlock::Create(ctx_, "sf.merge", current_fn());
    builder_.CreateCondBr(did_break, brk_bb, ft_bb);

    // Fallthrough path: construct closed struct TypedVal from this_sf.
    builder_.SetInsertPoint(ft_bb);
    const auto* ft = analysis_.frame_fallthrough_plan(b_id);
    LoweredVal ft_val = break_val;
    if (ft && ft->valid) {
        if (ft->fields.empty()) {
            ft_val = ConstAstVal{&unit_ast_val_};
        } else {
            Ast::AstShape closed_sh;
            closed_sh.size = ft->total_size;
            closed_sh.align = ft->total_align;
            closed_sh.fields.reserve(ft->fields.size());
            for (const auto& ff : ft->fields) {
                const Ast::AstShape* fsh = analysis_.shape_layout(ff.shape_id);
                closed_sh.fields.push_back(Ast::AstField{
                    ff.name, ff.offset, fsh ? *fsh : Ast::AstShape{}, ff.mutability});
            }
            const int32_t closed_sh_id = analysis_.index->shapes_mut().intern(closed_sh);
            llvm::AllocaInst* dst_alloca = create_entry_alloca(llvm_type_for_shape(closed_sh_id), "sf.closed");
            dst_alloca->setAlignment(llvm::Align(ft->total_align));
            if (ft->total_size > 0) {
                builder_.CreateMemSet(
                    dst_alloca, llvm::ConstantInt::get(i8_ty_, 0),
                    llvm::ConstantInt::get(i64_ty_, ft->total_size),
                    llvm::MaybeAlign(static_cast<unsigned>(ft->total_align)));
            }
            for (const auto& ff : ft->fields) {
                if (ff.size == 0) continue;
                const StaticSlotLayout& slot = layout.slots[layout.sym_id_to_idx.at(ff.sym_id)];
                llvm::Value* src_ptr = emit_sf_slot_ptr(this_sf, slot);
                llvm::Value* f_dst = (ff.offset == 0)
                    ? static_cast<llvm::Value*>(dst_alloca)
                    : builder_.CreateInBoundsGEP(
                          i8_ty_, dst_alloca, llvm::ConstantInt::get(i64_ty_, ff.offset));
                if (slot.scalar_ty) {
                    llvm::Value* sv = builder_.CreateLoad(slot.scalar_ty, src_ptr);
                    builder_.CreateStore(sv, f_dst);
                } else {
                    builder_.CreateMemCpy(
                        f_dst, llvm::MaybeAlign(static_cast<unsigned>(ff.align)),
                        src_ptr, llvm::MaybeAlign(static_cast<unsigned>(slot.align)),
                        llvm::ConstantInt::get(i64_ty_, ff.size));
                }
            }
            ft_val = TypedVal{closed_sh_id, dst_alloca};
        }
    }
    llvm::BasicBlock* ft_end = builder_.GetInsertBlock();
    return emit_join_lowered(brk_bb, break_val, ft_end, ft_val, merge_bb, "sf.res");
}

std::optional<LoweredVal> HybridLowerer::try_emit_static_block(
    const Ast::BuiltinExpr& b,
    const Ast::Expr* expr,
    bool unwrap_deref) {
    if (auto pid = analysis_.monomorphic_block_proto(expr)) {
        if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                auto bid = analysis_.index ? analysis_.index->expr_id(expr) : std::nullopt;
                bool can_lower = bid && analysis_.is_static_frame(expr);
                if (can_lower && !analysis_.frame_always_breaks_by_id(*bid)) {
                    const auto* ft = analysis_.frame_fallthrough_plan(*bid);
                    if (!ft || !ft->valid) can_lower = false;
                }
                if (can_lower) {
                    if (!lower_expr(b.args[0])) return std::nullopt;
                    auto mut_val = lower_expr(b.args[1]);
                    if (!mut_val) return std::nullopt;
                    auto out = emit_static_block_call(b, expr, ap->ast);
                    if (!out) return std::nullopt;
                    if (unwrap_deref) {
                        return out;
                    }
                    llvm::Value* is_mut = emit_read_i8(*mut_val);
                    llvm::Value* boxed_out = materialize_dyn(*out);
                    ++fn_ctx_.scratch_ops_counter;
                    return DynVal{builder_.CreateCall(
                        rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                        {rt_ctx_arg(), boxed_out, is_mut})};
                }
            }
        }
    }
    return std::nullopt;
}

std::optional<LoweredVal> HybridLowerer::emit_monomorphic_proto_in_static_frame(int32_t proto_id) {
    const Ast::AstValue* av = lookup_proto_val(proto_id);
    if (!av) return std::nullopt;
    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
        return emit_intrinsic_body(*iv);
    }
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
        if (!ap->ast) return std::nullopt;
        const int32_t sret_shape_id = analysis_.proto_sret_shape(fn_ctx_.cur_sf_id, proto_id);
        llvm::Function* sf_fn = get_or_emit_sf_proto_fn(fn_ctx_.cur_sf_id, ap->ast, sret_shape_id);
        return emit_call_sf_proto(sf_fn, sret_shape_id, fn_ctx_.cur_sf_ptr, /*propagate_break=*/true);
    }
    return std::nullopt;
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
