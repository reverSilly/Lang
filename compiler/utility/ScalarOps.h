#pragma once

#include <limits.h>
#include <stdint.h>
#include <type_traits>

// Freestanding, zero-branch, zero-exception scalar operations (RFC-005).
// Shared across three consumers:
//   1. runtime/PureOps.cpp (embedded_ops.bc): calls compute functions directly -> single LLVM instructions.
//   2. eval/Evaluator.cpp (host interpreter): guards with *_ok predicates before calling compute functions.
//   3. opt/AstConstProp.cpp (compile-time partial evaluator): guards with *_ok predicates before folding.

namespace reverSilly::Lang::Utility::ScalarOps {

template <typename U>
using SignedOf = std::make_signed_t<U>;

// --- Host-only UB guard predicates (never called in embedded_ops.bc) ---

template <typename U>
constexpr bool div_nonzero(U b) noexcept {
    return b != 0;
}

template <typename U>
constexpr bool sdiv_no_overflow(U a, U b) noexcept {
    using S = SignedOf<U>;
    constexpr S kMin = static_cast<S>(U{1} << (sizeof(U) * 8 - 1));
    return !(static_cast<S>(a) == kMin && static_cast<S>(b) == static_cast<S>(-1));
}

template <typename U>
constexpr bool sdiv_ok(U a, U b) noexcept {
    return div_nonzero(b) && sdiv_no_overflow(a, b);
}

template <typename U>
constexpr bool shift_ok(U b) noexcept {
    return b < static_cast<U>(sizeof(U) * 8);
}

// --- Pure zero-branch integer binary, unary & comparison ops ---

template <typename U> constexpr U add(U a, U b) noexcept { return static_cast<U>(a + b); }
template <typename U> constexpr U sub(U a, U b) noexcept { return static_cast<U>(a - b); }
template <typename U> constexpr U mul(U a, U b) noexcept { return static_cast<U>(a * b); }

template <typename U>
constexpr U sdiv(U a, U b) noexcept {
    using S = SignedOf<U>;
    return static_cast<U>(static_cast<S>(static_cast<S>(a) / static_cast<S>(b)));
}

template <typename U>
constexpr U udiv(U a, U b) noexcept {
    return static_cast<U>(a / b);
}

template <typename U>
constexpr U srem(U a, U b) noexcept {
    using S = SignedOf<U>;
    return static_cast<U>(static_cast<S>(static_cast<S>(a) % static_cast<S>(b)));
}

template <typename U>
constexpr U urem(U a, U b) noexcept {
    return static_cast<U>(a % b);
}

template <typename U> constexpr U bitand_op(U a, U b) noexcept { return static_cast<U>(a & b); }
template <typename U> constexpr U bitor_op(U a, U b) noexcept { return static_cast<U>(a | b); }
template <typename U> constexpr U bitxor_op(U a, U b) noexcept { return static_cast<U>(a ^ b); }
template <typename U> constexpr U shl(U a, U b) noexcept { return static_cast<U>(a << b); }
template <typename U> constexpr U ashr(U a, U b) noexcept { return static_cast<U>(static_cast<SignedOf<U>>(a) >> b); }
template <typename U> constexpr U lshr(U a, U b) noexcept { return static_cast<U>(a >> b); }
template <typename U> constexpr U bitnot_op(U a) noexcept { return static_cast<U>(~a); }

template <typename U> constexpr uint8_t eq(U a, U b) noexcept { return a == b ? 1 : 0; }
template <typename U> constexpr uint8_t slt(U a, U b) noexcept { return static_cast<SignedOf<U>>(a) < static_cast<SignedOf<U>>(b) ? 1 : 0; }
template <typename U> constexpr uint8_t ult(U a, U b) noexcept { return a < b ? 1 : 0; }
template <typename U> constexpr uint8_t sle(U a, U b) noexcept { return static_cast<SignedOf<U>>(a) <= static_cast<SignedOf<U>>(b) ? 1 : 0; }
template <typename U> constexpr uint8_t ule(U a, U b) noexcept { return a <= b ? 1 : 0; }

// --- Pure floating-point binary & comparison ops ---

template <typename F> constexpr F fadd(F a, F b) noexcept { return a + b; }
template <typename F> constexpr F fsub(F a, F b) noexcept { return a - b; }
template <typename F> constexpr F fmul(F a, F b) noexcept { return a * b; }
template <typename F> constexpr F fdiv(F a, F b) noexcept { return a / b; }
template <typename F> constexpr uint8_t feq(F a, F b) noexcept { return a == b ? 1 : 0; }
template <typename F> constexpr uint8_t flt(F a, F b) noexcept { return a < b ? 1 : 0; }
template <typename F> constexpr uint8_t fle(F a, F b) noexcept { return a <= b ? 1 : 0; }

// --- Pure casts ---

template <typename FromU, typename ToU>
constexpr ToU sext(FromU v) noexcept {
    return static_cast<ToU>(static_cast<SignedOf<ToU>>(static_cast<SignedOf<FromU>>(v)));
}

template <typename FromU, typename ToU>
constexpr ToU zext(FromU v) noexcept {
    return static_cast<ToU>(v);
}

template <typename FromU, typename ToU>
constexpr ToU trunc(FromU v) noexcept {
    return static_cast<ToU>(v);
}

template <typename FromU, typename ToF>
constexpr ToF sitofp(FromU v) noexcept {
    return static_cast<ToF>(static_cast<SignedOf<FromU>>(v));
}

template <typename FromU, typename ToF>
constexpr ToF uitofp(FromU v) noexcept {
    return static_cast<ToF>(v);
}

template <typename FromF, typename ToU>
constexpr ToU fptosi(FromF v) noexcept {
    return static_cast<ToU>(static_cast<SignedOf<ToU>>(v));
}

template <typename FromF, typename ToU>
constexpr ToU fptoui(FromF v) noexcept {
    return static_cast<ToU>(v);
}

constexpr double fpext(float v) noexcept { return static_cast<double>(v); }
constexpr float fptrunc(double v) noexcept { return static_cast<float>(v); }

// --- Arbitrary-width byte equality ---

inline uint8_t eq_bytes(const uint8_t* a, const uint8_t* b, uint64_t len) noexcept {
    for (uint64_t i = 0; i < len; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

} // namespace reverSilly::Lang::Utility::ScalarOps
