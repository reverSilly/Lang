#pragma once

#include "../ast/Ast.h"
#include "../runtime/Runtime.h"
#include "../utility/VirtualStack.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Opt {

enum class TrapPolicy : uint8_t {
    PreserveRuntimeTrap,
    WarnOnGuaranteedTrap,
    RejectUnconditional,
};

struct ConstPropOptions {
    bool enabled = true;
    bool analyze_only = false;
    size_t max_struct_fields = 32;
    size_t max_struct_depth = 3;
    size_t const_pool_reserve_bytes = 16ULL * 1024ULL * 1024ULL;
    TrapPolicy trap_policy = TrapPolicy::WarnOnGuaranteedTrap;
};

struct AbstractValue;

struct SymbolicFrame {
    uint32_t frame_id = 0;
    bool operator==(const SymbolicFrame&) const noexcept = default;
};

struct SymbolicSlot {
    uint32_t frame_id = 0;
    uint32_t slot_id = 0;
    std::vector<uint32_t> field_path;
    const Runtime::ShapeLayout* target_shape = nullptr;
    uint8_t mutability = 0;
    bool operator==(const SymbolicSlot&) const noexcept = default;
};

// Non-null compile-time address identity (shape = raw8_shape).
// shape != nullptr: canonical ShapeLayout* identity; shape == nullptr: known non-null address.
// Supports eq_bytes(8) folding without ever materializing process-local raw8 literals in AST.
struct SymbolicAddr {
    const Runtime::ShapeLayout* shape = nullptr;
    bool operator==(const SymbolicAddr&) const noexcept = default;
};

// Sparse field_idx-sorted known sub-fields; empty = all unknown (zero heap alloc).
struct ShapedValue {
    const Runtime::ShapeLayout* layout = nullptr;
    std::vector<std::pair<uint32_t, AbstractValue>> known_fields;
};

struct AbstractValue {
    struct Bottom {};
    struct Top {};

    std::variant<Bottom, Runtime::Value, SymbolicFrame, SymbolicSlot, SymbolicAddr, ShapedValue, Top> data = Bottom{};

    static AbstractValue bottom() noexcept { return {Bottom{}}; }
    static AbstractValue top() noexcept { return {Top{}}; }
    static AbstractValue constant(Runtime::Value v) noexcept { return {v}; }
    static AbstractValue sym_frame(uint32_t fid) noexcept { return {SymbolicFrame{fid}}; }
    static AbstractValue sym_slot(SymbolicSlot s) { return {std::move(s)}; }
    static AbstractValue sym_addr(const Runtime::ShapeLayout* sl = nullptr) noexcept { return {SymbolicAddr{sl}}; }
    static AbstractValue shaped(const Runtime::ShapeLayout* sl,
                                std::vector<std::pair<uint32_t, AbstractValue>> f = {}) {
        return {ShapedValue{sl, std::move(f)}};
    }

    bool is_bottom() const noexcept { return std::holds_alternative<Bottom>(data); }
    bool is_top() const noexcept { return std::holds_alternative<Top>(data); }
    bool is_const() const noexcept { return std::holds_alternative<Runtime::Value>(data); }

    const Runtime::ShapeLayout* shape_layout(const Runtime::ShapeArena& shapes) const noexcept;
};

struct Diagnostic {
    enum class Severity : uint8_t { Warning, Error };
    enum class Kind : uint8_t {
        DivByZero,
        ShiftOutOfRange,
        IndexOutOfBounds,
        WriteToImmutable,
        WriteShapeMismatch,
        DerefNullPtr,
        DerefUninitOrDropped,
        InvalidBuiltinArgShape,
    };

    Severity severity = Severity::Warning;
    Kind kind = Kind::DivByZero;
    const Ast::Expr* expr = nullptr;
    std::string message;
};

struct ConstPropStats {
    size_t folded_constants = 0;
    size_t folded_branches = 0;
    size_t folded_proto_targets = 0;
    size_t intrinsic_evals = 0;
    size_t diagnostics_emitted = 0;
};

struct ConstPropResult {
    Ast::ExprPtr root;
    bool changed = false;
    ConstPropStats stats;
    std::vector<Diagnostic> diagnostics;
    std::shared_ptr<Runtime::RuntimeContext> rt;
    std::shared_ptr<Utility::VirtualStack> const_pool;
    std::unordered_map<const Ast::Expr*, AbstractValue> expr_summaries;
};

ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts = {});

} // namespace reverSilly::Lang::Opt
