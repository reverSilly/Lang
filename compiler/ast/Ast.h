#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Ast {

enum class BuiltinKind : uint8_t {
    // 3 nullary environment & coroutine cursors
    This,
    Caller,
    In,

    // 5 evaluation & coroutine lifecycle / reflection primitives
    Evaluate,
    Block,
    New,
    Destroy,
    CoroRootFrame,

    // 5 allocation & slot state-machine primitives
    Allocate,
    AllocateVal,
    Touch,
    Bind,
    Drop,

    // 2 raw bit read/write primitives (POD/RAII-agnostic)
    Deref,
    Write,

    // 2 navigation & reflection primitives
    Field,
    Shape,

    // 3 control-flow & coroutine primitives
    Branch,
    Break,
    Resume,
};

// Signedness is encoded directly into LLVM-aligned opcodes — zero redundant fields across all 5 variants.
enum class IntBinKind : uint8_t {
    Add, Sub, Mul, SDiv, UDiv, SRem, URem, BitAnd, BitOr, BitXor, Shl, AShr, LShr,
};

enum class IntUnaryKind : uint8_t {
    BitNot,
};

enum class FloatBinKind : uint8_t {
    Add, Sub, Mul, Div,
};

enum class CastKind : uint8_t {
    SExt, ZExt, Trunc, FPExt, FPTrunc, SIToFP, UIToFP, FPToSI, FPToUI,
};

enum class CmpKind : uint8_t {
    EqBytes, SLt, ULt, SLe, ULe, FEq, FLt, FLe,
};

// Stageable runtime reflection & arena intrinsics (zero host capability dependency).
enum class RuntimeIntrinsicKind : uint8_t {
    FieldMapEmpty,
    FieldMapIsEmpty,
    FieldMapCount,
    FieldMapGet,
    FieldMapAt,
    FieldMapInsert,
    FieldMapPtrShape,
    InternShape,
    SymbolByteLen,
    SymbolByteAt,
    SymbolToBytes,
    SymbolInternBytes,
    BytesAt,
    BytesSlice,
    BytesConcat,
};

struct Expr;
using ExprPtr = std::shared_ptr<const Expr>;

// Pure-value structural layout tree (zero RuntimeContext / ShapeArena dependency).
// Used only where a layout is needed without a value (ShapeVal, FFI ABI args/ret).
struct AstField;
struct AstShape {
    uint64_t size = 0;
    uint64_t align = 1;
    std::vector<AstField> fields;
};
struct AstField {
    std::string name;
    uint64_t offset = 0;
    AstShape shape;
    uint8_t mutability = 0;
};

// Environment-independent intrinsic specs (slot names stored as std::string for delayed interning).
struct AstIntBinOp   { IntBinKind op;   uint8_t width = 0; std::string lhs, rhs; };
struct AstIntUnaryOp { IntUnaryKind op; uint8_t width = 0; std::string src; };
struct AstFloatBinOp { FloatBinKind op; uint8_t width = 0; std::string lhs, rhs; };
struct AstCastOp     { CastKind op;     uint8_t from_width = 0, to_width = 0; std::string src; };
struct AstCmpOp      { CmpKind op;      uint8_t width = 0; std::string lhs, rhs; };
struct AstRuntimeOp  { RuntimeIntrinsicKind op; };

using AstIntrinsicSpec = std::variant<
    AstIntBinOp,
    AstIntUnaryOp,
    AstFloatBinOp,
    AstCastOp,
    AstCmpOp,
    AstRuntimeOp>;

// 8-variant standalone compile-time constant value (zero RuntimeContext dependency).
// Strictly excludes all Pointer, Handle, NativeProto, and runtime-bound BoundFfiProto values.
struct AstStructField;

struct RawBytes {
    uint64_t align = 1;
    std::vector<uint8_t> bytes;
};

struct SymbolVal {
    std::string name;
};

struct ShapeVal {
    AstShape shape;
};

struct AstProtoVal {
    ExprPtr ast;
};

struct IntrinsicVal {
    AstIntrinsicSpec spec;
};

struct FfiExternVal {
    std::string lib_name;
    std::string symbol_name;
    AstShape args;
    AstShape ret;
    std::string cc;
};

struct FfiBindPtrVal {
    std::string fn_slot;
    AstShape args;
    AstShape ret;
    std::string cc;
};

struct StructVal {
    uint64_t size = 0;
    uint64_t align = 1;
    std::vector<AstStructField> fields;

    StructVal();
    ~StructVal();
    StructVal(const StructVal&);
    StructVal(StructVal&&) noexcept;
    StructVal& operator=(const StructVal&);
    StructVal& operator=(StructVal&&) noexcept;
};

struct AstValue {
    using Variant = std::variant<
        RawBytes,
        SymbolVal,
        ShapeVal,
        AstProtoVal,
        IntrinsicVal,
        FfiExternVal,
        FfiBindPtrVal,
        StructVal>;

    Variant data;

    AstValue();
    ~AstValue();
    AstValue(const AstValue&);
    AstValue(AstValue&&) noexcept;
    AstValue& operator=(const AstValue&);
    AstValue& operator=(AstValue&&) noexcept;
    template <typename T>
    explicit AstValue(T&& v) : data(std::forward<T>(v)) {}
};

struct AstStructField {
    std::string name;
    uint64_t offset = 0;
    AstValue value;
    uint8_t mutability = 0;
};

inline StructVal::StructVal() = default;
inline StructVal::~StructVal() = default;
inline StructVal::StructVal(const StructVal&) = default;
inline StructVal::StructVal(StructVal&&) noexcept = default;
inline StructVal& StructVal::operator=(const StructVal&) = default;
inline StructVal& StructVal::operator=(StructVal&&) noexcept = default;

inline AstValue::AstValue() : data(RawBytes{1, {}}) {}
inline AstValue::~AstValue() = default;
inline AstValue::AstValue(const AstValue&) = default;
inline AstValue::AstValue(AstValue&&) noexcept = default;
inline AstValue& AstValue::operator=(const AstValue&) = default;
inline AstValue& AstValue::operator=(AstValue&&) noexcept = default;

// Layer 0 Builtin invocation: #name or #name(arg1, arg2, ...)
struct BuiltinExpr {
    BuiltinKind kind;
    std::vector<ExprPtr> args;
};

// Layer 0 sequence: a ; b (evaluates left, discards value, returns right)
struct SequenceExpr {
    std::vector<ExprPtr> items;
};

// Environment-independent constant value node.
struct ValueExpr {
    AstValue value;
};

struct Expr {
    using Variant = std::variant<
        BuiltinExpr,
        SequenceExpr,
        ValueExpr>;

    Variant node;

    template <typename T>
    explicit Expr(T&& n) : node(std::forward<T>(n)) {}
};

template <typename T, typename... Args>
inline ExprPtr make_expr(Args&&... args) {
    return std::make_shared<const Expr>(T{std::forward<Args>(args)...});
}

inline ExprPtr make_symbol_expr(std::string name) {
    return make_expr<ValueExpr>(AstValue(SymbolVal{std::move(name)}));
}

} // namespace reverSilly::Lang::Ast
