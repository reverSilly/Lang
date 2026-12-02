#include "AstIndex.h"

#include "../utility/Overloaded.h"

namespace reverSilly::Lang::Ast {

std::shared_ptr<AstIndex> AstIndex::build(const ExprPtr& root) {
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

std::string AstIndex::value_key(const AstValue& av, bool intern_children) const {
    return ast_value_key(
        av,
        symbols_,
        shapes_,
        [](const ExprPtr& ast) -> uint64_t {
            return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ast.get()));
        },
        [&](const AstValue& child) -> uint64_t {
            if (intern_children) {
                return static_cast<uint64_t>(const_cast<AstIndex*>(this)->intern_value(child));
            }
            return static_cast<uint64_t>(value_id(child).value_or(0));
        });
}

int32_t AstIndex::compute_value_shape(const AstValue& av, int32_t vid) const {
    auto* mut_self = (vid > 0) ? const_cast<AstIndex*>(this) : nullptr;
    return std::visit(
        Utility::Overloaded{
            [&](const RawBytes& rb) -> int32_t {
                return shapes_.intern(AstShape{rb.bytes.size(), rb.align ? rb.align : 1, {}});
            },
            [&](const SymbolVal& sv) -> int32_t {
                if (mut_self) (void)symbols_.intern(sv.name);
                return SH_SYMBOL;
            },
            [&](const ShapeVal& sv) -> int32_t {
                if (mut_self) (void)shapes_.intern(sv.shape);
                return SH_POINTER;
            },
            [&](const AstProtoVal& pv) -> int32_t {
                if (mut_self) {
                    mut_self->ast_proto_ids_.push_back(vid);
                    if (pv.ast) {
                        mut_self->ast_proto_id_by_root_.emplace(pv.ast.get(), vid);
                        mut_self->visit_expr(pv.ast);
                    }
                }
                return SH_PROTOTYPE;
            },
            [&](const IntrinsicVal& iv) -> int32_t {
                if (mut_self) {
                    mut_self->intrinsic_id_by_key_.emplace(intrinsic_spec_key(iv.spec, symbols_), vid);
                }
                return SH_PROTOTYPE;
            },
            [&](const FfiExternVal& fv) -> int32_t {
                if (mut_self) (void)shapes_.intern(fv.ret);
                return SH_PROTOTYPE;
            },
            [&](const FfiBindPtrVal&) -> int32_t {
                return SH_PROTOTYPE;
            },
            [&](const StructVal& st) -> int32_t {
                AstShape shape{st.size, st.align ? st.align : 1, {}};
                shape.fields.reserve(st.fields.size());
                for (const auto& f : st.fields) {
                    int32_t child_sh = 0;
                    if (mut_self) {
                        (void)symbols_.intern(f.name);
                        child_sh = value_shapes_[static_cast<size_t>(mut_self->intern_value(f.value))];
                    } else {
                        child_sh = shape_of_value(f.value);
                    }
                    const AstShape* csh = shapes_.layout(child_sh);
                    shape.fields.push_back(AstField{f.name, f.offset, csh ? *csh : AstShape{}, f.mutability});
                }
                return shapes_.intern(shape);
            },
        },
        av.data);
}

int32_t AstIndex::intern_value(const AstValue& av) {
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

int32_t AstIndex::visit_expr(const ExprPtr& expr) {
    if (!expr) return -1;
    auto [it, is_new] = expr_id_by_ptr_.emplace(expr.get(), static_cast<int32_t>(exprs_.size()));
    const int32_t eid = it->second;
    if (!is_new) return eid;
    exprs_.push_back(expr.get());

    std::visit(
        Utility::Overloaded{
            [&](const ValueExpr& v) { (void)intern_value(v.value); },
            [&](const BuiltinExpr& b) { for (const auto& a : b.args) visit_expr(a); },
            [&](const SequenceExpr& s) { for (const auto& x : s.items) visit_expr(x); },
        },
        expr->node);
    return eid;
}

std::optional<int32_t> AstIndex::expr_id(const Expr* e) const noexcept {
    if (!e) return std::nullopt;
    auto it = expr_id_by_ptr_.find(e);
    return it != expr_id_by_ptr_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

std::optional<int32_t> AstIndex::ast_proto_id(const Expr* proto_root) const noexcept {
    if (!proto_root) return std::nullopt;
    auto it = ast_proto_id_by_root_.find(proto_root);
    return it != ast_proto_id_by_root_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

std::optional<int32_t> AstIndex::value_id(const AstValue& av) const {
    if (auto it = value_id_by_ptr_.find(&av); it != value_id_by_ptr_.end()) {
        return it->second;
    }
    if (const auto* pv = std::get_if<AstProtoVal>(&av.data); pv && pv->ast) {
        if (auto it = ast_proto_id_by_root_.find(pv->ast.get()); it != ast_proto_id_by_root_.end()) {
            return it->second;
        }
    }
    auto it = value_id_by_key_.find(value_key(av, /*intern_children=*/false));
    return it != value_id_by_key_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

std::optional<int32_t> AstIndex::intrinsic_proto_id(const AstIntrinsicSpec& spec) const {
    auto it = intrinsic_id_by_key_.find(intrinsic_spec_key(spec, symbols_));
    return it != intrinsic_id_by_key_.end() ? std::optional<int32_t>(it->second) : std::nullopt;
}

const AstValue* AstIndex::value(int32_t vid) const noexcept {
    return (vid > 0 && static_cast<size_t>(vid) < values_.size()) ? values_[static_cast<size_t>(vid)] : nullptr;
}

int32_t AstIndex::value_shape(int32_t vid) const noexcept {
    return (vid >= 0 && static_cast<size_t>(vid) < value_shapes_.size()) ? value_shapes_[static_cast<size_t>(vid)] : 0;
}

int32_t AstIndex::shape_of_value(const AstValue& av) const {
    if (auto vid = value_id(av)) return value_shape(*vid);
    return compute_value_shape(av, 0);
}

const Expr* AstIndex::proto_root(int32_t pid) const noexcept {
    if (pid == 0) return root_.get();
    const AstValue* av = value(pid);
    if (!av) return nullptr;
    const auto* pv = std::get_if<AstProtoVal>(&av->data);
    return pv ? pv->ast.get() : nullptr;
}

} // namespace reverSilly::Lang::Ast
