#pragma once

#include "Ast.h"
#include "AstInterner.h"
#include "../utility/SymbolPool.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace reverSilly::Lang::Ast {

// Canonical DAG index for a standalone Core AST shared across StaticAnalysis,
// AstPrinter, LlvmBackend, and lang_inspect:
//   - ExprId:   1-based by `const Expr*` pointer identity (0 = root frame).
//   - ValueId:  1-based (0 = root entry proto). Serves directly as ProtoId;
//               AstProtoVal is keyed by `ast.get()` pointer identity, pure values
//               deduplicate structurally via `ast_value_key`.
//   - ShapeId:  1-based via ShapeInterner (1..9 = BuiltinShapeId).
//   - SymIdx:   1-based dense int32_t for Souffle EDB/IDB (0 = invalid).
class AstIndex {
public:
    static std::shared_ptr<AstIndex> build(const ExprPtr& root);

    std::optional<int32_t> expr_id(const Expr* e) const noexcept;
    std::optional<int32_t> ast_proto_id(const Expr* proto_root) const noexcept;
    std::optional<int32_t> value_id(const AstValue& av) const;
    std::optional<int32_t> intrinsic_proto_id(const AstIntrinsicSpec& spec) const;

    const AstValue* value(int32_t vid) const noexcept; // vid=0 -> nullptr (root proto)
    int32_t value_shape(int32_t vid) const noexcept;
    int32_t shape_of_value(const AstValue& av) const;
    const Expr* proto_root(int32_t pid) const noexcept;

    Utility::SymbolPool& symbols_mut() noexcept { return symbols_; }
    const Utility::SymbolPool& symbols() const noexcept { return symbols_; }
    int32_t intern_sym_index(std::string_view name) {
        std::string key(name);
        if (auto it = sym_idx_by_name_.find(key); it != sym_idx_by_name_.end()) {
            return it->second;
        }
        const int32_t id = static_cast<int32_t>(sym_names_.size()) + 1;
        sym_names_.push_back(std::move(key));
        sym_idx_by_name_.emplace(sym_names_.back(), id);
        return id;
    }
    std::string_view sym_name(int32_t sym_idx) const {
        if (sym_idx <= 0 || static_cast<size_t>(sym_idx) > sym_names_.size()) {
            throw std::out_of_range("AstIndex::sym_name: invalid dense sym index");
        }
        return sym_names_[static_cast<size_t>(sym_idx - 1)];
    }
    size_t sym_count() const noexcept { return sym_names_.size(); }
    ShapeInterner& shapes_mut() noexcept { return shapes_; }
    const ShapeInterner& shapes() const noexcept { return shapes_; }

    size_t expr_count() const noexcept { return exprs_.size() > 0 ? exprs_.size() - 1 : 0; }
    size_t value_count() const noexcept { return values_.size() > 0 ? values_.size() - 1 : 0; }
    const std::vector<int32_t>& ast_proto_ids() const noexcept { return ast_proto_ids_; }

private:
    std::string value_key(const AstValue& av, bool intern_children) const;
    int32_t compute_value_shape(const AstValue& av, int32_t vid) const;
    int32_t intern_value(const AstValue& av);
    int32_t visit_expr(const ExprPtr& expr);

    ExprPtr root_;
    mutable Utility::SymbolPool symbols_;
    mutable ShapeInterner shapes_;

    std::vector<const Expr*> exprs_;
    std::vector<const AstValue*> values_;
    std::vector<int32_t> value_shapes_;
    std::vector<int32_t> ast_proto_ids_;

    std::unordered_map<const Expr*, int32_t> expr_id_by_ptr_;
    std::unordered_map<const Expr*, int32_t> ast_proto_id_by_root_;
    std::unordered_map<const AstValue*, int32_t> value_id_by_ptr_;
    std::unordered_map<std::string, int32_t> value_id_by_key_;
    std::unordered_map<std::string, int32_t> intrinsic_id_by_key_;
    std::vector<std::string> sym_names_;
    std::unordered_map<std::string, int32_t> sym_idx_by_name_;
};

} // namespace reverSilly::Lang::Ast
