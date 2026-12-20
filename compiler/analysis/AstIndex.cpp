#include "AstIndex.h"

#include "../runtime/AstValueBridge.h"
#include "../utility/Overloaded.h"

namespace reverSilly::Lang::Analysis {

AstIndex::AstIndex() : shape_arena_(sym_pool_) {
    shape_addrs_.push_back(0);
    shape_asts_.emplace_back();
    // Pre-register all 13 built-in .rodata shapes matching BuiltinShapeId (1..13).
    const uint64_t builtins[13] = {
        shape_arena_.unit_shape,        // SH_UNIT        = 1
        shape_arena_.raw1_shape,        // SH_RAW1        = 2
        shape_arena_.raw2_shape,        // SH_RAW2        = 3
        shape_arena_.raw4_shape,        // SH_RAW4        = 4
        shape_arena_.raw8_shape,        // SH_RAW8        = 5
        shape_arena_.symbol_shape,      // SH_SYMBOL      = 6
        shape_arena_.pointer_shape,     // SH_POINTER     = 7
        shape_arena_.prototype_shape,   // SH_PROTOTYPE   = 8
        shape_arena_.handle_shape,      // SH_HANDLE      = 9
        shape_arena_.field_map_shape,   // SH_FIELD_MAP   = 10
        shape_arena_.field_entry_shape, // SH_FIELD_ENTRY = 11
        shape_arena_.shape_meta,        // SH_SHAPE_META  = 12
        shape_arena_.proto_desc_shape,  // SH_PROTO_DESC  = 13
    };
    for (uint64_t addr : builtins) {
        (void)register_shape_addr(addr);
    }
}

int32_t AstIndex::register_shape_addr(uint64_t addr) const {
    if (auto it = shape_id_by_addr_.find(addr); it != shape_id_by_addr_.end()) {
        return it->second;
    }
    const int32_t id = static_cast<int32_t>(shape_addrs_.size());
    shape_addrs_.push_back(addr);
    shape_asts_.push_back(
        Runtime::reify_shape(sym_pool_, reinterpret_cast<const Runtime::ShapeLayout*>(addr)));
    shape_id_by_addr_.emplace(addr, id);
    return id;
}

int32_t AstIndex::intern_shape(const Ast::AstShape& shape) const {
    return register_shape_addr(Runtime::intern_ast_shape(sym_pool_, shape_arena_, shape));
}

const Ast::AstShape* AstIndex::shape_layout(int32_t id) const noexcept {
    return (id > 0 && static_cast<size_t>(id) < shape_asts_.size())
        ? &shape_asts_[static_cast<size_t>(id)] : nullptr;
}

const Runtime::ShapeLayout* AstIndex::runtime_shape(int32_t id) const noexcept {
    return (id > 0 && static_cast<size_t>(id) < shape_addrs_.size())
        ? reinterpret_cast<const Runtime::ShapeLayout*>(shape_addrs_[static_cast<size_t>(id)]) : nullptr;
}

std::shared_ptr<AstIndex> AstIndex::build(const Ast::ExprPtr& root) {
    auto idx = std::make_shared<AstIndex>();
    idx->root_ = root;
    idx->exprs_.push_back(nullptr);       // ExprId 0 reserved for root frame
    idx->values_.push_back(nullptr);      // ValueId 0 reserved for root proto
    idx->value_shapes_.push_back(SH_PROTOTYPE);
    if (root) {
        idx->ast_proto_ids_.push_back(0);
        idx->ast_proto_id_by_root_.emplace(root.get(), 0);
        idx->visit_expr(root);
    }
    return idx;
}

std::string AstIndex::value_key(const Ast::AstValue& av, bool intern_children) const {
    return Ast::ast_value_key(
        av,
        [&](const Ast::AstShape& s) { return std::to_string(intern_shape(s)); },
        [](const Ast::ExprPtr& ast) -> uint64_t {
            return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ast.get()));
        },
        [&](const Ast::AstValue& child) -> uint64_t {
            if (intern_children) {
                return static_cast<uint64_t>(const_cast<AstIndex*>(this)->intern_value(child));
            }
            return static_cast<uint64_t>(value_id(child).value_or(0));
        });
}

int32_t AstIndex::compute_value_shape(const Ast::AstValue& av, int32_t vid) const {
    auto* mut_self = (vid > 0) ? const_cast<AstIndex*>(this) : nullptr;
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::RawBytes& rb) -> int32_t {
                return intern_shape(Ast::AstShape{rb.bytes.size(), rb.align ? rb.align : 1, {}});
            },
            [&](const Ast::SymbolVal&) -> int32_t {
                return SH_SYMBOL;
            },
            [&](const Ast::ShapeVal& sv) -> int32_t {
                if (mut_self) (void)intern_shape(sv.shape);
                return SH_POINTER;
            },
            [&](const Ast::AstProtoVal& pv) -> int32_t {
                if (mut_self) {
                    mut_self->ast_proto_ids_.push_back(vid);
                    if (pv.ast) {
                        mut_self->ast_proto_id_by_root_.emplace(pv.ast.get(), vid);
                        mut_self->visit_expr(pv.ast);
                    }
                }
                return SH_PROTO_DESC;
            },
            [&](const Ast::IntrinsicVal& iv) -> int32_t {
                if (mut_self) {
                    mut_self->intrinsic_id_by_key_.emplace(Ast::intrinsic_spec_key(iv.spec), vid);
                }
                return SH_PROTO_DESC;
            },
            [&](const Ast::FfiExternVal& fv) -> int32_t {
                if (mut_self) (void)intern_shape(fv.ret);
                return SH_PROTO_DESC;
            },
            [&](const Ast::FfiBindPtrVal&) -> int32_t {
                return SH_PROTO_DESC;
            },
            [&](const Ast::StructVal& st) -> int32_t {
                Ast::AstShape shape{st.size, st.align ? st.align : 1, {}};
                shape.fields.reserve(st.fields.size());
                for (const auto& f : st.fields) {
                    int32_t child_sh = mut_self
                        ? value_shapes_[static_cast<size_t>(mut_self->intern_value(f.value))]
                        : shape_of_value(f.value);
                    const Ast::AstShape* csh = shape_layout(child_sh);
                    shape.fields.push_back(Ast::AstField{f.name, f.offset, csh ? *csh : Ast::AstShape{}, f.mutability});
                }
                return intern_shape(shape);
            },
        },
        av.data);
}

int32_t AstIndex::intern_value(const Ast::AstValue& av) {
    if (auto it = value_id_by_ptr_.find(&av); it != value_id_by_ptr_.end()) return it->second;
    std::string key = value_key(av, /*intern_children=*/true);
    if (auto it = value_id_by_key_.find(key); it != value_id_by_key_.end()) {
        value_id_by_ptr_.emplace(&av, it->second);
        return it->second;
    }
    const int32_t vid = static_cast<int32_t>(values_.size());
    value_id_by_key_.emplace(std::move(key), vid);
    value_id_by_ptr_.emplace(&av, vid);
    values_.push_back(&av);
    value_shapes_.push_back(0);
    value_shapes_[static_cast<size_t>(vid)] = compute_value_shape(av, vid);
    return vid;
}

int32_t AstIndex::visit_expr(const Ast::ExprPtr& expr) {
    if (!expr) return -1;
    auto [it, is_new] = expr_id_by_ptr_.emplace(expr.get(), static_cast<int32_t>(exprs_.size()));
    const int32_t eid = it->second;
    if (!is_new) return eid;
    exprs_.push_back(expr.get());

    std::visit(
        Utility::Overloaded{
            [&](const Ast::ValueExpr& v) { (void)intern_value(v.value); },
            [&](const Ast::BuiltinExpr& b) { for (const auto& a : b.args) visit_expr(a); },
            [&](const Ast::SequenceExpr& s) { for (const auto& x : s.items) visit_expr(x); },
        },
        expr->node);
    return eid;
}

std::optional<int32_t> AstIndex::expr_id(const Ast::Expr* e) const noexcept {
    if (!e) return std::nullopt;
    auto it = expr_id_by_ptr_.find(e);
    return it != expr_id_by_ptr_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

std::optional<int32_t> AstIndex::ast_proto_id(const Ast::Expr* proto_root) const noexcept {
    if (!proto_root) return std::nullopt;
    auto it = ast_proto_id_by_root_.find(proto_root);
    return it != ast_proto_id_by_root_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

std::optional<int32_t> AstIndex::value_id(const Ast::AstValue& av) const {
    if (auto it = value_id_by_ptr_.find(&av); it != value_id_by_ptr_.end()) {
        return it->second;
    }
    if (const auto* pv = std::get_if<Ast::AstProtoVal>(&av.data); pv && pv->ast) {
        if (auto it = ast_proto_id_by_root_.find(pv->ast.get()); it != ast_proto_id_by_root_.end()) {
            return it->second;
        }
    }
    auto it = value_id_by_key_.find(value_key(av, /*intern_children=*/false));
    return it != value_id_by_key_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

std::optional<int32_t> AstIndex::intrinsic_proto_id(const Ast::AstIntrinsicSpec& spec) const {
    auto it = intrinsic_id_by_key_.find(Ast::intrinsic_spec_key(spec));
    return it != intrinsic_id_by_key_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

const Ast::AstValue* AstIndex::value(int32_t vid) const noexcept {
    return (vid > 0 && static_cast<size_t>(vid) < values_.size()) ? values_[static_cast<size_t>(vid)] : nullptr;
}

int32_t AstIndex::value_shape(int32_t vid) const noexcept {
    return (vid >= 0 && static_cast<size_t>(vid) < value_shapes_.size()) ? value_shapes_[static_cast<size_t>(vid)] : 0;
}

int32_t AstIndex::shape_of_value(const Ast::AstValue& av) const {
    if (auto vid = value_id(av)) return value_shape(*vid);
    return compute_value_shape(av, 0);
}

const Ast::Expr* AstIndex::proto_root(int32_t pid) const noexcept {
    if (pid == 0) return root_.get();
    const Ast::AstValue* av = value(pid);
    if (!av) return nullptr;
    const auto* pv = std::get_if<Ast::AstProtoVal>(&av->data);
    return pv ? pv->ast.get() : nullptr;
}

} // namespace reverSilly::Lang::Analysis
