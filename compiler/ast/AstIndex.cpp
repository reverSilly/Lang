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

    int32_t tshape = std::visit(
        Utility::Overloaded{
            [&](const RawBytes& rb) -> int32_t {
                return shapes_.intern(AstShape{rb.bytes.size(), rb.align ? rb.align : 1, {}});
            },
            [&](const SymbolVal& sv) -> int32_t {
                (void)symbols_.intern(sv.name);
                return SH_SYMBOL;
            },
            [&](const ShapeVal& sv) -> int32_t {
                (void)shapes_.intern(sv.shape);
                return SH_POINTER;
            },
            [&](const AstProtoVal& pv) -> int32_t {
                ast_proto_ids_.push_back(vid);
                if (pv.ast) {
                    ast_proto_id_by_root_.emplace(pv.ast.get(), vid);
                    visit_expr(pv.ast);
                }
                return SH_PROTOTYPE;
            },
            [&](const IntrinsicVal& iv) -> int32_t {
                intrinsic_id_by_key_.emplace(intrinsic_spec_key(iv.spec, symbols_), vid);
                return SH_PROTOTYPE;
            },
            [&](const FfiExternVal& fv) -> int32_t {
                (void)shapes_.intern(fv.ret);
                return SH_PROTOTYPE;
            },
            [&](const FfiBindPtrVal&) -> int32_t {
                return SH_PROTOTYPE;
            },
            [&](const StructVal& st) -> int32_t {
                AstShape shape{st.size, st.align ? st.align : 1, {}};
                shape.fields.reserve(st.fields.size());
                for (const auto& f : st.fields) {
                    (void)symbols_.intern(f.name);
                    int32_t cid = intern_value(f.value);
                    const AstShape* csh = shapes_.layout(value_shapes_[static_cast<size_t>(cid)]);
                    shape.fields.push_back(AstField{f.name, f.offset, csh ? *csh : AstShape{}, f.mutability});
                }
                return shapes_.intern(shape);
            },
        },
        av.data);

    value_shapes_[static_cast<size_t>(vid)] = tshape;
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

const Expr* AstIndex::expr(int32_t eid) const noexcept {
    return (eid > 0 && static_cast<size_t>(eid) < exprs_.size()) ? exprs_[static_cast<size_t>(eid)] : nullptr;
}

const AstValue* AstIndex::value(int32_t vid) const noexcept {
    return (vid > 0 && static_cast<size_t>(vid) < values_.size()) ? values_[static_cast<size_t>(vid)] : nullptr;
}

int32_t AstIndex::value_shape(int32_t vid) const noexcept {
    return (vid >= 0 && static_cast<size_t>(vid) < value_shapes_.size()) ? value_shapes_[static_cast<size_t>(vid)] : 0;
}

int32_t AstIndex::shape_of_value(const AstValue& av) const {
    if (auto vid = value_id(av)) {
        return value_shape(*vid);
    }
    return std::visit(
        Utility::Overloaded{
            [&](const RawBytes& v) -> int32_t {
                return shapes_.intern(AstShape{v.bytes.size(), v.align ? v.align : 1, {}});
            },
            [&](const SymbolVal&) -> int32_t { return SH_SYMBOL; },
            [&](const ShapeVal&) -> int32_t { return SH_POINTER; },
            [&](const AstProtoVal&) -> int32_t { return SH_PROTOTYPE; },
            [&](const IntrinsicVal&) -> int32_t { return SH_PROTOTYPE; },
            [&](const FfiExternVal&) -> int32_t { return SH_PROTOTYPE; },
            [&](const FfiBindPtrVal&) -> int32_t { return SH_PROTOTYPE; },
            [&](const StructVal& v) -> int32_t {
                AstShape sh{v.size, v.align ? v.align : 1, {}};
                sh.fields.reserve(v.fields.size());
                for (const auto& f : v.fields) {
                    const AstShape* csh = shapes_.layout(shape_of_value(f.value));
                    sh.fields.push_back(AstField{f.name, f.offset, csh ? *csh : AstShape{}, f.mutability});
                }
                return shapes_.intern(sh);
            },
        },
        av.data);
}

const Expr* AstIndex::proto_root(int32_t pid) const noexcept {
    if (pid == 0) return root_.get();
    const AstValue* av = value(pid);
    if (!av) return nullptr;
    const auto* pv = std::get_if<AstProtoVal>(&av->data);
    return pv ? pv->ast.get() : nullptr;
}

bool AstIndex::is_proto(int32_t vid) const noexcept {
    if (vid == 0) return true;
    const AstValue* av = value(vid);
    return av && (std::holds_alternative<AstProtoVal>(av->data) ||
                  std::holds_alternative<IntrinsicVal>(av->data) ||
                  std::holds_alternative<FfiExternVal>(av->data) ||
                  std::holds_alternative<FfiBindPtrVal>(av->data));
}

bool AstIndex::is_ast_proto(int32_t vid) const noexcept {
    if (vid == 0) return true;
    const AstValue* av = value(vid);
    return av && std::holds_alternative<AstProtoVal>(av->data);
}

} // namespace reverSilly::Lang::Ast
