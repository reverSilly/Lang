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
    layout.max_align = 8;

    std::vector<std::pair<int32_t, int32_t>> sorted_slots;
    if (auto it = analysis_.frame_static_slots.find(frame_id); it != analysis_.frame_static_slots.end()) {
        sorted_slots = it->second;
    }
    std::sort(sorted_slots.begin(), sorted_slots.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });

    std::vector<llvm::Type*> struct_fields;
    for (const auto& [sym_id, shape_id] : sorted_slots) {
        const Ast::AstShape* sh = analysis_.shape_layout(shape_id);
        if (!sh) continue;

        StaticSlotLayout sl;
        sl.sym_id = sym_id;
        sl.shape_id = shape_id;
        sl.name = std::string(analysis_.symbols.name(static_cast<uint32_t>(sym_id)));
        sl.size = sh->size;
        sl.align = sh->align ? sh->align : 1;
        sl.llvm_ty = llvm_type_for_shape(shape_id);
        sl.scalar_ty = scalar_ty_for_builtin_shape(shape_id);
        if (sl.align > layout.max_align) layout.max_align = sl.align;

        // Every slot (including ZST using `{}`) gets a deterministic field index;
        // no runtime shape_ptr field is stored because shape_id is known at compile time.
        sl.data_field_idx = static_cast<uint32_t>(struct_fields.size());
        struct_fields.push_back(sl.llvm_ty);
        layout.slots.push_back(std::move(sl));
    }

    if (struct_fields.empty()) {
        struct_fields.push_back(empty_struct_ty_);
    }
    layout.struct_ty = llvm::StructType::create(ctx_, struct_fields, "SF." + std::to_string(frame_id));
    auto [ins_it, _] = sf_layout_cache_.emplace(frame_id, std::move(layout));
    return ins_it->second;
}

HybridLowerer::ActiveStaticFrame HybridLowerer::bind_static_frame_from_ptr(
    const StaticFrameLayout& layout,
    llvm::Value* frame_ptr,
    llvm::BasicBlock* exit_bb) {
    ActiveStaticFrame frame;
    frame.frame_id = layout.frame_id;
    frame.frame_ptr = frame_ptr;
    frame.struct_ty = layout.struct_ty;
    frame.exit_bb = exit_bb;

    for (const auto& sl : layout.slots) {
        StaticSlotInfo info;
        info.sym_id = sl.sym_id;
        info.shape_id = sl.shape_id;
        info.size = sl.size;
        info.align = sl.align;
        info.llvm_ty = sl.llvm_ty;
        info.scalar_ty = sl.scalar_ty;
        info.data_ptr = builder_.CreateStructGEP(
            layout.struct_ty, frame_ptr, sl.data_field_idx, ("sf." + sl.name).c_str());
        frame.sym_name_to_id.emplace(sl.name, sl.sym_id);
        frame.slots.emplace(sl.sym_id, info);
    }
    return frame;
}

HybridLowerer::ActiveStaticFrame* HybridLowerer::find_active_static_frame(int32_t frame_id) {
    for (auto it = active_static_frames_.rbegin(); it != active_static_frames_.rend(); ++it) {
        if (it->frame_id == frame_id) return &*it;
    }
    return nullptr;
}

const HybridLowerer::ActiveStaticFrame* HybridLowerer::find_active_static_frame(int32_t frame_id) const {
    for (auto it = active_static_frames_.rbegin(); it != active_static_frames_.rend(); ++it) {
        if (it->frame_id == frame_id) return &*it;
    }
    return nullptr;
}

int HybridLowerer::find_active_static_frame_index(int32_t frame_id) const {
    for (int i = static_cast<int>(active_static_frames_.size()) - 1; i >= 0; --i) {
        if (active_static_frames_[static_cast<size_t>(i)].frame_id == frame_id) {
            return i;
        }
    }
    return -1;
}

const HybridLowerer::StaticSlotInfo* HybridLowerer::find_current_static_slot_by_name(std::string_view slot_name) const {
    if (active_static_frames_.empty()) return nullptr;
    const auto& cur = active_static_frames_.back();
    auto nit = cur.sym_name_to_id.find(std::string(slot_name));
    if (nit == cur.sym_name_to_id.end()) return nullptr;
    auto sit = cur.slots.find(nit->second);
    return (sit != cur.slots.end()) ? &sit->second : nullptr;
}

llvm::Value* HybridLowerer::emit_static_place_ptr(const StaticPlace& place) {
    ActiveStaticFrame* frame = find_active_static_frame(place.frame_id);
    if (!frame) {
        throw std::runtime_error("LlvmBackend: StaticPlace references inactive frame");
    }
    if (place.is_frame) {
        return frame->frame_ptr;
    }
    auto slit = frame->slots.find(place.sym_id);
    if (slit == frame->slots.end()) {
        throw std::runtime_error("LlvmBackend: StaticPlace references unknown slot");
    }
    llvm::Value* base_ptr = slit->second.data_ptr;
    if (place.byte_offset == 0) {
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
        const ActiveStaticFrame* frame = find_active_static_frame(base.frame_id);
        if (!frame) return std::nullopt;
        auto nit = frame->sym_name_to_id.find(std::string(field_name));
        if (nit == frame->sym_name_to_id.end()) return std::nullopt;
        auto slit = frame->slots.find(nit->second);
        if (slit == frame->slots.end()) return std::nullopt;
        const StaticSlotInfo& slot = slit->second;
        return StaticPlace{
            base.frame_id,
            0,
            slot.sym_id,
            slot.shape_id,
            slot.mutability,
            /*is_frame=*/false,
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
            };
        }
    }
    return std::nullopt;
}

void HybridLowerer::emit_break_current(LoweredVal val) {
    if (!active_static_frames_.empty()) {
        auto& cur = active_static_frames_.back();
        if (cur.exit_bb != nullptr) {
            cur.pending_exits.push_back(StaticFrameExit{builder_.GetInsertBlock(), std::move(val)});
            builder_.CreateBr(cur.exit_bb);
            return;
        }
    }
    emit_return(1, materialize_dyn(val));
}

llvm::Value* HybridLowerer::emit_read_slot_val(std::string_view slot_name) {
    if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
        return materialize_dyn(TypedVal{slot->shape_id, slot->data_ptr});
    }
    ++scratch_ops_counter_;
    llvm::Value* self_ptr = builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
    llvm::Value* sym_val = emit_make_sym(slot_name);
    llvm::Value* f_ptr = builder_.CreateCall(
        rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
        {rt_ctx_arg_, self_ptr, sym_val});
    return builder_.CreateCall(
        rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
        {rt_ctx_arg_, f_ptr});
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

int HybridLowerer::resolve_frame_chain_idx(const Ast::Expr* e, int stack_depth) const {
    if (stack_depth <= 0 || !e) return -1;
    const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
    if (!b) return -1;
    if (b->kind == Ast::BuiltinKind::This) {
        return stack_depth - 1;
    }
    if (b->kind == Ast::BuiltinKind::Parent && !b->args.empty()) {
        int inner = resolve_frame_chain_idx(b->args[0].get(), stack_depth);
        if (inner > 0) return inner - 1;
        if (inner == 0) return -2; // dynamic Runtime parent of outermost static frame (= lang_rt_this)
        return -1;
    }
    return -1;
}

bool HybridLowerer::always_breaks(const Ast::Expr* e, std::unordered_set<uint64_t>& visited) {
    if (!e) return false;
    if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
        for (const auto& item : seq->items) {
            if (always_breaks(item.get(), visited)) return true;
        }
        return false;
    }
    const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
    if (!b) return false;
    using K = Ast::BuiltinKind;
    if (b->kind == K::Break) return true;
    if (b->kind == K::Evaluate) {
        auto pid = analysis_.monomorphic_eval_proto(e);
        if (!pid) return false;
        const Ast::AstValue* av = lookup_proto_val(*pid);
        if (!av) return false;
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
            if (!ap->ast) return false;
            uint64_t sid = expr_struct_id(ap->ast);
            // Greatest fixpoint: a recursive back-edge never falls through on its own.
            if (!visited.insert(sid).second) return true;
            bool ok = always_breaks(ap->ast.get(), visited);
            visited.erase(sid);
            return ok;
        }
        return false;
    }
    if (b->kind == K::Branch) {
        if (always_breaks(b->args[0].get(), visited)) return true;
        auto t_pid = analysis_.monomorphic_branch_proto(e, 1);
        auto e_pid = analysis_.monomorphic_branch_proto(e, 2);
        if (!t_pid || !e_pid) return false;
        auto check_arm = [&](int32_t pid) -> bool {
            const Ast::AstValue* av = lookup_proto_val(pid);
            if (!av) return false;
            const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data);
            if (!ap || !ap->ast) return false;
            uint64_t sid = expr_struct_id(ap->ast);
            if (!visited.insert(sid).second) return true;
            bool ok = always_breaks(ap->ast.get(), visited);
            visited.erase(sid);
            return ok;
        };
        return check_arm(*t_pid) && check_arm(*e_pid);
    }
    return false;
}

bool HybridLowerer::frame_has_static_slot(int32_t frame_id, int32_t sym_id) const {
    auto it = analysis_.frame_static_slots.find(frame_id);
    if (it == analysis_.frame_static_slots.end()) return false;
    for (const auto& [s, sh] : it->second) {
        if (s == sym_id && analysis_.shape_layout(sh) != nullptr) return true;
    }
    return false;
}

bool HybridLowerer::frame_has_static_slot_name(int32_t frame_id, std::string_view name) const {
    auto it = analysis_.frame_static_slots.find(frame_id);
    if (it == analysis_.frame_static_slots.end()) return false;
    for (const auto& [s, sh] : it->second) {
        if (analysis_.symbols.name(static_cast<uint32_t>(s)) == name &&
            analysis_.shape_layout(sh) != nullptr) {
            return true;
        }
    }
    return false;
}

bool HybridLowerer::intrinsic_slots_valid_in_frame(const Ast::IntrinsicVal& iv, int32_t frame_id) const {
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::AstIntBinOp& op) -> bool {
                return frame_has_static_slot_name(frame_id, op.lhs) &&
                       frame_has_static_slot_name(frame_id, op.rhs);
            },
            [&](const Ast::AstFloatBinOp& op) -> bool {
                return frame_has_static_slot_name(frame_id, op.lhs) &&
                       frame_has_static_slot_name(frame_id, op.rhs);
            },
            [&](const Ast::AstCmpOp& op) -> bool {
                return frame_has_static_slot_name(frame_id, op.lhs) &&
                       frame_has_static_slot_name(frame_id, op.rhs);
            },
            [&](const Ast::AstIntUnaryOp& op) -> bool {
                return frame_has_static_slot_name(frame_id, op.src);
            },
            [&](const Ast::AstCastOp& op) -> bool {
                return frame_has_static_slot_name(frame_id, op.src);
            },
            [&](const Ast::AstRuntimeOp&) -> bool {
                return false;
            },
        },
        iv.spec);
}

bool HybridLowerer::is_static_slot_field_expr(
    const Ast::Expr* ptr_e,
    bool allow_subfields,
    const std::vector<int32_t>& frame_stack) const {
    if (!ptr_e) return false;
    std::vector<int32_t> field_syms;
    const Ast::Expr* cur = ptr_e;
    int root_fidx = -1;
    while (cur) {
        const auto* b = std::get_if<Ast::BuiltinExpr>(&cur->node);
        if (!b || b->kind != Ast::BuiltinKind::Field || b->args.size() < 2) return false;
        auto eit = analysis_.id_by_expr.find(b->args[1].get());
        if (eit == analysis_.id_by_expr.end()) return false;
        auto sit = analysis_.expr_const_syms.find(eit->second);
        if (sit == analysis_.expr_const_syms.end()) return false;
        field_syms.push_back(sit->second);
        int fidx = resolve_frame_chain_idx(b->args[0].get(), static_cast<int>(frame_stack.size()));
        if (fidx >= 0) {
            root_fidx = fidx;
            break;
        }
        if (!allow_subfields) return false;
        cur = b->args[0].get();
    }
    if (root_fidx < 0 || field_syms.empty()) return false;
    const int32_t target_f = frame_stack[static_cast<size_t>(root_fidx)];
    const int32_t root_sym = field_syms.back();
    if (!frame_has_static_slot(target_f, root_sym)) return false;
    if (field_syms.size() == 1) return true;

    int32_t root_sh_id = 0;
    if (auto it = analysis_.frame_static_slots.find(target_f); it != analysis_.frame_static_slots.end()) {
        for (const auto& [sym, sh] : it->second) {
            if (sym == root_sym) { root_sh_id = sh; break; }
        }
    }
    const Ast::AstShape* cur_sh = analysis_.shape_layout(root_sh_id);
    if (!cur_sh) return false;
    for (size_t i = field_syms.size() - 1; i > 0; --i) {
        std::string_view fname = analysis_.symbols.name(static_cast<uint32_t>(field_syms[i - 1]));
        const Ast::AstField* found = nullptr;
        for (const auto& f : cur_sh->fields) {
            if (f.name == fname) { found = &f; break; }
        }
        if (!found) return false;
        cur_sh = &found->shape;
    }
    return true;
}

HybridLowerer::StaticFallthroughPlan HybridLowerer::build_fallthrough_plan(
    int32_t frame_id, const Ast::Expr* body) const {
    StaticFallthroughPlan plan;
    std::vector<const Ast::Expr*> stmts;
    if (const auto* seq = std::get_if<Ast::SequenceExpr>(&body->node)) {
        for (const auto& it : seq->items) stmts.push_back(it.get());
    } else {
        stmts.push_back(body);
    }

    std::unordered_set<int32_t> seen_syms;
    uint64_t cur_off = 0;
    uint64_t max_align = 1;

    auto lookup_slot_shape_id = [&](int32_t sym_id) -> int32_t {
        auto it = analysis_.frame_static_slots.find(frame_id);
        if (it == analysis_.frame_static_slots.end()) return 0;
        for (const auto& [s, sh] : it->second) {
            if (s == sym_id) return sh;
        }
        return 0;
    };

    for (const Ast::Expr* st : stmts) {
        const auto* b = std::get_if<Ast::BuiltinExpr>(&st->node);
        if (!b || b->kind != Ast::BuiltinKind::Bind) {
            return {};
        }
        auto eit = analysis_.id_by_expr.find(b->args[0].get());
        if (eit == analysis_.id_by_expr.end()) return {};
        auto sit = analysis_.expr_const_syms.find(eit->second);
        if (sit == analysis_.expr_const_syms.end()) return {};
        const int32_t sym_id = sit->second;
        if (!seen_syms.insert(sym_id).second) return {};
        const int32_t sh_id = lookup_slot_shape_id(sym_id);
        const Ast::AstShape* sh = analysis_.shape_layout(sh_id);
        if (!sh) return {};

        uint8_t mut = 0;
        const auto* alloc_b = std::get_if<Ast::BuiltinExpr>(&b->args[1]->node);
        if (!alloc_b || (alloc_b->kind != Ast::BuiltinKind::AllocateVal && alloc_b->kind != Ast::BuiltinKind::Allocate)) {
            return {};
        }
        if (const auto* mv = std::get_if<Ast::ValueExpr>(&alloc_b->args[1]->node)) {
            if (const auto* rb = std::get_if<Ast::RawBytes>(&mv->value.data); rb && rb->bytes.size() == 1) {
                mut = rb->bytes[0] ? 1 : 0;
            } else {
                return {};
            }
        } else {
            return {};
        }

        const uint64_t f_align = sh->align ? sh->align : 1;
        const uint64_t rem = cur_off % f_align;
        if (rem != 0) cur_off += (f_align - rem);

        StaticFallthroughField ff;
        ff.sym_id = sym_id;
        ff.shape_id = sh_id;
        ff.name = std::string(analysis_.symbols.name(static_cast<uint32_t>(sym_id)));
        ff.offset = cur_off;
        ff.size = sh->size;
        ff.align = f_align;
        ff.mutability = mut;
        plan.fields.push_back(std::move(ff));

        cur_off += sh->size;
        if (f_align > max_align) max_align = f_align;
    }

    const uint64_t rem = cur_off % max_align;
    if (rem != 0) cur_off += (max_align - rem);
    plan.total_size = cur_off;
    plan.total_align = max_align;
    plan.valid = true;
    return plan;
}

bool HybridLowerer::can_inline_static_block(
    const Ast::Expr* block_expr,
    const Ast::ExprPtr& body,
    const std::vector<int32_t>& outer_frames,
    std::unordered_set<uint64_t>& visiting_protos) {
    if (!analysis_.available || !block_expr || !body) return false;
    if (!analysis_.is_static_frame(block_expr)) return false;
    auto bit = analysis_.id_by_expr.find(block_expr);
    if (bit == analysis_.id_by_expr.end()) return false;
    const int32_t b_id = bit->second;

    uint64_t body_sid = expr_struct_id(body);
    if (active_inline_protos_.count(body_sid) || visiting_protos.count(body_sid)) {
        return false;
    }

    std::unordered_set<uint64_t> brk_vis;
    if (!always_breaks(body.get(), brk_vis)) {
        if (!build_fallthrough_plan(b_id, body.get()).valid) {
            return false;
        }
    }

    std::vector<int32_t> next_frames = outer_frames;
    next_frames.push_back(b_id);
    visiting_protos.insert(body_sid);
    bool ok = can_inline_static_block_body(body.get(), next_frames, visiting_protos);
    visiting_protos.erase(body_sid);
    return ok;
}

bool HybridLowerer::can_inline_static_block_body(
    const Ast::Expr* e,
    const std::vector<int32_t>& frame_stack,
    std::unordered_set<uint64_t>& visiting_protos) {
    if (!e) return false;
    if (std::holds_alternative<Ast::ValueExpr>(e->node)) return true;
    if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
        for (const auto& item : seq->items) {
            if (!can_inline_static_block_body(item.get(), frame_stack, visiting_protos)) {
                return false;
            }
        }
        return true;
    }
    const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
    if (!b) return false;
    using K = Ast::BuiltinKind;
    const int32_t cur_f = frame_stack.back();
    const int depth = static_cast<int>(frame_stack.size());

    switch (b->kind) {
        case K::Caller:
        case K::In:
        case K::Destroy:
        case K::CoroRootFrame:
        case K::Touch:
        case K::New:
        case K::Resume:
            return false;

        case K::This:
            return false;

        case K::Parent: {
            int idx = resolve_frame_chain_idx(e, depth);
            if (idx == -2) return true;
            if (idx >= 0) return false;
            return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos);
        }

        case K::Field: {
            // Static slot/subfield pointers lower to StaticPlace (and can safely materialize
            // to PointerLayout within a non-escaping static frame, e.g. cond ? &a : &b).
            if (is_static_slot_field_expr(e, /*allow_subfields=*/true, frame_stack)) return true;
            int fidx = resolve_frame_chain_idx(b->args[0].get(), depth);
            if (fidx >= 0) return false;
            return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos) &&
                   can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos);
        }

        case K::Deref:
            if (is_static_slot_field_expr(b->args[0].get(), /*allow_subfields=*/true, frame_stack)) return true;
            return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos);

        case K::Drop:
            if (is_static_slot_field_expr(b->args[0].get(), /*allow_subfields=*/false, frame_stack)) return true;
            return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos);

        case K::Write:
            if (is_static_slot_field_expr(b->args[0].get(), /*allow_subfields=*/true, frame_stack)) {
                return can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos);
            }
            return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos) &&
                   can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos);

        case K::Bind: {
            auto eit = analysis_.id_by_expr.find(b->args[0].get());
            if (eit == analysis_.id_by_expr.end()) return false;
            auto sit = analysis_.expr_const_syms.find(eit->second);
            if (sit == analysis_.expr_const_syms.end()) return false;
            if (!frame_has_static_slot(cur_f, sit->second)) return false;
            const auto* alloc_b = std::get_if<Ast::BuiltinExpr>(&b->args[1]->node);
            if (!alloc_b) return false;
            if (alloc_b->kind == K::AllocateVal || alloc_b->kind == K::Allocate) {
                return can_inline_static_block_body(alloc_b->args[0].get(), frame_stack, visiting_protos) &&
                       can_inline_static_block_body(alloc_b->args[1].get(), frame_stack, visiting_protos);
            }
            return false;
        }

        case K::Evaluate: {
            if (!std::holds_alternative<Ast::ValueExpr>(b->args[0]->node)) {
                if (!can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos)) {
                    return false;
                }
            }
            auto pid = analysis_.monomorphic_eval_proto(e);
            if (!pid) return false;
            const Ast::AstValue* av = lookup_proto_val(*pid);
            if (!av) return false;
            if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
                return intrinsic_slots_valid_in_frame(*iv, cur_f);
            }
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
                if (!ap->ast) return false;
                uint64_t sid = expr_struct_id(ap->ast);
                if (active_inline_protos_.count(sid) || visiting_protos.count(sid)) return true;
                visiting_protos.insert(sid);
                bool ok = can_inline_static_block_body(ap->ast.get(), frame_stack, visiting_protos);
                visiting_protos.erase(sid);
                return ok;
            }
            return false;
        }

        case K::Branch: {
            if (!can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos)) return false;
            auto check_arm = [&](const Ast::ExprPtr& arm_expr, int branch_idx) -> bool {
                if (!std::holds_alternative<Ast::ValueExpr>(arm_expr->node)) {
                    if (!can_inline_static_block_body(arm_expr.get(), frame_stack, visiting_protos)) {
                        return false;
                    }
                }
                auto pid = analysis_.monomorphic_branch_proto(e, branch_idx);
                if (!pid) return false;
                const Ast::AstValue* av = lookup_proto_val(*pid);
                if (!av) return false;
                if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
                    return intrinsic_slots_valid_in_frame(*iv, cur_f);
                }
                if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
                    if (!ap->ast) return false;
                    uint64_t sid = expr_struct_id(ap->ast);
                    if (active_inline_protos_.count(sid) || visiting_protos.count(sid)) return true;
                    visiting_protos.insert(sid);
                    bool ok = can_inline_static_block_body(ap->ast.get(), frame_stack, visiting_protos);
                    visiting_protos.erase(sid);
                    return ok;
                }
                return false;
            };
            return check_arm(b->args[1], 1) && check_arm(b->args[2], 2);
        }

        case K::Block: {
            if (!std::holds_alternative<Ast::ValueExpr>(b->args[0]->node)) {
                if (!can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos)) {
                    return false;
                }
            }
            if (!can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos)) {
                return false;
            }
            auto pid = analysis_.monomorphic_block_proto(e);
            if (!pid) return false;
            const Ast::AstValue* av = lookup_proto_val(*pid);
            if (!av) return false;
            const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data);
            if (!ap || !ap->ast) return false;
            return can_inline_static_block(e, ap->ast, frame_stack, visiting_protos);
        }

        default:
            for (const auto& arg : b->args) {
                if (!can_inline_static_block_body(arg.get(), frame_stack, visiting_protos)) {
                    return false;
                }
            }
            return true;
    }
}

llvm::Function* HybridLowerer::get_or_emit_sf_proto_fn(
    const std::vector<int32_t>& frame_ids,
    const Ast::ExprPtr& body) {
    const uint64_t body_sid = expr_struct_id(body);
    std::string key;
    for (int32_t fid : frame_ids) {
        key += std::to_string(fid);
        key.push_back(',');
    }
    key.push_back(':');
    key += std::to_string(body_sid);

    if (auto it = sf_proto_fn_cache_.find(key); it != sf_proto_fn_cache_.end()) {
        return it->second;
    }

    std::vector<llvm::Type*> param_tys;
    param_tys.reserve(2 + frame_ids.size());
    param_tys.push_back(ptr_ty_); // ctx
    param_tys.push_back(ptr_ty_); // out_is_break
    for (size_t i = 0; i < frame_ids.size(); ++i) {
        param_tys.push_back(ptr_ty_); // sf_i
    }

    auto* fn_ty = llvm::FunctionType::get(lang_val_ty_, param_tys, false);
    std::string fn_name = "lang_sf_proto_" + std::to_string(sf_fn_counter_++);
    auto* fn = llvm::Function::Create(fn_ty, llvm::Function::InternalLinkage, fn_name, &mod_);
    fn->getArg(0)->setName("ctx");
    fn->getArg(1)->setName("out_is_break");
    for (size_t i = 0; i < frame_ids.size(); ++i) {
        fn->getArg(static_cast<unsigned>(2 + i))->setName("sf_" + std::to_string(i));
    }

    sf_proto_fn_cache_.emplace(std::move(key), fn);

    {
        FnScopeGuard guard(*this, fn);
        for (size_t i = 0; i < frame_ids.size(); ++i) {
            const StaticFrameLayout& layout = get_or_create_static_frame_layout(frame_ids[i]);
            llvm::Value* sf_ptr = fn->getArg(static_cast<unsigned>(2 + i));
            active_static_frames_.push_back(bind_static_frame_from_ptr(layout, sf_ptr, nullptr));
        }
        active_inline_protos_.insert(body_sid);
        auto result = lower_expr(body);
        active_inline_protos_.erase(body_sid);
        if (result.has_value() && !builder_.GetInsertBlock()->getTerminator()) {
            emit_return(0, materialize_dyn(*result));
        }
    }
    return fn;
}

LoweredVal HybridLowerer::emit_call_sf_proto_and_check_break(llvm::Function* sf_fn) {
    ++scratch_ops_counter_;
    std::vector<llvm::Value*> call_args;
    call_args.reserve(2 + active_static_frames_.size());
    call_args.push_back(rt_ctx_arg_);
    call_args.push_back(sub_brk_slot_);
    for (const auto& f : active_static_frames_) {
        call_args.push_back(f.frame_ptr);
    }
    llvm::Value* res = builder_.CreateCall(sf_fn, call_args);
    return emit_check_sub_break(res);
}

std::optional<LoweredVal> HybridLowerer::emit_inline_static_block(
    const Ast::Expr* block_expr, const Ast::ExprPtr& body) {
    const int32_t b_id = analysis_.id_by_expr.at(block_expr);
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(b_id);

    llvm::AllocaInst* sf_alloca = create_entry_alloca(layout.struct_ty, ("sf.frame." + std::to_string(b_id)).c_str());
    sf_alloca->setAlignment(llvm::Align(layout.max_align));

    auto* exit_bb = llvm::BasicBlock::Create(ctx_, "sf.exit", current_fn_);
    ActiveStaticFrame frame = bind_static_frame_from_ptr(layout, sf_alloca, exit_bb);

    const uint64_t body_sid = expr_struct_id(body);
    active_inline_protos_.insert(body_sid);
    active_static_frames_.push_back(std::move(frame));

    auto fallthrough_val = lower_expr(body);
    llvm::BasicBlock* end_bb = builder_.GetInsertBlock();

    ActiveStaticFrame finished = std::move(active_static_frames_.back());
    active_static_frames_.pop_back();
    active_inline_protos_.erase(body_sid);

    if (fallthrough_val.has_value() && end_bb && !end_bb->getTerminator()) {
        StaticFallthroughPlan ft = build_fallthrough_plan(b_id, body.get());
        LoweredVal closed_val = std::move(*fallthrough_val);
        if (ft.valid) {
            if (ft.fields.empty()) {
                closed_val = ConstAstVal{&unit_ast_val_};
            } else {
                // Build canonical AstShape (preserving exact ZST field shapes too!) and emit as TypedVal.
                Ast::AstShape closed_sh;
                closed_sh.size = ft.total_size;
                closed_sh.align = ft.total_align;
                closed_sh.fields.reserve(ft.fields.size());
                for (const auto& ff : ft.fields) {
                    const Ast::AstShape* fsh = analysis_.shape_layout(ff.shape_id);
                    closed_sh.fields.push_back(Ast::AstField{
                        ff.name, ff.offset, fsh ? *fsh : Ast::AstShape{}, ff.mutability});
                }
                const int32_t closed_sh_id = analysis_.shapes.intern(closed_sh);
                llvm::AllocaInst* dst_alloca = create_entry_alloca(llvm_type_for_shape(closed_sh_id), "sf.closed");
                dst_alloca->setAlignment(llvm::Align(ft.total_align));
                if (ft.total_size > 0) {
                    builder_.CreateMemSet(
                        dst_alloca, llvm::ConstantInt::get(i8_ty_, 0),
                        llvm::ConstantInt::get(i64_ty_, ft.total_size),
                        llvm::MaybeAlign(static_cast<unsigned>(ft.total_align)));
                }
                for (const auto& ff : ft.fields) {
                    if (ff.size == 0) continue;
                    const auto& slot = finished.slots.at(ff.sym_id);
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
                closed_val = TypedVal{closed_sh_id, dst_alloca};
            }
        }
        finished.pending_exits.push_back(StaticFrameExit{builder_.GetInsertBlock(), std::move(closed_val)});
        builder_.CreateBr(finished.exit_bb);
    }

    if (finished.pending_exits.empty()) {
        finished.exit_bb->eraseFromParent();
        return std::nullopt;
    }

    if (finished.pending_exits.size() == 1) {
        builder_.SetInsertPoint(finished.exit_bb);
        return std::move(finished.pending_exits[0].val);
    }

    // Multiple exits: check if all share the same StaticPlace or same static ShapeId.
    if (const auto* first_p = std::get_if<StaticPlace>(&finished.pending_exits[0].val)) {
        bool all_same_place = true;
        for (size_t i = 1; i < finished.pending_exits.size(); ++i) {
            const auto* p = std::get_if<StaticPlace>(&finished.pending_exits[i].val);
            if (!p || !(*p == *first_p)) {
                all_same_place = false;
                break;
            }
        }
        if (all_same_place) {
            builder_.SetInsertPoint(finished.exit_bb);
            return *first_p;
        }
    }

    auto first_sh = shape_id_of_lowered(finished.pending_exits[0].val);
    bool all_same_shape = first_sh.has_value();
    if (all_same_shape) {
        for (size_t i = 1; i < finished.pending_exits.size(); ++i) {
            auto sh = shape_id_of_lowered(finished.pending_exits[i].val);
            if (!sh || *sh != *first_sh) {
                all_same_shape = false;
                break;
            }
        }
    }

    if (all_same_shape) {
        const int32_t sh_id = *first_sh;
        llvm::AllocaInst* res_alloca = create_entry_alloca(llvm_type_for_shape(sh_id), "sf.res");
        for (const auto& ex : finished.pending_exits) {
            builder_.SetInsertPoint(ex.from_bb->getTerminator());
            emit_store_lowered_to_ptr(res_alloca, sh_id, ex.val);
        }
        builder_.SetInsertPoint(finished.exit_bb);
        return TypedVal{sh_id, res_alloca};
    }

    // Heterogeneous exits: materialize each exit at its predecessor block and PHI(%LangVal).
    builder_.SetInsertPoint(finished.exit_bb);
    llvm::PHINode* phi = builder_.CreatePHI(
        lang_val_ty_, static_cast<unsigned>(finished.pending_exits.size()), "sf.res");
    for (const auto& ex : finished.pending_exits) {
        builder_.SetInsertPoint(ex.from_bb->getTerminator());
        llvm::Value* lv = materialize_dyn(ex.val);
        phi->addIncoming(lv, builder_.GetInsertBlock());
    }
    builder_.SetInsertPoint(finished.exit_bb);
    return DynVal{phi};
}

std::optional<LoweredVal> HybridLowerer::try_emit_inline_static_block(
    const Ast::BuiltinExpr& b,
    const Ast::Expr* expr,
    bool unwrap_deref) {
    if (auto pid = analysis_.monomorphic_block_proto(expr)) {
        if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                std::vector<int32_t> outer_ids;
                outer_ids.reserve(active_static_frames_.size());
                for (const auto& f : active_static_frames_) outer_ids.push_back(f.frame_id);
                std::unordered_set<uint64_t> visiting;
                if (can_inline_static_block(expr, ap->ast, outer_ids, visiting)) {
                    if (!lower_expr(b.args[0])) return std::nullopt;
                    auto mut_val = lower_expr(b.args[1]);
                    if (!mut_val) return std::nullopt;
                    auto out = emit_inline_static_block(expr, ap->ast);
                    if (!out) return std::nullopt;
                    if (unwrap_deref) {
                        return out;
                    }
                    llvm::Value* is_mut = emit_read_i8(*mut_val);
                    llvm::Value* boxed_out = materialize_dyn(*out);
                    ++scratch_ops_counter_;
                    return DynVal{builder_.CreateCall(
                        rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                        {rt_ctx_arg_, boxed_out, is_mut})};
                }
            }
        }
    }
    return std::nullopt;
}

std::optional<LoweredVal> HybridLowerer::emit_inline_monomorphic_proto_in_static_frame(int32_t proto_id) {
    const Ast::AstValue* av = lookup_proto_val(proto_id);
    if (!av) return std::nullopt;
    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
        return emit_intrinsic_body(*iv);
    }
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
        if (!ap->ast) return std::nullopt;
        const uint64_t sid = expr_struct_id(ap->ast);
        if (active_inline_protos_.count(sid)) {
            std::vector<int32_t> frame_ids;
            frame_ids.reserve(active_static_frames_.size());
            for (const auto& f : active_static_frames_) frame_ids.push_back(f.frame_id);
            llvm::Function* sf_fn = get_or_emit_sf_proto_fn(frame_ids, ap->ast);
            return emit_call_sf_proto_and_check_break(sf_fn);
        }
        active_inline_protos_.insert(sid);
        auto res = lower_expr(ap->ast);
        active_inline_protos_.erase(sid);
        return res;
    }
    return std::nullopt;
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
