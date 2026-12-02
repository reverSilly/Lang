#include "AstIndex.h"

#include "../utility/Overloaded.h"

#include <unordered_set>

namespace reverSilly::Lang::Ast {

class AstIndexBuilder {
public:
    explicit AstIndexBuilder(AstIndex& idx) : idx_(idx) {}

    void run(const ExprPtr& root) {
        idx_.root_ = root;
        idx_.exprs_.push_back(nullptr);       // ExprId 0 reserved for root frame
        idx_.values_.push_back(nullptr);      // ValueId 0 reserved for root proto
        idx_.value_shapes_.push_back(SH_PROTOTYPE);
        idx_.value_is_proto_.push_back(1);
        idx_.value_is_ast_proto_.push_back(1);
        idx_.proto_roots_.push_back(root.get());

        if (!root) return;

        idx_.ast_proto_ids_.push_back(0);
        idx_.ast_proto_id_by_root_.emplace(root.get(), 0);
        visit_expr(root);
    }

private:
    int32_t intern_struct_shape(const StructVal& st, const std::vector<int32_t>& child_vids) {
        AstShape shape;
        shape.size = st.size;
        shape.align = st.align;
        shape.fields.reserve(st.fields.size());
        for (size_t i = 0; i < st.fields.size(); ++i) {
            const auto& f = st.fields[i];
            const AstShape* child_layout = idx_.shapes_.layout(idx_.value_shapes_[static_cast<size_t>(child_vids[i])]);
            shape.fields.push_back(AstField{
                f.name,
                f.offset,
                child_layout ? *child_layout : AstShape{},
                f.mutability,
            });
        }
        return idx_.shapes_.intern(shape);
    }

    std::string build_value_key(const AstValue& av) {
        return ast_value_key(
            av,
            idx_.symbols_,
            idx_.shapes_,
            [](const ExprPtr& ast) -> uint64_t {
                return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ast.get()));
            },
            [this](const AstValue& child) -> uint64_t {
                return static_cast<uint64_t>(intern_value(child));
            });
    }

    int32_t intern_value(const AstValue& av) {
        std::string key = build_value_key(av);
        if (auto it = idx_.value_id_by_key_.find(key); it != idx_.value_id_by_key_.end()) {
            idx_.value_id_by_ptr_.emplace(&av, it->second);
            return it->second;
        }
        const int32_t vid = static_cast<int32_t>(idx_.values_.size());
        idx_.value_id_by_key_.emplace(std::move(key), vid);
        idx_.value_id_by_ptr_.emplace(&av, vid);
        idx_.values_.push_back(&av);
        idx_.value_shapes_.push_back(0);
        idx_.value_is_proto_.push_back(0);
        idx_.value_is_ast_proto_.push_back(0);
        idx_.proto_roots_.push_back(nullptr);

        int32_t tshape = std::visit(
            Utility::Overloaded{
                [&](const RawBytes& rb) -> int32_t {
                    return idx_.shapes_.intern(AstShape{rb.bytes.size(), rb.align, {}});
                },
                [&](const SymbolVal& sv) -> int32_t {
                    (void)idx_.symbols_.intern(sv.name);
                    return SH_SYMBOL;
                },
                [&](const ShapeVal& sv) -> int32_t {
                    (void)idx_.shapes_.intern(sv.shape);
                    return SH_POINTER;
                },
                [&](const AstProtoVal& pv) -> int32_t {
                    idx_.value_is_proto_[static_cast<size_t>(vid)] = 1;
                    idx_.value_is_ast_proto_[static_cast<size_t>(vid)] = 1;
                    idx_.proto_roots_[static_cast<size_t>(vid)] = pv.ast.get();
                    idx_.ast_proto_ids_.push_back(vid);
                    if (pv.ast) {
                        idx_.ast_proto_id_by_root_.emplace(pv.ast.get(), vid);
                        visit_expr(pv.ast);
                    }
                    return SH_PROTOTYPE;
                },
                [&](const IntrinsicVal& iv) -> int32_t {
                    idx_.value_is_proto_[static_cast<size_t>(vid)] = 1;
                    idx_.intrinsic_id_by_key_.emplace(intrinsic_spec_key(iv.spec, idx_.symbols_), vid);
                    return SH_PROTOTYPE;
                },
                [&](const FfiExternVal& fv) -> int32_t {
                    idx_.value_is_proto_[static_cast<size_t>(vid)] = 1;
                    (void)idx_.shapes_.intern(fv.ret);
                    return SH_PROTOTYPE;
                },
                [&](const FfiBindPtrVal&) -> int32_t {
                    idx_.value_is_proto_[static_cast<size_t>(vid)] = 1;
                    return SH_PROTOTYPE;
                },
                [&](const StructVal& st) -> int32_t {
                    std::vector<int32_t> child_vids;
                    child_vids.reserve(st.fields.size());
                    for (const auto& f : st.fields) {
                        (void)idx_.symbols_.intern(f.name);
                        child_vids.push_back(intern_value(f.value));
                    }
                    return intern_struct_shape(st, child_vids);
                },
            },
            av.data);

        idx_.value_shapes_[static_cast<size_t>(vid)] = tshape;
        return vid;
    }

    int32_t visit_expr(const ExprPtr& expr) {
        if (!expr) return -1;
        auto [it, is_new] = idx_.expr_id_by_ptr_.emplace(expr.get(), static_cast<int32_t>(idx_.exprs_.size()));
        const int32_t eid = it->second;
        if (!is_new) return eid;
        idx_.exprs_.push_back(expr.get());

        std::visit(
            Utility::Overloaded{
                [&](const ValueExpr& v) {
                    (void)intern_value(v.value);
                },
                [&](const BuiltinExpr& b) {
                    for (const auto& a : b.args) visit_expr(a);
                },
                [&](const SequenceExpr& s) {
                    for (const auto& x : s.items) visit_expr(x);
                },
            },
            expr->node);
        return eid;
    }

    AstIndex& idx_;
};

std::shared_ptr<AstIndex> AstIndex::build(const ExprPtr& root) {
    auto idx = std::make_shared<AstIndex>();
    AstIndexBuilder builder(*idx);
    builder.run(root);
    return idx;
}

std::optional<int32_t> AstIndex::expr_id(const Expr* e) const noexcept {
    if (!e) return std::nullopt;
    auto it = expr_id_by_ptr_.find(e);
    if (it == expr_id_by_ptr_.end()) return std::nullopt;
    return it->second;
}

std::optional<int32_t> AstIndex::ast_proto_id(const Expr* proto_root) const noexcept {
    if (!proto_root) return std::nullopt;
    auto it = ast_proto_id_by_root_.find(proto_root);
    if (it == ast_proto_id_by_root_.end()) return std::nullopt;
    return it->second;
}

std::string AstIndex::lookup_value_key(const AstValue& av) const {
    return ast_value_key(
        av,
        symbols_,
        shapes_,
        [](const ExprPtr& ast) -> uint64_t {
            return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ast.get()));
        },
        [this](const AstValue& child) -> uint64_t {
            auto cid = value_id(child);
            return cid ? static_cast<uint64_t>(*cid) : 0;
        });
}

std::optional<int32_t> AstIndex::value_id(const AstValue& av) const {
    if (auto it = value_id_by_ptr_.find(&av); it != value_id_by_ptr_.end()) {
        return it->second;
    }
    // Fast path for AstProtoVal: O(1) pointer lookup without copying pools.
    if (const auto* pv = std::get_if<AstProtoVal>(&av.data)) {
        if (pv->ast) {
            if (auto it = ast_proto_id_by_root_.find(pv->ast.get()); it != ast_proto_id_by_root_.end()) {
                return it->second;
            }
        }
    }
    // Fast path for exact AstValue* address match? Not always valid, fall back to key.
    std::string key = lookup_value_key(av);
    auto it = value_id_by_key_.find(key);
    if (it == value_id_by_key_.end()) return std::nullopt;
    return it->second;
}

std::optional<int32_t> AstIndex::intrinsic_proto_id(const AstIntrinsicSpec& spec) const {
    std::string key = intrinsic_spec_key(spec, symbols_);
    auto it = intrinsic_id_by_key_.find(key);
    if (it == intrinsic_id_by_key_.end()) return std::nullopt;
    return it->second;
}

const Expr* AstIndex::expr(int32_t eid) const noexcept {
    if (eid <= 0 || static_cast<size_t>(eid) >= exprs_.size()) return nullptr;
    return exprs_[static_cast<size_t>(eid)];
}

const AstValue* AstIndex::value(int32_t vid) const noexcept {
    if (vid <= 0 || static_cast<size_t>(vid) >= values_.size()) return nullptr;
    return values_[static_cast<size_t>(vid)];
}

int32_t AstIndex::value_shape(int32_t vid) const noexcept {
    if (vid < 0 || static_cast<size_t>(vid) >= value_shapes_.size()) return 0;
    return value_shapes_[static_cast<size_t>(vid)];
}

const Expr* AstIndex::proto_root(int32_t pid) const noexcept {
    if (pid < 0 || static_cast<size_t>(pid) >= proto_roots_.size()) return nullptr;
    return proto_roots_[static_cast<size_t>(pid)];
}

bool AstIndex::is_proto(int32_t vid) const noexcept {
    if (vid < 0 || static_cast<size_t>(vid) >= value_is_proto_.size()) return false;
    return value_is_proto_[static_cast<size_t>(vid)] != 0;
}

bool AstIndex::is_ast_proto(int32_t vid) const noexcept {
    if (vid < 0 || static_cast<size_t>(vid) >= value_is_ast_proto_.size()) return false;
    return value_is_ast_proto_[static_cast<size_t>(vid)] != 0;
}

} // namespace reverSilly::Lang::Ast
