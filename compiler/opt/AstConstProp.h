#pragma once

#include "../ast/Ast.h"
#include "../runtime/Runtime.h"
#include "../utility/VirtualStack.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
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

struct AbstractFrameShape {
    Runtime::DynamicFrame dyn;
    bool has_untracked_layout = false;
    bool has_untracked_binds = false;
    AbstractFrameShape() { dyn.open_shape.size = 0; dyn.open_shape.align = 1; }
    bool is_complete() const noexcept { return !has_untracked_layout && !has_untracked_binds; }
};

struct SymbolicFrame {
    uint32_t frame_id = 0;
    std::shared_ptr<const AbstractFrameShape> shape;
    const Runtime::ShapeLayout* intern_open_shape(Runtime::ShapeArena& shapes) const {
        return (shape && shape->is_complete())
            ? reinterpret_cast<const Runtime::ShapeLayout*>(shape->dyn.intern_open_shape(shapes))
            : nullptr;
    }
    bool operator==(const SymbolicFrame&) const noexcept = default;
};

struct SymbolicSlot {
    uint32_t frame_id = 0;
    uint64_t offset = 0;
    uint32_t alloc_id = 0;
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
    static AbstractValue sym_frame(uint32_t fid, std::shared_ptr<const AbstractFrameShape> sh = nullptr) noexcept {
        return {SymbolicFrame{fid, std::move(sh)}};
    }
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

struct FrameSummary {
    const Ast::Expr* block_expr = nullptr;
    uint32_t frame_id = 0;
    bool is_static_layout = false;
    uint64_t body_size = 0;
    uint64_t body_align = 1;
    const Runtime::ShapeLayout* closed_shape = nullptr;
    std::vector<uint64_t> closed_src_offsets;
    std::vector<uint64_t> seed_offsets;
    const Runtime::ShapeLayout* break_shape = nullptr;
};

struct ExprInfo {
    AbstractValue value = AbstractValue::bottom();
    bool is_pure = false;
    std::optional<FrameSummary> frame;
    const Runtime::ShapeLayout* intrinsic_frame = nullptr;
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
    std::unordered_map<const Ast::Expr*, ExprInfo> exprs;

    const ExprInfo* info(const Ast::Expr* e) const noexcept {
        if (!e) return nullptr;
        auto it = exprs.find(e);
        return it != exprs.end() ? &it->second : nullptr;
    }

    const FrameSummary* frame(const Ast::Expr* blk) const noexcept {
        const ExprInfo* ei = info(blk);
        return (ei && ei->frame) ? &*ei->frame : nullptr;
    }

    std::optional<Runtime::Value> const_value(const Ast::Expr* e) const noexcept {
        const ExprInfo* ei = info(e);
        if (!ei) return std::nullopt;
        if (const auto* cv = std::get_if<Runtime::Value>(&ei->value.data)) return *cv;
        return std::nullopt;
    }

    template <typename T>
    std::optional<T> const_as(const Ast::Expr* e, uint64_t expected_shape) const noexcept {
        auto cv = const_value(e);
        if (!cv || cv->shape_addr != expected_shape || !cv->ptr) return std::nullopt;
        T out{};
        std::memcpy(&out, cv->ptr, sizeof(T));
        return out;
    }
};

ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts = {});

} // namespace reverSilly::Lang::Opt
