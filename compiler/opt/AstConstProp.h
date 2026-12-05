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
    PreserveRuntimeTrap,   // Silently preserve runtime traps (strict equivalence testing)
    WarnOnGuaranteedTrap,  // Default: warn on guaranteed traps & high-confidence bugs, keep trap
    RejectUnconditional,   // Strict: emit Error on unconditional paths (branch_depth == 0)
};

struct ConstPropOptions {
    bool enabled = true;
    bool analyze_only = false;       // Run Phase 1 only to produce expr_summaries; skip Phase 2 rewrite
    size_t max_struct_fields = 32;   // Max fields for field-level ShapedValue tracking
    size_t max_struct_depth = 3;     // Max nesting depth for ShapedValue tracking
    size_t max_eval_nodes = 64;      // Node budget for #evaluate / #block abstract execution
    size_t max_opt_rounds = 4;       // Inner-loop cap when paired with inline_small_protos
    size_t const_pool_reserve_bytes = 16ULL * 1024ULL * 1024ULL; // 16 MiB virtual reserve
    TrapPolicy trap_policy = TrapPolicy::WarnOnGuaranteedTrap;
};

struct AbstractValue;

// Open frame pointer (#this): relative frame_id stays valid across FrameStack clones.
struct SymbolicFrame {
    uint32_t frame_id = 0;

    bool operator==(const SymbolicFrame&) const noexcept = default;
};

// Open frame slot or nested sub-field pointer: #deref reads live slot value on demand.
struct SymbolicSlot {
    uint32_t frame_id = 0;
    uint32_t slot_id = 0;
    std::vector<uint32_t> field_path;
    const Runtime::ShapeLayout* target_shape = nullptr;
    uint8_t mutability = 0; // 0 = immutable, 1 = mutable

    bool operator==(const SymbolicSlot&) const noexcept = default;
};

// Known ShapeLayout* with sparse field_idx-sorted known sub-fields.
// Empty `known_fields` means "layout known, all contents unknown" (zero heap allocation).
struct ShapedValue {
    const Runtime::ShapeLayout* layout = nullptr;
    std::vector<std::pair<uint32_t, AbstractValue>> known_fields;
};

struct AbstractValue {
    struct Bottom {};
    struct Top {};

    std::variant<
        Bottom,
        Runtime::Value,  // Compile-time constant: RawBytes / Symbol / Prototype / Pointer(Shape) / FieldMap / closed Struct
        SymbolicFrame,   // Open frame Pointer(#this)
        SymbolicSlot,    // Open frame slot / sub-field Pointer
        ShapedValue,     // Known ShapeLayout* (all unknown or partial known_fields)
        Top
    > data = Bottom{};

    static AbstractValue bottom() noexcept { return AbstractValue{Bottom{}}; }
    static AbstractValue top() noexcept { return AbstractValue{Top{}}; }
    static AbstractValue constant(Runtime::Value v) noexcept { return AbstractValue{v}; }
    static AbstractValue sym_frame(uint32_t fid) noexcept { return AbstractValue{SymbolicFrame{fid}}; }
    static AbstractValue sym_slot(SymbolicSlot s) { return AbstractValue{std::move(s)}; }
    static AbstractValue shaped(const Runtime::ShapeLayout* sl,
                                std::vector<std::pair<uint32_t, AbstractValue>> fields = {}) {
        return AbstractValue{ShapedValue{sl, std::move(fields)}};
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
    // Keys strictly point to nodes in `root` (remapped during CoW rewrite;
    // when analyze_only == true, keys point directly into the input `ast`).
    std::unordered_map<const Ast::Expr*, AbstractValue> expr_summaries;
};

// Pure Core AST -> Core AST local partial evaluator & simplifier (RFC-004).
ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts = {});

} // namespace reverSilly::Lang::Opt
