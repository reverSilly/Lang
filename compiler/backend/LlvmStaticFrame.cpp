#include "LlvmLowerer.h"

#if defined(LANG_HAS_LLVM)

#include <algorithm>

namespace reverSilly::Lang::Backend::Detail {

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
        sl.scalar_ty = scalar_ty_for_builtin_shape(shape_id);
        if (sl.align > layout.max_align) layout.max_align = sl.align;

        if (sl.size > 0) {
            sl.shape_field_idx = static_cast<uint32_t>(struct_fields.size());
            struct_fields.push_back(i64_ty_);
            sl.data_field_idx = static_cast<uint32_t>(struct_fields.size());
            if (sl.scalar_ty) {
                struct_fields.push_back(sl.scalar_ty);
            } else if (sl.align >= 8 && (sl.size % 8 == 0)) {
                struct_fields.push_back(llvm::ArrayType::get(i64_ty_, sl.size / 8));
            } else if (sl.align >= 4 && (sl.size % 4 == 0)) {
                struct_fields.push_back(llvm::ArrayType::get(i32_ty_, sl.size / 4));
            } else if (sl.align >= 2 && (sl.size % 2 == 0)) {
                struct_fields.push_back(llvm::ArrayType::get(i16_ty_, sl.size / 2));
            } else {
                struct_fields.push_back(llvm::ArrayType::get(i8_ty_, sl.size));
            }
        }
        layout.slots.push_back(std::move(sl));
    }

    if (struct_fields.empty()) {
        struct_fields.push_back(i8_ty_);
    }
    layout.struct_ty = llvm::StructType::create(ctx_, struct_fields, "SF." + std::to_string(frame_id));
    auto [ins_it, _] = sf_layout_cache_.emplace(frame_id, std::move(layout));
    return ins_it->second;
}

HybridLowerer::ActiveStaticFrame HybridLowerer::bind_static_frame_from_ptr(
    const StaticFrameLayout& layout,
    llvm::Value* frame_ptr,
    llvm::BasicBlock* exit_bb,
    llvm::PHINode* exit_phi) {
    ActiveStaticFrame frame;
    frame.frame_id = layout.frame_id;
    frame.frame_ptr = frame_ptr;
    frame.struct_ty = layout.struct_ty;
    frame.exit_bb = exit_bb;
    frame.exit_phi = exit_phi;

    for (const auto& sl : layout.slots) {
        StaticSlotInfo info;
        info.sym_id = sl.sym_id;
        info.shape_id = sl.shape_id;
        info.size = sl.size;
        info.align = sl.align;
        info.scalar_ty = sl.scalar_ty;
        if (sl.size > 0) {
            info.shape_ptr = builder_.CreateStructGEP(
                layout.struct_ty, frame_ptr, sl.shape_field_idx, ("sf.sh." + sl.name).c_str());
            info.data_ptr = builder_.CreateStructGEP(
                layout.struct_ty, frame_ptr, sl.data_field_idx, ("sf." + sl.name).c_str());
        }
        frame.sym_name_to_id.emplace(sl.name, sl.sym_id);
        frame.slots.emplace(sl.sym_id, info);
    }
    return frame;
}

const HybridLowerer::StaticSlotInfo* HybridLowerer::find_current_static_slot_by_name(std::string_view slot_name) const {
    if (active_static_frames_.empty()) return nullptr;
    const auto& cur = active_static_frames_.back();
    auto nit = cur.sym_name_to_id.find(std::string(slot_name));
    if (nit == cur.sym_name_to_id.end()) return nullptr;
    auto sit = cur.slots.find(nit->second);
    return (sit != cur.slots.end()) ? &sit->second : nullptr;
}

void HybridLowerer::emit_store_static_slot(const StaticSlotInfo& slot, llvm::Value* lang_val) {
    if (slot.size == 0) return;
    llvm::Value* sh = builder_.CreateExtractValue(lang_val, {0});
    builder_.CreateStore(sh, slot.shape_ptr);
    if (slot.scalar_ty) {
        llvm::Value* sv = emit_read_scalar(lang_val, slot.scalar_ty);
        builder_.CreateStore(sv, slot.data_ptr);
    } else {
        llvm::Value* off = builder_.CreateExtractValue(lang_val, {1});
        llvm::Value* src_ptr = scratch_data_ptr(off);
        builder_.CreateMemCpy(
            slot.data_ptr, llvm::MaybeAlign(static_cast<unsigned>(slot.align)),
            src_ptr, llvm::MaybeAlign(1),
            llvm::ConstantInt::get(i64_ty_, slot.size));
    }
}

llvm::Value* HybridLowerer::emit_load_static_slot(const StaticSlotInfo& slot) {
    if (slot.size == 0) {
        return emit_make_unit();
    }
    llvm::Value* sh = builder_.CreateLoad(i64_ty_, slot.shape_ptr);
    if (slot.scalar_ty) {
        llvm::Value* sv = builder_.CreateLoad(slot.scalar_ty, slot.data_ptr);
        return emit_push_scalar(sh, sv, slot.size, slot.align);
    }
    return emit_push_bytes(sh, slot.data_ptr, slot.size, slot.align);
}

void HybridLowerer::emit_break_current(llvm::Value* val) {
    if (!active_static_frames_.empty()) {
        auto& cur = active_static_frames_.back();
        if (cur.exit_bb != nullptr) {
            llvm::BasicBlock* from_bb = builder_.GetInsertBlock();
            cur.exit_phi->addIncoming(val, from_bb);
            builder_.CreateBr(cur.exit_bb);
            return;
        }
    }
    emit_return(1, val);
}

llvm::Value* HybridLowerer::emit_read_slot_val(std::string_view slot_name) {
    if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
        return emit_load_static_slot(*slot);
    }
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
        if (slot->data_ptr) {
            return builder_.CreateLoad(ty, slot->data_ptr);
        }
    }
    return emit_read_scalar(emit_read_slot_val(slot_name), ty);
}

llvm::Value* HybridLowerer::emit_read_slot_data_ptr(std::string_view slot_name) {
    if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
        if (slot->data_ptr) {
            return slot->data_ptr;
        }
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

int HybridLowerer::resolve_active_static_frame_idx(const Ast::Expr* e) const {
    if (active_static_frames_.empty() || !e) return -1;
    const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
    if (!b) return -1;
    if (b->kind == Ast::BuiltinKind::This) {
        return static_cast<int>(active_static_frames_.size()) - 1;
    }
    if (b->kind == Ast::BuiltinKind::Parent && !b->args.empty()) {
        int inner = resolve_active_static_frame_idx(b->args[0].get());
        if (inner > 0) return inner - 1;
        if (inner == 0) return -2; // dynamic Runtime parent of outermost static frame (= lang_rt_this)
        return -1;
    }
    return -1;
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
        if (inner == 0) return -2;
        return -1;
    }
    return -1;
}

HybridLowerer::StaticSlotInfo* HybridLowerer::resolve_static_slot_target(const Ast::Expr* ptr_e) {
    if (active_static_frames_.empty() || !ptr_e) return nullptr;
    const auto* b = std::get_if<Ast::BuiltinExpr>(&ptr_e->node);
    if (!b || b->kind != Ast::BuiltinKind::Field || b->args.size() < 2) return nullptr;
    int fidx = resolve_active_static_frame_idx(b->args[0].get());
    if (fidx < 0) return nullptr;
    auto eit = analysis_.id_by_expr.find(b->args[1].get());
    if (eit == analysis_.id_by_expr.end()) return nullptr;
    auto sit = analysis_.expr_const_syms.find(eit->second);
    if (sit == analysis_.expr_const_syms.end()) return nullptr;
    auto& slots = active_static_frames_[static_cast<size_t>(fidx)].slots;
    auto slit = slots.find(sit->second);
    return (slit != slots.end()) ? &slit->second : nullptr;
}

std::optional<HybridLowerer::StaticFieldTarget> HybridLowerer::resolve_static_field_chain(const Ast::Expr* ptr_e) {
    if (active_static_frames_.empty() || !ptr_e) return std::nullopt;
    std::vector<int32_t> field_syms;
    const Ast::Expr* cur = ptr_e;
    int root_fidx = -1;
    while (cur) {
        const auto* b = std::get_if<Ast::BuiltinExpr>(&cur->node);
        if (!b || b->kind != Ast::BuiltinKind::Field || b->args.size() < 2) return std::nullopt;
        auto eit = analysis_.id_by_expr.find(b->args[1].get());
        if (eit == analysis_.id_by_expr.end()) return std::nullopt;
        auto sit = analysis_.expr_const_syms.find(eit->second);
        if (sit == analysis_.expr_const_syms.end()) return std::nullopt;
        field_syms.push_back(sit->second);
        int fidx = resolve_active_static_frame_idx(b->args[0].get());
        if (fidx >= 0) {
            root_fidx = fidx;
            break;
        }
        cur = b->args[0].get();
    }
    if (root_fidx < 0 || field_syms.empty()) return std::nullopt;

    const int32_t root_sym = field_syms.back();
    auto& slots = active_static_frames_[static_cast<size_t>(root_fidx)].slots;
    auto slit = slots.find(root_sym);
    if (slit == slots.end()) return std::nullopt;

    StaticSlotInfo* root_slot = &slit->second;
    if (field_syms.size() == 1) {
        return StaticFieldTarget{root_slot, 0, root_slot->size, root_slot->align, true, root_slot->shape_id, {}};
    }

    const Ast::AstShape* cur_sh = analysis_.shape_layout(root_slot->shape_id);
    if (!cur_sh) return std::nullopt;
    uint64_t total_off = 0;
    for (size_t i = field_syms.size() - 1; i > 0; --i) {
        std::string_view fname = analysis_.symbols.name(static_cast<uint32_t>(field_syms[i - 1]));
        const Ast::AstField* found = nullptr;
        for (const auto& f : cur_sh->fields) {
            if (f.name == fname) { found = &f; break; }
        }
        if (!found) return std::nullopt;
        total_off += found->offset;
        cur_sh = &found->shape;
    }
    const int32_t leaf_sh_id = analysis_.shapes.intern(*cur_sh);
    return StaticFieldTarget{
        root_slot, total_off, cur_sh->size, cur_sh->align ? cur_sh->align : 1, false, leaf_sh_id, *cur_sh};
}

llvm::Value* HybridLowerer::emit_load_static_field(const StaticFieldTarget& ft) {
    if (ft.is_whole_slot) {
        return emit_load_static_slot(*ft.root_slot);
    }
    if (ft.size == 0) {
        return emit_make_unit();
    }
    llvm::Value* sh_addr = emit_builtin_shape_addr(ft.leaf_shape_id);
    if (!sh_addr) {
        // Composite sub-field: intern ShapeVal into module constant table to obtain cached ShapeLayout*.
        llvm::Value* sh_ptr_val = emit_load_const(intern_const_value(Ast::AstValue(Ast::ShapeVal{ft.leaf_shape})));
        sh_addr = emit_read_scalar(sh_ptr_val, i64_ty_);
    }
    llvm::Value* field_ptr = (ft.byte_offset == 0)
        ? ft.root_slot->data_ptr
        : builder_.CreateInBoundsGEP(
              i8_ty_, ft.root_slot->data_ptr, llvm::ConstantInt::get(i64_ty_, ft.byte_offset));
    if (llvm::Type* sty = scalar_ty_for_builtin_shape(ft.leaf_shape_id)) {
        llvm::Value* sv = builder_.CreateLoad(sty, field_ptr);
        return emit_push_scalar(sh_addr, sv, ft.size, ft.align);
    }
    return emit_push_bytes(sh_addr, field_ptr, ft.size, ft.align);
}

void HybridLowerer::emit_store_static_field(const StaticFieldTarget& ft, llvm::Value* lang_val) {
    if (ft.is_whole_slot) {
        emit_store_static_slot(*ft.root_slot, lang_val);
        return;
    }
    if (ft.size == 0) return;
    llvm::Value* field_ptr = (ft.byte_offset == 0)
        ? ft.root_slot->data_ptr
        : builder_.CreateInBoundsGEP(
              i8_ty_, ft.root_slot->data_ptr, llvm::ConstantInt::get(i64_ty_, ft.byte_offset));
    llvm::Value* off = builder_.CreateExtractValue(lang_val, {1});
    llvm::Value* src_ptr = scratch_data_ptr(off);
    builder_.CreateMemCpy(
        field_ptr, llvm::MaybeAlign(static_cast<unsigned>(ft.align)),
        src_ptr, llvm::MaybeAlign(1),
        llvm::ConstantInt::get(i64_ty_, ft.size));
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
            // Greatest fixpoint: a recursive back-edge never falls through on its own;
            // non-breaking exits must come from a non-recursive arm.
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
        [&](const auto& op) -> bool {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, Ast::AstIntBinOp> ||
                          std::is_same_v<T, Ast::AstFloatBinOp> ||
                          std::is_same_v<T, Ast::AstCmpOp>) {
                return frame_has_static_slot_name(frame_id, op.lhs) &&
                       frame_has_static_slot_name(frame_id, op.rhs);
            } else if constexpr (std::is_same_v<T, Ast::AstIntUnaryOp> ||
                                 std::is_same_v<T, Ast::AstCastOp>) {
                return frame_has_static_slot_name(frame_id, op.src);
            } else {
                return false;
            }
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

    auto lookup_slot_shape = [&](int32_t sym_id) -> const Ast::AstShape* {
        auto it = analysis_.frame_static_slots.find(frame_id);
        if (it == analysis_.frame_static_slots.end()) return nullptr;
        for (const auto& [s, sh] : it->second) {
            if (s == sym_id) return analysis_.shape_layout(sh);
        }
        return nullptr;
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
        const Ast::AstShape* sh = lookup_slot_shape(sym_id);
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
        // Recursive #block: only safe to lower as standalone @lang_sf_block_<N> when
        // it does not sit inside a different outer static frame that it might traverse via #parent.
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
                // Step 1c-B2: recursive #evaluate within the same static frame stack
                // lowers via specialized @lang_sf_proto_<N>(ctx, out_brk, sf_0, ...).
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
                    // Step 1c-B2: recursive #branch arm lowers via @lang_sf_proto_<N>.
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

    // Insert into cache BEFORE lowering body so self-/mutual-recursive calls resolve cleanly.
    sf_proto_fn_cache_.emplace(std::move(key), fn);

    {
        FnScopeGuard guard(*this, fn);
        for (size_t i = 0; i < frame_ids.size(); ++i) {
            const StaticFrameLayout& layout = get_or_create_static_frame_layout(frame_ids[i]);
            llvm::Value* sf_ptr = fn->getArg(static_cast<unsigned>(2 + i));
            active_static_frames_.push_back(bind_static_frame_from_ptr(layout, sf_ptr, nullptr, nullptr));
        }
        active_inline_protos_.insert(body_sid);
        llvm::Value* result = lower_expr(body);
        active_inline_protos_.erase(body_sid);
        if (result != nullptr && !builder_.GetInsertBlock()->getTerminator()) {
            emit_return(0, result);
        }
    }
    return fn;
}

llvm::Value* HybridLowerer::emit_call_sf_proto_and_check_break(llvm::Function* sf_fn) {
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

llvm::Value* HybridLowerer::emit_inline_static_block(const Ast::Expr* block_expr, const Ast::ExprPtr& body) {
    const int32_t b_id = analysis_.id_by_expr.at(block_expr);
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(b_id);

    llvm::AllocaInst* sf_alloca = create_entry_alloca(layout.struct_ty, ("sf.frame." + std::to_string(b_id)).c_str());
    sf_alloca->setAlignment(llvm::Align(layout.max_align));

    auto* exit_bb = llvm::BasicBlock::Create(ctx_, "sf.exit", current_fn_);
    auto* exit_phi = llvm::PHINode::Create(lang_val_ty_, 2, "sf.res", exit_bb);

    ActiveStaticFrame frame = bind_static_frame_from_ptr(layout, sf_alloca, exit_bb, exit_phi);

    const uint64_t body_sid = expr_struct_id(body);
    active_inline_protos_.insert(body_sid);
    active_static_frames_.push_back(std::move(frame));

    llvm::Value* fallthrough_val = lower_expr(body);
    llvm::BasicBlock* end_bb = builder_.GetInsertBlock();

    ActiveStaticFrame finished = std::move(active_static_frames_.back());
    active_static_frames_.pop_back();
    active_inline_protos_.erase(body_sid);

    if (fallthrough_val != nullptr && end_bb && !end_bb->getTerminator()) {
        StaticFallthroughPlan ft = build_fallthrough_plan(b_id, body.get());
        llvm::Value* closed_val = fallthrough_val;
        if (ft.valid) {
            const uint64_t n = static_cast<uint64_t>(ft.fields.size());
            llvm::Value* closed_sh = nullptr;
            if (n == 0) {
                closed_sh = builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
                closed_val = emit_make_unit();
            } else {
                auto* names_ty = llvm::ArrayType::get(ptr_ty_, n);
                auto* u64s_ty = llvm::ArrayType::get(i64_ty_, n);
                auto* muts_ty = llvm::ArrayType::get(i8_ty_, n);
                llvm::AllocaInst* names_arr = create_entry_alloca(names_ty, "sft.names");
                llvm::AllocaInst* lens_arr = create_entry_alloca(u64s_ty, "sft.lens");
                llvm::AllocaInst* offs_arr = create_entry_alloca(u64s_ty, "sft.offs");
                llvm::AllocaInst* muts_arr = create_entry_alloca(muts_ty, "sft.muts");
                llvm::AllocaInst* subs_arr = create_entry_alloca(u64s_ty, "sft.subs");
                llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
                for (uint64_t i = 0; i < n; ++i) {
                    const auto& ff = ft.fields[static_cast<size_t>(i)];
                    const auto& slot = finished.slots.at(ff.sym_id);
                    llvm::Value* idx = llvm::ConstantInt::get(i64_ty_, i);
                    llvm::Value* fn_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(ff.name.data()), ff.name.size(), ".sftn");
                    llvm::Value* f_sh = (slot.size > 0)
                        ? static_cast<llvm::Value*>(builder_.CreateLoad(i64_ty_, slot.shape_ptr))
                        : builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
                    builder_.CreateStore(fn_ptr, builder_.CreateInBoundsGEP(names_ty, names_arr, {zero, idx}));
                    builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, ff.name.size()), builder_.CreateInBoundsGEP(u64s_ty, lens_arr, {zero, idx}));
                    builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, ff.offset), builder_.CreateInBoundsGEP(u64s_ty, offs_arr, {zero, idx}));
                    builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, ff.mutability), builder_.CreateInBoundsGEP(muts_ty, muts_arr, {zero, idx}));
                    builder_.CreateStore(f_sh, builder_.CreateInBoundsGEP(u64s_ty, subs_arr, {zero, idx}));
                }
                closed_sh = builder_.CreateCall(
                    rt_fn("lang_rt_make_shape_struct", i64_ty_,
                          {ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
                    {rt_ctx_arg_,
                     llvm::ConstantInt::get(i64_ty_, ft.total_size),
                     llvm::ConstantInt::get(i64_ty_, ft.total_align),
                     llvm::ConstantInt::get(i64_ty_, n),
                     names_arr, lens_arr, offs_arr, muts_arr, subs_arr});

                llvm::Value* dst_off = builder_.CreateCall(
                    rt_fn("lang_rt_scratch_alloc", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                    {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, ft.total_size),
                     llvm::ConstantInt::get(i64_ty_, ft.total_align)});
                llvm::Value* dst_base = scratch_data_ptr(dst_off);
                if (ft.total_size > 0) {
                    builder_.CreateMemSet(
                        dst_base, llvm::ConstantInt::get(i8_ty_, 0),
                        llvm::ConstantInt::get(i64_ty_, ft.total_size),
                        llvm::MaybeAlign(static_cast<unsigned>(ft.total_align)));
                }
                for (const auto& ff : ft.fields) {
                    if (ff.size == 0) continue;
                    const auto& slot = finished.slots.at(ff.sym_id);
                    llvm::Value* f_dst = (ff.offset == 0)
                        ? dst_base
                        : builder_.CreateInBoundsGEP(i8_ty_, dst_base, llvm::ConstantInt::get(i64_ty_, ff.offset));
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
                closed_val = make_lang_val(closed_sh, dst_off);
            }
        }
        finished.exit_phi->addIncoming(closed_val, builder_.GetInsertBlock());
        builder_.CreateBr(finished.exit_bb);
    }

    builder_.SetInsertPoint(finished.exit_bb);
    if (finished.exit_phi->getNumIncomingValues() == 0) {
        finished.exit_phi->eraseFromParent();
        builder_.CreateUnreachable();
        return nullptr;
    }
    return finished.exit_phi;
}

llvm::Value* HybridLowerer::try_emit_inline_static_block(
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
                    if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                        if (!lower_expr(b.args[0])) return nullptr;
                    }
                    llvm::Value* mut_val = nullptr;
                    if (!unwrap_deref || !std::holds_alternative<Ast::ValueExpr>(b.args[1]->node)) {
                        mut_val = lower_expr(b.args[1]);
                        if (!mut_val) return nullptr;
                    }
                    llvm::Value* out = emit_inline_static_block(expr, ap->ast);
                    if (!out) return nullptr;
                    if (unwrap_deref) {
                        return out;
                    }
                    llvm::Value* is_mut = emit_read_scalar(mut_val, i8_ty_);
                    return builder_.CreateCall(
                        rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                        {rt_ctx_arg_, out, is_mut});
                }
            }
        }
    }
    return nullptr;
}

llvm::Value* HybridLowerer::emit_inline_monomorphic_proto_in_static_frame(int32_t proto_id) {
    const Ast::AstValue* av = lookup_proto_val(proto_id);
    if (!av) return nullptr;
    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
        return emit_intrinsic_body(*iv);
    }
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
        if (!ap->ast) return nullptr;
        const uint64_t sid = expr_struct_id(ap->ast);
        if (active_inline_protos_.count(sid)) {
            // Recursive #evaluate / #branch arm inside active static frame stack:
            // emit/reuse specialized @lang_sf_proto_<N>(ctx, out_is_break, sf_0, ...).
            std::vector<int32_t> frame_ids;
            frame_ids.reserve(active_static_frames_.size());
            for (const auto& f : active_static_frames_) frame_ids.push_back(f.frame_id);
            llvm::Function* sf_fn = get_or_emit_sf_proto_fn(frame_ids, ap->ast);
            return emit_call_sf_proto_and_check_break(sf_fn);
        }
        active_inline_protos_.insert(sid);
        llvm::Value* res = lower_expr(ap->ast);
        active_inline_protos_.erase(sid);
        return res;
    }
    return nullptr;
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
