#pragma once

#include "../ast/Ast.h"
#include "Shape.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Runtime {

class RuntimeContext;

struct EvalOutcome {
    Value value{};
    bool is_break = false;
};

using NativeFn = std::function<EvalOutcome(RuntimeContext&)>;

using Ast::IntBinKind;
using Ast::IntUnaryKind;
using Ast::FloatBinKind;
using Ast::CastKind;
using Ast::CmpKind;
using Ast::RuntimeIntrinsicKind;

// Portable declarative external C symbol specification (zero dlopen handle, zero NativeFn).
struct FfiBinding {
    std::string lib_name;      // "" = default process/libc, "m" = libm, ...
    std::string symbol_name;   // C symbol name
    uint64_t args_shape_addr = 0;
    uint64_t ret_shape_addr = 0;
    SymbolId cc = 0;           // Calling convention symbol (e.g. "c")
};

// Two-stage indirect C function pointer binder (compile-time ABI, runtime fn_ptr slot).
struct FfiBindPtrSpec {
    SymbolId fn_slot = 0;
    uint64_t args_shape_addr = 0;
    uint64_t ret_shape_addr = 0;
    SymbolId cc = 0;
};

// Runtime-bound indirect C function pointer (Stage 2 output of FfiBindPtrProto; non-stageable).
struct BoundFfiSpec {
    void* fn_ptr = nullptr;
    uint64_t args_shape_addr = 0;
    uint64_t ret_shape_addr = 0;
    SymbolId cc = 0;
};

struct IntBinOp {
    IntBinKind op;
    uint8_t width = 0;
    SymbolId lhs = 0;
    SymbolId rhs = 0;
};

struct IntUnaryOp {
    IntUnaryKind op;
    uint8_t width = 0;
    SymbolId src = 0;
};

struct FloatBinOp {
    FloatBinKind op;
    uint8_t width = 0;
    SymbolId lhs = 0;
    SymbolId rhs = 0;
};

struct CastOp {
    CastKind op;
    uint8_t from_width = 0;
    uint8_t to_width = 0;
    SymbolId src = 0;
};

struct CmpOp {
    CmpKind op;
    uint8_t width = 0;
    SymbolId lhs = 0;
    SymbolId rhs = 0;
};

struct RuntimeOp {
    RuntimeIntrinsicKind op;
};

// Pure-data hardware / LLVM IR / runtime reflection intrinsic specification (zero std::function closure).
using IntrinsicSpec = std::variant<IntBinOp, IntUnaryOp, FloatBinOp, CastOp, CmpOp, RuntimeOp>;

struct AstProto {
    Ast::ExprPtr ast;
};

struct NativeProto {
    std::string extern_name;
    NativeFn fn;
};

struct FfiProto {
    FfiBinding binding;
};

struct FfiBindPtrProto {
    FfiBindPtrSpec spec;
};

struct BoundFfiProto {
    BoundFfiSpec spec;
};

struct IntrinsicProto {
    IntrinsicSpec spec;
};

// Pure-data closed sum type residing in PrototypeArena.
// Exposed in Lang as an 8-byte opaque handle of shape `prototype_shape`.
// All consumers (Evaluator, AOT runtime, LLVM codegen, AST reifier) dispatch externally via std::visit.
struct PrototypeObject {
    std::variant<
        AstProto,
        NativeProto,
        FfiProto,
        FfiBindPtrProto,
        BoundFfiProto,
        IntrinsicProto> payload;
};

class PrototypeArena {
private:
    std::vector<std::unique_ptr<PrototypeObject>> objects_;

    template <typename Payload>
    uint64_t emplace(Payload&& p) {
        auto obj = std::make_unique<PrototypeObject>(PrototypeObject{std::forward<Payload>(p)});
        uint64_t addr = reinterpret_cast<uint64_t>(obj.get());
        objects_.push_back(std::move(obj));
        return addr;
    }

public:
    uint64_t create_ast(Ast::ExprPtr expr);
    uint64_t create_native(std::string extern_name, NativeFn fn);
    uint64_t create_ffi_extern(FfiBinding binding);
    uint64_t create_ffi_bind_ptr(FfiBindPtrSpec spec);
    uint64_t create_bound_ffi(BoundFfiSpec spec);
    uint64_t create_intrinsic(IntrinsicSpec spec);
    const PrototypeObject* get(uint64_t addr) const;
};


// Single input slot constraint (pure constexpr data, zero RuntimeContext dependency).
struct IntrinsicSlotSpec {
    std::string_view name;              // Literal slot name for RuntimeOp (empty for Int/Float/Cast/Cmp)
    SymbolId sym = 0;                   // Deterministic SymbolId (constexpr hash_symbol(name) for RuntimeOp)
    const ShapeLayout* shape = nullptr; // Exact built-in ShapeLayout* (&lang_builtin_shape_*), or nullptr
    uint8_t width = 0;                  // Non-zero = byte-width check (IntBin / IntUnary / FloatBin / Cast / Cmp)
};

// Unified static signature SSOT for all 6 Core Intrinsic classes.
struct IntrinsicSignature {
    std::string_view name;                     // Qualified name for RuntimeOp (e.g. "field_map.insert")
    std::array<IntrinsicSlotSpec, 3> inputs{}; // At most 3 input slots (zero heap allocation)
    uint8_t input_count = 0;
    const ShapeLayout* ret_shape = nullptr;    // Fixed built-in return layout, or nullptr if variable-length
    bool may_oob = false;                      // Index-out-of-bounds family (FieldMapAt/SymbolByteAt/BytesAt/BytesSlice)

    constexpr std::span<const IntrinsicSlotSpec> params() const noexcept {
        return {inputs.data(), input_count};
    }
};

constexpr const ShapeLayout* raw_shape_layout(uint8_t width) noexcept {
    switch (width) {
        case 1: return &lang_builtin_shape_raw1;
        case 2: return &lang_builtin_shape_raw2;
        case 4: return &lang_builtin_shape_raw4;
        case 8: return &lang_builtin_shape_raw8;
        default: return nullptr;
    }
}

constexpr IntrinsicSignature runtime_intrinsic_signature(RuntimeIntrinsicKind op) noexcept {
    auto slot = [](std::string_view n, const ShapeLayout* sl) constexpr {
        return IntrinsicSlotSpec{n, Utility::hash_symbol(n), sl, 0};
    };
    using K = RuntimeIntrinsicKind;
    switch (op) {
        case K::FieldMapEmpty:     return {"field_map.empty", {}, 0, &lang_builtin_shape_field_map, false};
        case K::FieldMapIsEmpty:   return {"field_map.is_empty", {slot("map", &lang_builtin_shape_field_map)}, 1, &lang_builtin_shape_raw1, false};
        case K::FieldMapCount:     return {"field_map.count", {slot("map", &lang_builtin_shape_field_map)}, 1, &lang_builtin_shape_raw8, false};
        case K::FieldMapGet:       return {"field_map.get", {slot("map", &lang_builtin_shape_field_map), slot("sym", &lang_builtin_shape_symbol)}, 2, &lang_builtin_shape_pointer, false};
        case K::FieldMapAt:        return {"field_map.at", {slot("map", &lang_builtin_shape_field_map), slot("index", &lang_builtin_shape_raw8)}, 2, &lang_builtin_shape_field_entry, true};
        case K::FieldMapInsert:    return {"field_map.insert", {slot("map", &lang_builtin_shape_field_map), slot("sym", &lang_builtin_shape_symbol), slot("ptr", &lang_builtin_shape_pointer)}, 3, &lang_builtin_shape_field_map, false};
        case K::FieldMapPtrShape:  return {"field_map.ptr_shape", {slot("ptr", &lang_builtin_shape_pointer)}, 1, &lang_builtin_shape_pointer, false};
        case K::InternShape:       return {"shapes.intern_shape", {slot("shape", &lang_builtin_shape_meta)}, 1, &lang_builtin_shape_pointer, false};
        case K::SymbolByteLen:     return {"symbols.byte_len", {slot("sym", &lang_builtin_shape_symbol)}, 1, &lang_builtin_shape_raw8, false};
        case K::SymbolByteAt:      return {"symbols.byte_at", {slot("sym", &lang_builtin_shape_symbol), slot("index", &lang_builtin_shape_raw8)}, 2, &lang_builtin_shape_raw1, true};
        case K::SymbolToBytes:     return {"symbols.to_bytes", {slot("sym", &lang_builtin_shape_symbol)}, 1, nullptr, false};
        case K::SymbolInternBytes: return {"symbols.intern_bytes", {slot("bytes", nullptr)}, 1, &lang_builtin_shape_symbol, false};
        case K::BytesAt:           return {"intrinsics.bytes_at", {slot("bytes", nullptr), slot("index", &lang_builtin_shape_raw8)}, 2, &lang_builtin_shape_raw1, true};
        case K::BytesSlice:        return {"intrinsics.bytes_slice", {slot("bytes", nullptr), slot("start", &lang_builtin_shape_raw8), slot("len", &lang_builtin_shape_raw8)}, 3, nullptr, true};
        case K::BytesConcat:       return {"intrinsics.bytes_concat", {slot("lhs", nullptr), slot("rhs", nullptr)}, 2, nullptr, false};
    }
    return {"unknown", {}, 0, nullptr, false};
}

constexpr IntrinsicSignature intrinsic_signature(const IntrinsicSpec& spec) noexcept {
    auto wslot = [](SymbolId sym, uint8_t w) constexpr {
        return IntrinsicSlotSpec{{}, sym, nullptr, w};
    };
    return std::visit([&](const auto& op) constexpr -> IntrinsicSignature {
        using T = std::decay_t<decltype(op)>;
        if constexpr (std::is_same_v<T, IntBinOp> || std::is_same_v<T, FloatBinOp>) {
            return {{}, {wslot(op.lhs, op.width), wslot(op.rhs, op.width)}, 2, raw_shape_layout(op.width), false};
        } else if constexpr (std::is_same_v<T, IntUnaryOp>) {
            return {{}, {wslot(op.src, op.width)}, 1, raw_shape_layout(op.width), false};
        } else if constexpr (std::is_same_v<T, CastOp>) {
            return {{}, {wslot(op.src, op.from_width)}, 1, raw_shape_layout(op.to_width), false};
        } else if constexpr (std::is_same_v<T, CmpOp>) {
            return {{}, {wslot(op.lhs, op.width), wslot(op.rhs, op.width)}, 2, &lang_builtin_shape_raw1, false};
        } else {
            return runtime_intrinsic_signature(op.op);
        }
    }, spec);
}

// Shared intrinsic & synchronous prototype dispatch (used by Evaluator, AotBridge, and partial evaluators).
Value eval_intrinsic(RuntimeContext& rt, const IntrinsicSpec& spec);
EvalOutcome eval_sync_proto(RuntimeContext& rt, uint64_t proto_addr);

} // namespace reverSilly::Lang::Runtime
