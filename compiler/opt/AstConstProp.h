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

struct RootSeed {
    std::string sym;
    std::optional<Ast::AstValue> value; // std::nullopt => Top (unknown value/shape)
    bool is_mut = false;
};

struct ConstPropOptions {
    bool enabled = true;
    size_t max_struct_fields = 32;
    size_t max_struct_depth = 3;
    size_t const_pool_reserve_bytes = 16ULL * 1024ULL * 1024ULL;
    TrapPolicy trap_policy = TrapPolicy::WarnOnGuaranteedTrap;
    bool open_root = false;            // External caller frame; root layout is untracked (RFC-011).
    std::vector<RootSeed> root_seeds;  // Pre-bound root frame slots (known constants or Top params).
};

namespace Detail {
struct RewritePlan;
}

struct AbstractValue;
struct ShapedField;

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
//   - shape != nullptr: canonical ShapeLayout* metadata address.
//   - has_frame:        frame base (alloc_id == 0) or direct slot address (alloc_id != 0) plus offset.
//   - otherwise:        unknown non-null address.
// Supports eq_bytes(8) and bounded wrapping add/sub without materializing process-local addresses.
struct SymbolicAddr {
    const Runtime::ShapeLayout* shape = nullptr;
    uint32_t frame_id = 0;
    uint32_t alloc_id = 0;
    uint64_t offset = 0;
    bool has_frame = false;
    bool operator==(const SymbolicAddr&) const noexcept = default;
};

// Result of `#proto(const_desc)` (RFC-007). shape_layout() is always prototype_shape,
// is_const() is always false so rewriter never folds it to ValueExpr(Prototype).
struct SymbolicProto {
    const Runtime::ProtoDescObject* desc = nullptr;
    bool operator==(const SymbolicProto&) const noexcept = default;
};

// Result of evaluating a `#proto(FfiBindPtrDesc)` binder (RFC-014 Stage 4A).
// Represents a Stage-2 bound callable (`ffi.bound_ptr`), preserving ABI and
// return shape while decoupling binder evaluation from bound invocation.
struct SymbolicBoundFfi {
    uint64_t args_shape_addr = 0;
    uint64_t ret_shape_addr = 0;
    Runtime::SymbolId cc = 0;
    bool operator==(const SymbolicBoundFfi&) const noexcept = default;
};

// Sparse field_idx-sorted known sub-fields; empty = all unknown (zero heap alloc).
// Special members are defined inline after `ShapedField` is complete so neither
// `std::vector<ShapedField>` nor `std::variant<..., ShapedValue, ...>` instantiates
// operations on an incomplete element type (required by C++23 / libstdc++ 14 + Clang).
struct ShapedValue {
    const Runtime::ShapeLayout* layout = nullptr;
    std::vector<ShapedField> known_fields;
    std::vector<uint64_t> lost_origins;

    ShapedValue() noexcept;
    ShapedValue(const Runtime::ShapeLayout* l, std::vector<ShapedField> f, std::vector<uint64_t> o = {}) noexcept;
    ShapedValue(const ShapedValue&);
    ShapedValue(ShapedValue&&) noexcept;
    ShapedValue& operator=(const ShapedValue&);
    ShapedValue& operator=(ShapedValue&&) noexcept;
    ~ShapedValue();
};

struct AbstractValue {
    struct Bottom {};
    struct Top {};

    std::variant<Bottom, Runtime::Value, SymbolicFrame, SymbolicSlot, SymbolicAddr, SymbolicProto, SymbolicBoundFfi, ShapedValue, Top> data = Bottom{};

    static AbstractValue bottom() noexcept { return {Bottom{}}; }
    static AbstractValue top() noexcept { return {Top{}}; }
    static AbstractValue constant(Runtime::Value v) noexcept { return {v}; }
    static AbstractValue sym_frame(uint32_t fid, std::shared_ptr<const AbstractFrameShape> sh = nullptr) noexcept {
        return {SymbolicFrame{fid, std::move(sh)}};
    }
    static AbstractValue sym_slot(SymbolicSlot s) { return {std::move(s)}; }
    static AbstractValue sym_addr(const Runtime::ShapeLayout* sl = nullptr) noexcept { return {SymbolicAddr{sl}}; }
    static AbstractValue sym_frame_addr(uint32_t fid, uint64_t off = 0, uint32_t aid = 0) noexcept {
        return {SymbolicAddr{nullptr, fid, aid, off, true}};
    }
    static AbstractValue sym_proto(const Runtime::ProtoDescObject* d) noexcept { return {SymbolicProto{d}}; }
    static AbstractValue sym_bound_ffi(uint64_t args_shape, uint64_t ret_shape, Runtime::SymbolId cc) noexcept {
        return {SymbolicBoundFfi{args_shape, ret_shape, cc}};
    }
    static AbstractValue shaped(const Runtime::ShapeLayout* sl);
    static AbstractValue shaped(const Runtime::ShapeLayout* sl, std::vector<ShapedField> f, std::vector<uint64_t> o = {});

    bool is_bottom() const noexcept { return std::holds_alternative<Bottom>(data); }
    bool is_top() const noexcept { return std::holds_alternative<Top>(data); }
    bool is_const() const noexcept { return std::holds_alternative<Runtime::Value>(data); }

    const Runtime::ShapeLayout* shape_layout(const Runtime::ShapeArena& shapes) const noexcept;
};

struct ShapedField {
    uint32_t first;
    AbstractValue second;
};

inline ShapedValue::ShapedValue() noexcept = default;
inline ShapedValue::ShapedValue(const Runtime::ShapeLayout* l, std::vector<ShapedField> f, std::vector<uint64_t> o) noexcept
    : layout(l), known_fields(std::move(f)), lost_origins(std::move(o)) {}
inline ShapedValue::ShapedValue(const ShapedValue&) = default;
inline ShapedValue::ShapedValue(ShapedValue&&) noexcept = default;
inline ShapedValue& ShapedValue::operator=(const ShapedValue&) = default;
inline ShapedValue& ShapedValue::operator=(ShapedValue&&) noexcept = default;
inline ShapedValue::~ShapedValue() = default;

inline AbstractValue AbstractValue::shaped(const Runtime::ShapeLayout* sl) {
    return {ShapedValue{sl, {}}};
}
inline AbstractValue AbstractValue::shaped(const Runtime::ShapeLayout* sl, std::vector<ShapedField> f, std::vector<uint64_t> o) {
    return {ShapedValue{sl, std::move(f), std::move(o)}};
}

struct FrameSummary {
    const Ast::Expr* block_expr = nullptr;
    uint32_t frame_id = 0;
    bool is_static_layout = false;
    uint64_t body_size = 0;
    uint64_t body_align = 1;
    const Runtime::ShapeLayout* closed_shape = nullptr;
    std::vector<uint64_t> closed_src_offsets;
    std::vector<uint64_t> seed_offsets;
    std::vector<const Runtime::ShapeLayout*> seed_shapes;
    const Runtime::ShapeLayout* break_shape = nullptr;
    bool frame_escaped = true;
    bool has_break = true;
};

struct ExprInfo {
    AbstractValue value = AbstractValue::bottom();
    bool is_pure = false;
    std::optional<FrameSummary> frame;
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

struct PeOptions {
    size_t max_eval_steps = 10000000;
    size_t max_residual_nodes = 262144;
    size_t max_specializations_per_proto = 256;
    size_t max_const_eval_steps = 1000000;
    size_t max_recursive_unroll = 32;
};

struct ConstPropStats {
    size_t recursive_versions = 0;
    size_t specialized_blocks = 0;
    size_t inlined_calls = 0;
    size_t cloned_nodes = 0;
    size_t budget_rejections = 0;
    bool eval_budget_exhausted = false;
    size_t visited_exprs = 0;
    size_t fixpoint_iterations = 0;
    size_t recursive_unrolls = 0;
    size_t folded_constants = 0;
    size_t folded_branches = 0;
    size_t folded_proto_targets = 0;
    size_t intrinsic_evals = 0;
    size_t diagnostics_emitted = 0;
    size_t eliminated_dead_slots = 0;
    size_t eliminated_dead_binds = 0;
    size_t eliminated_dead_writes = 0;
};

struct FrameExprKey {
    uint32_t frame_id = 0;
    const Ast::Expr* expr = nullptr;
    bool operator==(const FrameExprKey&) const noexcept = default;
};

struct FrameExprKeyHash {
    size_t operator()(const FrameExprKey& k) const noexcept {
        const size_t h1 = std::hash<uint32_t>{}(k.frame_id);
        const size_t h2 = std::hash<const Ast::Expr*>{}(k.expr);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

enum class MemSafetyKind : uint8_t {
    Unsafe = 0,
    DerefDirect,       // non-null, non-frame fixed target_shape, slot_deref_allowed
    WriteDirectLive,   // non-null, non-frame fixed target_shape, RHS shape matches, mut==1, already Live
    WriteDirectAlloca, // same as WriteDirectLive, except slot may be Uninit (safe iff target_frame_id is alloca)
};

struct MemAccessProof {
    MemSafetyKind kind = MemSafetyKind::Unsafe;
    uint32_t target_frame_id = 0;
    const Runtime::ShapeLayout* target_shape = nullptr;
};

// Immutable analysis product keyed strictly by pointers within `analyzed_root` (RFC-010 §5.1).
// Consumed directly by `rewrite_ast`, `Analysis::analyze_ast`, and `Backend::emit_llvm`.
struct ConstPropAnalysis {
    const Ast::Expr* analyzed_root = nullptr;
    ConstPropStats stats;
    std::vector<Diagnostic> diagnostics;
    std::shared_ptr<Runtime::RuntimeContext> rt;
    std::shared_ptr<Utility::VirtualStack> const_pool;
    std::unordered_map<const Ast::Expr*, ExprInfo> exprs;
    std::unordered_map<FrameExprKey, AbstractValue, FrameExprKeyHash> frame_exprs;
    std::unordered_map<FrameExprKey, const Runtime::ShapeLayout*, FrameExprKeyHash> intrinsic_frames;
    std::unordered_map<FrameExprKey, MemAccessProof, FrameExprKeyHash> mem_proofs;
    std::shared_ptr<const Detail::RewritePlan> rewrite_plan;

    const ExprInfo* info(const Ast::Expr* e) const noexcept {
        if (!e) return nullptr;
        auto it = exprs.find(e);
        return it != exprs.end() ? &it->second : nullptr;
    }

    const AbstractValue* frame_expr(uint32_t frame_id, const Ast::Expr* e) const noexcept {
        if (!e) return nullptr;
        auto it = frame_exprs.find(FrameExprKey{frame_id, e});
        return it != frame_exprs.end() ? &it->second : nullptr;
    }

    const FrameSummary* frame(const Ast::Expr* blk) const noexcept {
        const ExprInfo* ei = info(blk);
        return (ei && ei->frame) ? &*ei->frame : nullptr;
    }

    const Runtime::ShapeLayout* intrinsic_frame(uint32_t frame_id, const Ast::Expr* site) const noexcept {
        if (!site || frame_id == 0) return nullptr;
        auto it = intrinsic_frames.find(FrameExprKey{frame_id, site});
        return it != intrinsic_frames.end() ? it->second : nullptr;
    }

    const MemAccessProof* mem_proof(uint32_t frame_id, const Ast::Expr* e) const noexcept {
        if (!e) return nullptr;
        auto it = mem_proofs.find(FrameExprKey{frame_id, e});
        return it != mem_proofs.end() ? &it->second : nullptr;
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

struct RewriteResult {
    Ast::ExprPtr root;
    bool changed = false;
    ConstPropStats stats;
};

struct ConstPropResult {
    Ast::ExprPtr root;
    bool changed = false;
    ConstPropStats stats;
    std::vector<Diagnostic> diagnostics;
    Ast::ExprPtr diagnostic_root;
};

ConstPropAnalysis analyze_ast(const Ast::ExprPtr& root, const ConstPropOptions& opts = {});
RewriteResult partial_eval(const Ast::ExprPtr& root, const ConstPropOptions& opts = {}, const PeOptions& pe = {});
RewriteResult rewrite_ast(const Ast::ExprPtr& root, const ConstPropAnalysis& analysis);
ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts = {});

} // namespace reverSilly::Lang::Opt
