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
    layout.max_align = 8; // parent fatptr (PointerLayout) requires align 8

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
        sl.name = std::string(analysis_.symbols.name(static_cast<uint32_t>(sym_id)));
        sl.size = sh->size;
        sl.align = sh->align ? sh->align : 1;
        sl.mutability = 1;
        sl.llvm_ty = llvm_type_for_shape(shape_id);
        sl.scalar_ty = scalar_ty_for_builtin_shape(shape_id);
        if (sl.align > layout.max_align) layout.max_align = sl.align;

        cur_off = align_up(cur_off, sl.align);
        sl.offset = cur_off;
        cur_off += sl.size;

        layout.sym_name_to_idx.emplace(sl.name, static_cast<int32_t>(layout.slots.size()));
        layout.slots.push_back(std::move(sl));
    }

    // Negative-offset leading header layout:
    //   [optional pad | parent: PointerLayout (24B)] | (this.addr)[slots...]
    // header_size is a multiple of max_align (>= 8), so this.addr is max_align-aligned
    // and *(const PointerLayout*)(this.addr - 24) is always 8-byte aligned.
    layout.header_size = align_up(24, layout.max_align);
    layout.body_size = std::max<uint64_t>(1, align_up(cur_off, layout.max_align));
    layout.alloc_size = layout.header_size + layout.body_size;

    auto [ins_it, _] = sf_layout_cache_.emplace(frame_id, std::move(layout));
    return ins_it->second;
}

HybridLowerer::ActiveStaticFrame HybridLowerer::bind_static_frame_from_ptr(
    const StaticFrameLayout& layout,
    llvm::Value* frame_ptr) {
    ActiveStaticFrame frame;
    frame.frame_id = layout.frame_id;
    frame.frame_ptr = frame_ptr;

    for (const auto& sl : layout.slots) {
        StaticSlotInfo info;
        info.sym_id = sl.sym_id;
        info.shape_id = sl.shape_id;
        info.size = sl.size;
        info.align = sl.align;
        info.mutability = sl.mutability;
        info.llvm_ty = sl.llvm_ty;
        info.scalar_ty = sl.scalar_ty;
        info.data_ptr = (sl.offset == 0)
            ? frame_ptr
            : builder_.CreateInBoundsGEP(
                  i8_ty_, frame_ptr, llvm::ConstantInt::get(i64_ty_, sl.offset), ("sf." + sl.name).c_str());
        frame.sym_name_to_id.emplace(sl.name, sl.sym_id);
        frame.slots.emplace(sl.sym_id, info);
    }
    return frame;
}

HybridLowerer::ActiveStaticFrame* HybridLowerer::find_active_static_frame(int32_t frame_id) {
    for (auto it = fn_ctx_.active_static_frames.rbegin(); it != fn_ctx_.active_static_frames.rend(); ++it) {
        if (it->frame_id == frame_id) return &*it;
    }
    return nullptr;
}

const HybridLowerer::ActiveStaticFrame* HybridLowerer::find_active_static_frame(int32_t frame_id) const {
    for (auto it = fn_ctx_.active_static_frames.rbegin(); it != fn_ctx_.active_static_frames.rend(); ++it) {
        if (it->frame_id == frame_id) return &*it;
    }
    return nullptr;
}

const HybridLowerer::StaticSlotInfo* HybridLowerer::find_current_static_slot_by_name(std::string_view slot_name) const {
    if (fn_ctx_.active_static_frames.empty()) return nullptr;
    const auto& cur = fn_ctx_.active_static_frames.back();
    auto nit = cur.sym_name_to_id.find(slot_name);
    if (nit == cur.sym_name_to_id.end()) return nullptr;
    auto sit = cur.slots.find(nit->second);
    return (sit != cur.slots.end()) ? &sit->second : nullptr;
}

llvm::Value* HybridLowerer::emit_static_place_ptr(const StaticPlace& place) {
    llvm::Value* base_ptr = place.frame_ptr;
    if (!base_ptr) {
        ActiveStaticFrame* frame = find_active_static_frame(place.frame_id);
        if (!frame) {
            throw std::runtime_error("LlvmBackend: StaticPlace references inactive frame");
        }
        base_ptr = frame->frame_ptr;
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
        if (const ActiveStaticFrame* cur = find_active_static_frame(base.frame_id)) {
            if (auto sit = cur->slots.find(sl.sym_id); sit != cur->slots.end()) {
                mut = sit->second.mutability;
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
            const int32_t child_sh_id = analysis_.shapes.intern(f.shape);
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

llvm::Value* HybridLowerer::emit_read_slot_val(std::string_view slot_name) {
    if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
        return materialize_dyn(TypedVal{slot->shape_id, slot->data_ptr});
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

llvm::Value* HybridLowerer::emit_read_slot_scalar(std::string_view slot_name, llvm::Type* ty) {
    if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
        return builder_.CreateLoad(ty, slot->data_ptr);
    }
    return emit_read_scalar(emit_read_slot_val(slot_name), ty);
}

llvm::Value* HybridLowerer::emit_read_slot_data_ptr(std::string_view slot_name) {
    if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
        return slot->data_ptr;
    }
    llvm::Value* v = emit_read_slot_val(slot_name);
    return scratch_data_ptr(builder_.CreateExtractValue(v, {1}));
}

const Ast::AstValue* HybridLowerer::lookup_proto_val(int32_t proto_id) const {
    if (proto_id <= 0 || static_cast<size_t>(proto_id) >= analysis_.proto_val_by_id.size()) {
        return nullptr;
    }
    return analysis_.proto_val_by_id[static_cast<size_t>(proto_id)];
}

std::optional<int32_t> HybridLowerer::infer_expr_shape_in_frames(const Ast::Expr* e) {
    if (!e) return std::nullopt;
    if (const auto* ve = std::get_if<Ast::ValueExpr>(&e->node)) {
        return shape_id_of_ast_value(ve->value);
    }
    if (auto sh = analysis_.expr_static_shape(e)) {
        if (analysis_.shape_layout(*sh) != nullptr) {
            return *sh;
        }
    }
    if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
        using K = Ast::BuiltinKind;
        if (b->kind == K::Write || b->kind == K::Drop || b->kind == K::Touch) return Analysis::SH_UNIT;
        if (b->kind == K::Bind) return Analysis::SH_RAW1;
        if (b->kind == K::Evaluate) {
            if (auto pid = analysis_.monomorphic_eval_proto(e)) {
                if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
                    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
                        int32_t sh = shape_id_of_intrinsic(*iv);
                        return sh > 0 ? std::optional<int32_t>(sh) : std::nullopt;
                    }
                }
            }
        }
        if (b->kind == K::Deref && !b->args.empty()) {
            // Check #deref(#block(...)) static return shape if it always breaks uniformly.
            if (const auto* ib = std::get_if<Ast::BuiltinExpr>(&b->args[0]->node);
                ib && ib->kind == K::Block) {
                if (auto pid = analysis_.monomorphic_block_proto(b->args[0].get())) {
                    if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
                        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                            auto bit = analysis_.id_by_expr.find(b->args[0].get());
                            if (bit != analysis_.id_by_expr.end()) {
                                if (analysis_.frame_always_breaks_by_id(bit->second)) {
                                    int32_t sh = infer_sf_proto_sret_shape(ap->ast.get(), /*is_block_body=*/true);
                                    if (sh > 0) return sh;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return std::nullopt;
}

void HybridLowerer::collect_proto_return_shapes(
    const Ast::Expr* e,
    bool collect_normal,
    std::unordered_set<int32_t>& out_shapes,
    bool& has_unknown,
    std::unordered_set<uint64_t>& visited) {
    if (!e || has_unknown) return;

    if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
        if (seq->items.empty()) {
            if (collect_normal) out_shapes.insert(Analysis::SH_UNIT);
            return;
        }
        for (size_t i = 0; i < seq->items.size(); ++i) {
            const bool is_last = (i + 1 == seq->items.size());
            collect_proto_return_shapes(
                seq->items[i].get(), collect_normal && is_last, out_shapes, has_unknown, visited);
            if (has_unknown) return;
            if (const auto* ib = std::get_if<Ast::BuiltinExpr>(&seq->items[i]->node);
                ib && ib->kind == Ast::BuiltinKind::Break) {
                return;
            }
        }
        return;
    }

    const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
    if (!b) {
        if (collect_normal) {
            if (auto sh = infer_expr_shape_in_frames(e)) {
                out_shapes.insert(*sh);
            } else {
                has_unknown = true;
            }
        }
        return;
    }

    using K = Ast::BuiltinKind;
    if (b->kind == K::Break) {
        collect_proto_return_shapes(b->args[0].get(), false, out_shapes, has_unknown, visited);
        if (has_unknown) return;
        if (auto sh = infer_expr_shape_in_frames(b->args[0].get())) {
            out_shapes.insert(*sh);
        } else {
            has_unknown = true;
        }
        return;
    }

    if (b->kind == K::Block) {
        for (const auto& arg : b->args) {
            collect_proto_return_shapes(arg.get(), false, out_shapes, has_unknown, visited);
        }
        if (collect_normal) {
            out_shapes.insert(Analysis::SH_POINTER);
        }
        return;
    }

    if (b->kind == K::Evaluate) {
        collect_proto_return_shapes(b->args[0].get(), false, out_shapes, has_unknown, visited);
        if (has_unknown) return;
        auto pid = analysis_.monomorphic_eval_proto(e);
        if (!pid) {
            has_unknown = true;
            return;
        }
        const Ast::AstValue* av = lookup_proto_val(*pid);
        if (!av) {
            has_unknown = true;
            return;
        }
        if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
            if (collect_normal) {
                int32_t sh = shape_id_of_intrinsic(*iv);
                if (sh > 0) out_shapes.insert(sh);
                else has_unknown = true;
            }
            return;
        }
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
            uint64_t sid = static_cast<uint64_t>(analysis_.index ? analysis_.index->ast_proto_id(ap->ast.get()).value_or(0) : 0);
            uint64_t vkey = (sid << 1) | (collect_normal ? 1ULL : 0ULL);
            if (!visited.insert(vkey).second) return;
            collect_proto_return_shapes(ap->ast.get(), collect_normal, out_shapes, has_unknown, visited);
            visited.erase(vkey);
            return;
        }
        has_unknown = true;
        return;
    }

    if (b->kind == K::Branch) {
        collect_proto_return_shapes(b->args[0].get(), false, out_shapes, has_unknown, visited);
        if (has_unknown) return;
        for (int idx : {1, 2}) {
            collect_proto_return_shapes(b->args[static_cast<size_t>(idx)].get(), false, out_shapes, has_unknown, visited);
            if (has_unknown) return;
            auto pid = analysis_.monomorphic_branch_proto(e, idx);
            if (!pid) {
                has_unknown = true;
                return;
            }
            const Ast::AstValue* av = lookup_proto_val(*pid);
            if (!av) {
                has_unknown = true;
                return;
            }
            if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
                if (collect_normal) {
                    int32_t sh = shape_id_of_intrinsic(*iv);
                    if (sh > 0) out_shapes.insert(sh);
                    else has_unknown = true;
                }
            } else if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                uint64_t sid = static_cast<uint64_t>(analysis_.index ? analysis_.index->ast_proto_id(ap->ast.get()).value_or(0) : 0);
                uint64_t vkey = (sid << 1) | (collect_normal ? 1ULL : 0ULL);
                if (visited.insert(vkey).second) {
                    collect_proto_return_shapes(
                        ap->ast.get(), collect_normal, out_shapes, has_unknown, visited);
                    visited.erase(vkey);
                }
            } else {
                has_unknown = true;
                return;
            }
        }
        return;
    }

    for (const auto& arg : b->args) {
        collect_proto_return_shapes(arg.get(), false, out_shapes, has_unknown, visited);
        if (has_unknown) return;
    }
    if (collect_normal) {
        if (auto sh = infer_expr_shape_in_frames(e)) {
            out_shapes.insert(*sh);
        } else {
            has_unknown = true;
        }
    }
}

int32_t HybridLowerer::infer_sf_proto_sret_shape(const Ast::Expr* body, bool is_block_body) {
    if (!body) return 0;
    const bool collect_normal = !is_block_body;

    std::unordered_set<int32_t> shapes;
    bool has_unknown = false;
    std::unordered_set<uint64_t> vis;
    collect_proto_return_shapes(body, collect_normal, shapes, has_unknown, vis);
    if (has_unknown) return 0;
    if (shapes.empty()) return Analysis::SH_UNIT;
    if (shapes.size() == 1) {
        int32_t sh_id = *shapes.begin();
        // Keep PointerLayout on dynamic %LangVal path so boundary materialization stays explicit.
        if (sh_id == Analysis::SH_POINTER) return 0;
        return sh_id;
    }
    return 0;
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
    param_tys.push_back(ptr_ty_); // this_sf (parent fatptr lives at this_sf - 24)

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
        const StaticFrameLayout& layout = get_or_create_static_frame_layout(frame_id);
        llvm::Value* this_sf = fn->getArg(sf_arg_idx);
        fn_ctx_.active_static_frames.push_back(bind_static_frame_from_ptr(layout, this_sf));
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
    const Ast::Expr* block_expr, const Ast::ExprPtr& body) {
    const int32_t b_id = analysis_.id_by_expr.at(block_expr);
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(b_id);

    auto* backing_ty = llvm::ArrayType::get(i8_ty_, layout.alloc_size);
    llvm::AllocaInst* backing = create_entry_alloca(backing_ty, ("sf.frame." + std::to_string(b_id)).c_str());
    backing->setAlignment(llvm::Align(layout.max_align));

    llvm::Value* this_sf = builder_.CreateInBoundsGEP(
        i8_ty_, backing, llvm::ConstantInt::get(i64_ty_, layout.header_size), "sf.this");
    llvm::Value* parent_hdr = builder_.CreateInBoundsGEP(
        i8_ty_, this_sf, llvm::ConstantInt::getSigned(i64_ty_, -24), "sf.parent.hdr");

    // Initialize leading parent fatptr at this.addr - 24.
    if (!fn_ctx_.active_static_frames.empty()) {
        const auto& outer = fn_ctx_.active_static_frames.back();
        llvm::Value* outer_addr = builder_.CreatePtrToInt(outer.frame_ptr, i64_ty_);
        llvm::Value* outer_sh = emit_sf_shape_addr(outer.frame_id);
        builder_.CreateStore(outer_addr, parent_hdr);
        builder_.CreateStore(
            outer_sh,
            builder_.CreateInBoundsGEP(i8_ty_, parent_hdr, llvm::ConstantInt::get(i64_ty_, 8)));
        builder_.CreateStore(
            llvm::ConstantInt::get(i64_ty_, 1),
            builder_.CreateInBoundsGEP(i8_ty_, parent_hdr, llvm::ConstantInt::get(i64_ty_, 16)));
    } else {
        ++fn_ctx_.scratch_ops_counter;
        llvm::Value* dyn_parent = builder_.CreateCall(
            rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg()});
        llvm::Value* off = builder_.CreateExtractValue(dyn_parent, {1});
        llvm::Value* src_ptr = scratch_data_ptr(off);
        builder_.CreateMemCpy(
            parent_hdr, llvm::MaybeAlign(8),
            src_ptr, llvm::MaybeAlign(1),
            llvm::ConstantInt::get(i64_ty_, 24));
    }

    const int32_t sret_shape_id = infer_sf_proto_sret_shape(body.get(), /*is_block_body=*/true);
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
            ActiveStaticFrame view = bind_static_frame_from_ptr(layout, this_sf);
            Ast::AstShape closed_sh;
            closed_sh.size = ft->total_size;
            closed_sh.align = ft->total_align;
            closed_sh.fields.reserve(ft->fields.size());
            for (const auto& ff : ft->fields) {
                const Ast::AstShape* fsh = analysis_.shape_layout(ff.shape_id);
                closed_sh.fields.push_back(Ast::AstField{
                    ff.name, ff.offset, fsh ? *fsh : Ast::AstShape{}, ff.mutability});
            }
            const int32_t closed_sh_id = analysis_.shapes.intern(closed_sh);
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
                const auto& slot = view.slots.at(ff.sym_id);
                llvm::Value* f_dst = (ff.offset == 0)
                    ? static_cast<llvm::Value*>(dst_alloca)
                    : builder_.CreateInBoundsGEP(
                          i8_ty_, dst_alloca, llvm::ConstantInt::get(i64_ty_, ff.offset));
                if (slot.scalar_ty) {
                    llvm::Value* sv = builder_.CreateLoad(slot.scalar_ty, slot.data_ptr);
                    builder_.CreateStore(sv, f_dst);
                } else {
                    builder_.CreateMemCpy(
                        f_dst, llvm::MaybeAlign(static_cast<unsigned>(ff.align)),
                        slot.data_ptr, llvm::MaybeAlign(static_cast<unsigned>(slot.align)),
                        llvm::ConstantInt::get(i64_ty_, ff.size));
                }
            }
            ft_val = TypedVal{closed_sh_id, dst_alloca};
        }
    }
    llvm::BasicBlock* ft_end = builder_.GetInsertBlock();

    // Join break_val (brk_bb) and ft_val (ft_end).
    auto brk_sh = shape_id_of_lowered(break_val);
    auto ft_sh = shape_id_of_lowered(ft_val);
    if (brk_sh && ft_sh && *brk_sh == *ft_sh) {
        const int32_t sh_id = *brk_sh;
        llvm::AllocaInst* res_alloca = create_entry_alloca(llvm_type_for_shape(sh_id), "sf.res");
        builder_.SetInsertPoint(brk_bb);
        emit_store_lowered_to_ptr(res_alloca, sh_id, break_val);
        builder_.CreateBr(merge_bb);
        builder_.SetInsertPoint(ft_end);
        emit_store_lowered_to_ptr(res_alloca, sh_id, ft_val);
        builder_.CreateBr(merge_bb);
        builder_.SetInsertPoint(merge_bb);
        return TypedVal{sh_id, res_alloca};
    }

    builder_.SetInsertPoint(brk_bb);
    llvm::Value* bv = materialize_dyn(break_val);
    llvm::BasicBlock* brk_end = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(ft_end);
    llvm::Value* fv = materialize_dyn(ft_val);
    llvm::BasicBlock* ft_mat_end = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(merge_bb);
    llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "sf.res");
    phi->addIncoming(bv, brk_end);
    phi->addIncoming(fv, ft_mat_end);
    return DynVal{phi};
}

std::optional<LoweredVal> HybridLowerer::try_emit_static_block(
    const Ast::BuiltinExpr& b,
    const Ast::Expr* expr,
    bool unwrap_deref) {
    if (auto pid = analysis_.monomorphic_block_proto(expr)) {
        if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                auto bit = analysis_.id_by_expr.find(expr);
                bool can_lower = (bit != analysis_.id_by_expr.end()) && analysis_.is_static_frame(expr);
                if (can_lower && !analysis_.frame_always_breaks_by_id(bit->second)) {
                    const auto* ft = analysis_.frame_fallthrough_plan(bit->second);
                    if (!ft || !ft->valid) can_lower = false;
                }
                if (can_lower) {
                    if (!lower_expr(b.args[0])) return std::nullopt;
                    auto mut_val = lower_expr(b.args[1]);
                    if (!mut_val) return std::nullopt;
                    auto out = emit_static_block_call(expr, ap->ast);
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
        const auto& cur = fn_ctx_.active_static_frames.back();
        const int32_t sret_shape_id = infer_sf_proto_sret_shape(ap->ast.get(), /*is_block_body=*/false);
        llvm::Function* sf_fn = get_or_emit_sf_proto_fn(cur.frame_id, ap->ast, sret_shape_id);
        return emit_call_sf_proto(sf_fn, sret_shape_id, cur.frame_ptr, /*propagate_break=*/true);
    }
    return std::nullopt;
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
