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
    uint64_t cur_off = 0;

    auto add_slot = [&](int32_t sym_id, int32_t shape_id, std::string name, uint8_t mut, int32_t anon_expr_id) {
        const Ast::AstShape* sh = analysis_.shape_layout(shape_id);
        if (!sh) return;

        StaticSlotLayout sl;
        sl.sym_id = sym_id;
        sl.shape_id = shape_id;
        sl.name = std::move(name);
        sl.size = sh->size;
        sl.align = sh->align ? sh->align : 1;
        sl.mutability = mut;
        sl.llvm_ty = llvm_type_for_shape(shape_id);
        sl.scalar_ty = scalar_ty_for_builtin_shape(shape_id);
        if (sl.align > layout.max_align) layout.max_align = sl.align;

        cur_off = align_up(cur_off, sl.align);
        sl.offset = cur_off;
        cur_off += sl.size;

        const size_t idx = layout.slots.size();
        if (sym_id != 0) {
            layout.sym_id_to_idx.emplace(sl.sym_id, idx);
            layout.sym_name_to_idx.emplace(sl.name, static_cast<int32_t>(idx));
        }
        if (anon_expr_id != 0) {
            layout.anon_expr_to_idx.emplace(anon_expr_id, idx);
        }
        layout.slots.push_back(std::move(sl));
    };

    // Lay out fallthrough surviving fields first in exact StaticFallthroughPlan order so
    // src_offsets are strictly ascending for two-pass in-place compaction (RFC-002 §2.3).
    std::unordered_set<int32_t> placed_syms;
    if (const auto* ft = analysis_.frame_fallthrough_plan(frame_id)) {
        for (const auto& ff : ft->fields) {
            add_slot(ff.sym_id, ff.shape_id, ff.name, ff.mutability, 0);
            placed_syms.insert(ff.sym_id);
        }
    }

    std::vector<std::pair<int32_t, int32_t>> sorted_slots;
    if (auto it = analysis_.frame_static_slots.find(frame_id); it != analysis_.frame_static_slots.end()) {
        sorted_slots = it->second;
    }
    std::sort(sorted_slots.begin(), sorted_slots.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    for (const auto& [sym_id, shape_id] : sorted_slots) {
        if (placed_syms.contains(sym_id)) continue;
        add_slot(sym_id, shape_id, std::string(analysis_.index->sym_name(sym_id)), 1, 0);
    }

    // Anonymous slots (#block / #allocate / #allocate_val not directly bound via #bind).
    for (const auto& as : analysis_.frame_anon_slots(frame_id)) {
        add_slot(0, as.shape_id, {}, 1, as.expr_id);
    }

    // Unified flat open-frame layout on frame_stack (real size; static ZST occupies 0B).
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

const HybridLowerer::StaticSlotLayout* HybridLowerer::find_static_anon_slot(int32_t frame_id, int32_t expr_id) {
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(frame_id);
    auto it = layout.anon_expr_to_idx.find(expr_id);
    return (it != layout.anon_expr_to_idx.end()) ? &layout.slots[it->second] : nullptr;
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
    return builder_.CreateExtractValue(v, {1});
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

llvm::Value* HybridLowerer::emit_static_block_placed(
    const Ast::BuiltinExpr& b,
    const Ast::Expr* block_expr,
    const Ast::ExprPtr& body,
    llvm::ArrayRef<LoweredVal> seed_args,
    llvm::Value* dst_ptr) {
    const int32_t b_id = *analysis_.index->expr_id(block_expr);
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(b_id);

    llvm::GlobalVariable* open_shape_gv = emit_sf_shape_gv(b_id);
    llvm::Value* this_sf = builder_.CreateCall(
        rt_fn("lang_rt_push_static_frame", ptr_ty_, {ptr_ty_, i64_ty_, i64_ty_, ptr_ty_}),
        {rt_ctx_arg(),
         llvm::ConstantInt::get(i64_ty_, layout.body_size),
         llvm::ConstantInt::get(i64_ty_, layout.max_align),
         open_shape_gv},
        ("sf.frame." + std::to_string(b_id)).c_str());

    // Store pre-evaluated seeds into the static frame slots on frame_stack.
    for (size_t i = 0; i + 2 < seed_args.size(); i += 3) {
        if (auto sym_name = analysis_.expr_const_symbol(b.args[2 + i].get())) {
            auto nit = layout.sym_name_to_idx.find(*sym_name);
            if (nit != layout.sym_name_to_idx.end()) {
                const StaticSlotLayout& slot = layout.slots[static_cast<size_t>(nit->second)];
                llvm::Value* slot_ptr = emit_sf_slot_ptr(this_sf, slot);
                emit_store_lowered_to_ptr(slot_ptr, slot.shape_id, seed_args[i + 1]);
            }
        }
    }

    const int32_t sret_shape_id = analysis_.frame_break_sret_shape(b_id);
    llvm::Function* sf_fn = get_or_emit_sf_proto_fn(b_id, body, sret_shape_id, /*is_block_body=*/true);

    // Call @lang_sf_proto_<N> with propagate_break=false: this #block absorbs any #break.
    LoweredVal break_val = emit_call_sf_proto(sf_fn, sret_shape_id, this_sf, /*propagate_break=*/false);

    auto emit_finish_brk = [&]() -> llvm::Value* {
        // Fast path: static parent + typed sret break_val -> pop child frame and store directly into
        // parent's pre-aligned static slot (zero scratch_stack round-trip).
        if (fn_ctx_.cur_sf_id > 0 && sret_shape_id > 0) {
            builder_.CreateCall(rt_fn("lang_rt_pop_frame", void_ty_, {ptr_ty_}), {rt_ctx_arg()});
            emit_store_lowered_to_ptr(dst_ptr, sret_shape_id, break_val);
            return llvm::UndefValue::get(lang_val_ty_);
        }
        llvm::Value* bval = materialize_dyn(break_val);
        ++fn_ctx_.scratch_ops_counter;
        return builder_.CreateCall(
            rt_fn("lang_rt_finish_frame_break", lang_val_ty_, {ptr_ty_, lang_val_ty_, ptr_ty_}),
            {rt_ctx_arg(), bval, dst_ptr});
    };

    if (analysis_.frame_always_breaks_by_id(b_id)) {
        return emit_finish_brk();
    }

    // Body may fall through: branch on sub_brk (1 -> finish_frame_break, 0 -> finish_static_frame_close).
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
    const auto* ft = analysis_.frame_fallthrough_plan(b_id);
    if (!ft || !ft->valid) {
        throw std::runtime_error("LlvmBackend: static frame missing valid StaticFallthroughPlan");
    }
    const Ast::AstShape* closed_sh = analysis_.shape_layout(ft->closed_shape_id);
    llvm::GlobalVariable* closed_gv = emit_static_shape_gv(closed_sh ? *closed_sh : Ast::AstShape{0, 1, {}});
    std::vector<uint64_t> src_offs;
    src_offs.reserve(ft->fields.size());
    for (const auto& ff : ft->fields) {
        const StaticSlotLayout& slot = layout.slots[layout.sym_id_to_idx.at(ff.sym_id)];
        src_offs.push_back(slot.offset);
    }
    llvm::Value* offs_ptr = emit_u64_array_global(src_offs, ".sf.offs");
    llvm::Value* placed_ft = builder_.CreateCall(
        rt_fn("lang_rt_finish_static_frame_close", lang_val_ty_, {ptr_ty_, ptr_ty_, i32_ty_, ptr_ty_, ptr_ty_}),
        {rt_ctx_arg(),
         closed_gv,
         llvm::ConstantInt::get(i32_ty_, static_cast<uint32_t>(src_offs.size())),
         offs_ptr,
         dst_ptr});
    llvm::BasicBlock* ft_end = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(merge_bb);
    llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "sf.placed");
    phi->addIncoming(placed_brk, brk_end);
    phi->addIncoming(placed_ft, ft_end);
    return phi;
}

std::optional<LoweredVal> HybridLowerer::emit_block_unified(
    const Ast::BuiltinExpr& b,
    const Ast::Expr* expr,
    const StaticSlotLayout* bound_slot) {
    // 1. Evaluate all #block arguments strictly left-to-right in parent context.
    auto proto_lv = lower_expr(b.args[0]);
    if (!proto_lv) return std::nullopt;
    auto mut_lv = lower_expr(b.args[1]);
    if (!mut_lv) return std::nullopt;

    std::vector<LoweredVal> seed_args;
    seed_args.reserve(b.args.size() > 2 ? b.args.size() - 2 : 0);
    for (size_t i = 2; i < b.args.size(); ++i) {
        auto sv = lower_expr(b.args[i]);
        if (!sv) return std::nullopt;
        seed_args.push_back(*sv);
    }

    // 2. Parent side (orthogonal to child): resolve dst_ptr.
    const StaticSlotLayout* target_slot = nullptr;
    llvm::Value* dst_ptr = nullptr;
    if (fn_ctx_.cur_sf_id > 0) {
        if (bound_slot) {
            target_slot = bound_slot;
        } else if (auto eid = analysis_.index ? analysis_.index->expr_id(expr) : std::nullopt) {
            target_slot = find_static_anon_slot(fn_ctx_.cur_sf_id, *eid);
        }
        if (!target_slot) {
            throw std::runtime_error("LlvmBackend: missing reserved slot for #block in static frame");
        }
        dst_ptr = emit_sf_slot_ptr(fn_ctx_.cur_sf_ptr, *target_slot);
    } else {
        dst_ptr = builder_.CreateCall(
            rt_fn("lang_rt_frame_stack_mark", ptr_ty_, {ptr_ty_}),
            {rt_ctx_arg()});
    }

    // 3. Child side (orthogonal to parent): execute child and place result at dst_ptr.
    llvm::Value* placed_val = nullptr;
    bool child_is_static = false;
    Ast::ExprPtr static_body;
    if (auto pid = analysis_.monomorphic_block_proto(expr)) {
        if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                if (analysis_.is_static_frame(expr)) {
                    child_is_static = true;
                    static_body = ap->ast;
                }
            }
        }
    }

    if (child_is_static) {
        placed_val = emit_static_block_placed(b, expr, static_body, seed_args, dst_ptr);
    } else if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
        PackedBlockSeeds packed = emit_pack_block_seeds(seed_args);
        ++fn_ctx_.scratch_ops_counter;
        placed_val = builder_.CreateCall(
            rt_fn("lang_rt_block_fn", lang_val_ty_, {ptr_ty_, ptr_ty_, i32_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
            {rt_ctx_arg(), direct_fn, packed.count, packed.syms, packed.vals, packed.muts, dst_ptr});
    } else {
        llvm::Value* pv = materialize_dyn(*proto_lv);
        PackedBlockSeeds packed = emit_pack_block_seeds(seed_args);
        ++fn_ctx_.scratch_ops_counter;
        placed_val = builder_.CreateCall(
            rt_fn("lang_rt_block", lang_val_ty_, {ptr_ty_, lang_val_ty_, i32_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
            {rt_ctx_arg(), pv, packed.count, packed.syms, packed.vals, packed.muts, dst_ptr});
    }

    // 4. Parent side fatptr wrap (orthogonal to child).
    if (fn_ctx_.cur_sf_id > 0) {
        uint8_t mut_u8 = target_slot->mutability;
        if (const auto* mv = std::get_if<ConstAstVal>(&*mut_lv); mv && mv->val) {
            if (const auto* rb = std::get_if<Ast::RawBytes>(&mv->val->data); rb && rb->bytes.size() == 1) {
                mut_u8 = rb->bytes[0] ? 1 : 0;
                if (target_slot->sym_id != 0) {
                    fn_ctx_.cur_sf_slot_mut[target_slot->sym_id] = mut_u8;
                }
            }
        }
        return StaticPlace{
            fn_ctx_.cur_sf_id,
            target_slot->offset,
            target_slot->sym_id,
            target_slot->shape_id,
            mut_u8,
            /*is_frame=*/false,
            /*is_subfield=*/false,
            fn_ctx_.cur_sf_ptr,
        };
    }

    llvm::Value* is_mut = emit_read_i8(*mut_lv);
    ++fn_ctx_.scratch_ops_counter;
    return DynVal{builder_.CreateCall(
        rt_fn("lang_rt_register_live_slot", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
        {rt_ctx_arg(), placed_val, is_mut})};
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
