#pragma once

#include "../ast/Ast.h"
#include "../runtime/Shape.h"
#include "../utility/SymbolPool.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace reverSilly::Lang::Analysis {

// 1-based dense IDs for the 13 Core built-in shapes owned by Runtime::ShapeArena.
enum BuiltinShapeId : int32_t {
    SH_UNIT        = 1,
    SH_RAW1        = 2,
    SH_RAW2        = 3,
    SH_RAW4        = 4,
    SH_RAW8        = 5,
    SH_SYMBOL      = 6,
    SH_POINTER     = 7,
    SH_PROTOTYPE   = 8,
    SH_HANDLE      = 9,
    SH_FIELD_MAP   = 10,
    SH_FIELD_ENTRY = 11,
    SH_SHAPE_META  = 12,
    SH_PROTO_DESC  = 13,
};

// Canonical DAG index for a standalone Core AST shared across StaticAnalysis,
// LlvmBackend, and lang_inspect:
//   - ExprId:   1-based by `const Expr*` pointer identity (0 = root frame).
//   - ValueId:  1-based (0 = root entry proto). Serves directly as ProtoId;
//               AstProtoVal is keyed by `ast.get()` pointer identity, pure values
//               deduplicate structurally via `Ast::ast_value_key`.
//   - ShapeId:  1-based thin bidirectional map over Runtime::ShapeArena (1..13 = BuiltinShapeId).
class AstIndex {
public:
    AstIndex();

    static std::shared_ptr<AstIndex> build(const Ast::ExprPtr& root);

    std::optional<int32_t> expr_id(const Ast::Expr* e) const noexcept;
    std::optional<int32_t> ast_proto_id(const Ast::Expr* proto_root) const noexcept;
    std::optional<int32_t> value_id(const Ast::AstValue& av) const;
    std::optional<int32_t> intrinsic_proto_id(const Ast::AstIntrinsicSpec& spec) const;

    const Ast::AstValue* value(int32_t vid) const noexcept; // vid=0 -> nullptr (root proto)
    int32_t value_shape(int32_t vid) const noexcept;
    int32_t shape_of_value(const Ast::AstValue& av) const;
    const Ast::Expr* proto_root(int32_t pid) const noexcept;

    // Thin bidirectional ShapeArena <-> dense int32_t ShapeId bridge.
    int32_t intern_shape(const Ast::AstShape& shape) const;
    const Ast::AstShape* shape_layout(int32_t id) const noexcept;
    size_t shape_count() const noexcept { return shape_addrs_.size() > 0 ? shape_addrs_.size() - 1 : 0; }

    size_t expr_count() const noexcept { return exprs_.size() > 0 ? exprs_.size() - 1 : 0; }
    size_t value_count() const noexcept { return values_.size() > 0 ? values_.size() - 1 : 0; }
    const std::vector<int32_t>& ast_proto_ids() const noexcept { return ast_proto_ids_; }

private:
    int32_t register_shape_addr(uint64_t addr) const;
    std::string value_key(const Ast::AstValue& av, bool intern_children) const;
    int32_t compute_value_shape(const Ast::AstValue& av, int32_t vid) const;
    int32_t intern_value(const Ast::AstValue& av);
    int32_t visit_expr(const Ast::ExprPtr& expr);

    Ast::ExprPtr root_;
    mutable Utility::SymbolPool sym_pool_;
    mutable Runtime::ShapeArena shape_arena_;
    mutable std::unordered_map<uint64_t, int32_t> shape_id_by_addr_;
    mutable std::vector<uint64_t> shape_addrs_;
    mutable std::vector<Ast::AstShape> shape_asts_;

    std::vector<const Ast::Expr*> exprs_;
    std::vector<const Ast::AstValue*> values_;
    std::vector<int32_t> value_shapes_;
    std::vector<int32_t> ast_proto_ids_;

    std::unordered_map<const Ast::Expr*, int32_t> expr_id_by_ptr_;
    std::unordered_map<const Ast::Expr*, int32_t> ast_proto_id_by_root_;
    std::unordered_map<const Ast::AstValue*, int32_t> value_id_by_ptr_;
    std::unordered_map<std::string, int32_t> value_id_by_key_;
    std::unordered_map<std::string, int32_t> intrinsic_id_by_key_;
};

} // namespace reverSilly::Lang::Analysis
