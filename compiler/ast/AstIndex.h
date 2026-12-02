#pragma once

#include "Ast.h"
#include "AstInterner.h"
#include "../utility/SymbolPool.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace reverSilly::Lang::Ast {

// Canonical, deterministic DAG index for a standalone Core AST.
// Shared across StaticAnalysis (Souffle), AstPrinter, LlvmBackend, and lang_inspect
// so ExprId, ValueId (which also serves as ProtoId), ShapeId, and SymbolId match 1:1.
//
// ID conventions:
//   - ExprId:   1-based by `const Expr*` pointer identity (0 reserved for root frame).
//   - ValueId:  1-based (0 reserved for root entry prototype).
//               Serves as ProtoId directly for prototype values (AstProtoVal, IntrinsicVal,
//               FfiExternVal, FfiBindPtrVal); AstProtoVal is keyed by `ast.get()` pointer
//               identity so explicit AST clones obtain distinct IDs, while pure value
//               constants deduplicate structurally via `ast_value_key`.
//   - ShapeId:  1-based via ShapeInterner (1..9 = BuiltinShapeId).
//   - SymbolId: 1-based via SymbolPool (0 invalid).
class AstIndex {
public:
    static std::shared_ptr<AstIndex> build(const ExprPtr& root);

    const ExprPtr& root() const noexcept { return root_; }

    // --- Reverse lookups (entity -> canonical ID) ---
    std::optional<int32_t> expr_id(const Expr* e) const noexcept;
    std::optional<int32_t> ast_proto_id(const Expr* proto_root) const noexcept;
    std::optional<int32_t> value_id(const AstValue& av) const;
    std::optional<int32_t> intrinsic_proto_id(const AstIntrinsicSpec& spec) const;

    // --- Forward lookups (canonical ID -> entity / metadata) ---
    const Expr* expr(int32_t eid) const noexcept;
    const AstValue* value(int32_t vid) const noexcept; // vid=0 returns nullptr (root proto)
    int32_t value_shape(int32_t vid) const noexcept;
    const Expr* proto_root(int32_t pid) const noexcept;
    bool is_proto(int32_t vid) const noexcept;
    bool is_ast_proto(int32_t vid) const noexcept;

    // --- Pools & counts ---
    Utility::SymbolPool& symbols_mut() noexcept { return symbols_; }
    const Utility::SymbolPool& symbols() const noexcept { return symbols_; }
    ShapeInterner& shapes_mut() noexcept { return shapes_; }
    const ShapeInterner& shapes() const noexcept { return shapes_; }

    size_t expr_count() const noexcept { return exprs_.size() > 0 ? exprs_.size() - 1 : 0; }
    size_t value_count() const noexcept { return values_.size() > 0 ? values_.size() - 1 : 0; }
    const std::vector<const Expr*>& all_exprs() const noexcept { return exprs_; }
    const std::vector<const AstValue*>& all_values() const noexcept { return values_; }
    const std::vector<int32_t>& ast_proto_ids() const noexcept { return ast_proto_ids_; }

private:
    friend class AstIndexBuilder;

    ExprPtr root_;
    mutable Utility::SymbolPool symbols_;
    mutable ShapeInterner shapes_;

    // 1-based dense tables (index 0 = root sentinel).
    std::vector<const Expr*> exprs_;
    std::vector<const AstValue*> values_;
    std::vector<int32_t> value_shapes_;
    std::vector<uint8_t> value_is_proto_;
    std::vector<uint8_t> value_is_ast_proto_;
    std::vector<const Expr*> proto_roots_; // indexed by ValueId (0 = root)
    std::vector<int32_t> ast_proto_ids_;   // includes 0 (root) + all AstProtoVal ValueIds

    // Reverse lookup maps.
    std::unordered_map<const Expr*, int32_t> expr_id_by_ptr_;
    std::unordered_map<const Expr*, int32_t> ast_proto_id_by_root_;
    std::unordered_map<const AstValue*, int32_t> value_id_by_ptr_;
    std::unordered_map<std::string, int32_t> value_id_by_key_;
    std::unordered_map<std::string, int32_t> intrinsic_id_by_key_;

    std::string lookup_value_key(const AstValue& av) const;
};

} // namespace reverSilly::Lang::Ast
