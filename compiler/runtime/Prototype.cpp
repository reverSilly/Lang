#include "Prototype.h"
#include "Profiler.h"
#include "PureOps.h"
#include "Runtime.h"
#include "../utility/Overloaded.h"

#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace reverSilly::Lang::Runtime {

namespace {

uint64_t raw_shape_for_width(const ShapeArena& shapes, uint8_t width) {
    switch (width) {
        case 1: return shapes.raw1_shape;
        case 2: return shapes.raw2_shape;
        case 4: return shapes.raw4_shape;
        case 8: return shapes.raw8_shape;
        default:
            throw std::runtime_error("intrinsic: unsupported byte width " + std::to_string(width));
    }
}

Value read_slot_bytes(RuntimeContext& rt, SymbolId sym, uint8_t expected_width) {
    FrameDesc* f = rt.current_frame();
    if (!f) throw std::runtime_error("intrinsic: no active frame");
    PointerLayout p = f->field(sym);
    if (p.is_null()) {
        throw std::runtime_error("intrinsic: missing slot '" + std::string(rt.symbols.name(sym)) + "' in #this");
    }
    Value v = rt.deref(p);
    const auto sz = rt.bytes(v).size();
    if (sz != expected_width) {
        throw std::runtime_error(
            "intrinsic: slot '" + std::string(rt.symbols.name(sym)) + "' byte width mismatch (got " +
            std::to_string(sz) + ", expected " + std::to_string(expected_width) + ")");
    }
    return v;
}

std::array<Value, 3> read_intrinsic_inputs(RuntimeContext& rt, const IntrinsicSignature& sig) {
    FrameDesc* f = rt.current_frame();
    if (!f) throw std::runtime_error("intrinsic: no active frame");
    std::array<Value, 3> out{};
    const auto params = sig.params();
    for (size_t i = 0; i < params.size(); ++i) {
        PointerLayout p = f->field(params[i].sym);
        if (p.is_null()) {
            throw std::runtime_error(
                "intrinsic: missing required field '" + std::string(params[i].name) + "' in #this");
        }
        Value v = rt.deref(p);
        if (params[i].shape && v.shape_addr != reinterpret_cast<uint64_t>(params[i].shape)) {
            throw std::runtime_error(
                "intrinsic: field '" + std::string(params[i].name) + "' shape mismatch (got " +
                rt.describe_shape(v.shape_addr) + ")");
        }
        out[i] = v;
    }
    return out;
}

} // namespace

uint64_t PrototypeArena::create_ast(Ast::ExprPtr expr) { return emplace(AstProto{std::move(expr)}); }
uint64_t PrototypeArena::create_native(std::string extern_name, NativeFn fn) {
    return emplace(NativeProto{std::move(extern_name), std::move(fn)});
}
uint64_t PrototypeArena::create_ffi_bind_ptr(FfiBindPtrSpec spec) { return emplace(FfiBindPtrProto{spec}); }
uint64_t PrototypeArena::create_intrinsic(IntrinsicSpec spec) { return emplace(IntrinsicProto{spec}); }

const PrototypeObject* PrototypeArena::get(uint64_t addr) const {
    if (addr == 0) {
        throw std::runtime_error("PrototypeArena::get: null prototype handle");
    }
    return reinterpret_cast<const PrototypeObject*>(addr);
}

Value eval_intrinsic(RuntimeContext& rt, const IntrinsicSpec& spec) {
    auto raw_out = [&](uint8_t w, const auto& val) {
        return rt.push(raw_shape_for_width(rt.shapes, w), val);
    };
    auto flag_out = [&](bool b) {
        return rt.push<uint8_t>(rt.shapes.raw1_shape, b ? 1 : 0);
    };
    auto dispatch_int = [&](uint8_t w, auto&& fn) -> Value {
        switch (w) {
            case 1: return fn.template operator()<uint8_t>();
            case 2: return fn.template operator()<uint16_t>();
            case 4: return fn.template operator()<uint32_t>();
            case 8: return fn.template operator()<uint64_t>();
            default: throw std::runtime_error("intrinsic: unsupported byte width " + std::to_string(w));
        }
    };
    auto dispatch_fp = [&](uint8_t w, auto&& fn) -> Value {
        if (w == 4) return fn.template operator()<float>();
        if (w == 8) return fn.template operator()<double>();
        throw std::runtime_error("intrinsic: unsupported float width " + std::to_string(w));
    };

    return std::visit(Utility::Overloaded{
        [&](const IntBinOp& op) -> Value {
            using K = IntBinKind;
            auto a_val = read_slot_bytes(rt, op.lhs, op.width);
            auto b_val = read_slot_bytes(rt, op.rhs, op.width);
            return dispatch_int(op.width, [&]<typename U>() -> Value {
                const U a = rt.as<U>(a_val), b = rt.as<U>(b_val);
                auto run = [&](auto f8, auto f16, auto f32, auto f64) -> Value {
                    if constexpr (sizeof(U) == 1) return raw_out(1, f8(a, b));
                    else if constexpr (sizeof(U) == 2) return raw_out(2, f16(a, b));
                    else if constexpr (sizeof(U) == 4) return raw_out(4, f32(a, b));
                    else return raw_out(8, f64(a, b));
                };
                switch (op.op) {
                    case K::Add:    return run(lang_bc_add_i8,    lang_bc_add_i16,    lang_bc_add_i32,    lang_bc_add_i64);
                    case K::Sub:    return run(lang_bc_sub_i8,    lang_bc_sub_i16,    lang_bc_sub_i32,    lang_bc_sub_i64);
                    case K::Mul:    return run(lang_bc_mul_i8,    lang_bc_mul_i16,    lang_bc_mul_i32,    lang_bc_mul_i64);
                    case K::SDiv:
                        if (!scalar_div_nonzero(b)) throw std::runtime_error("intrinsic sdiv: division by zero");
                        if (!scalar_sdiv_no_overflow(a, b)) throw std::runtime_error("intrinsic sdiv: signed overflow");
                        return run(lang_bc_sdiv_i8, lang_bc_sdiv_i16, lang_bc_sdiv_i32, lang_bc_sdiv_i64);
                    case K::UDiv:
                        if (!scalar_div_nonzero(b)) throw std::runtime_error("intrinsic udiv: division by zero");
                        return run(lang_bc_udiv_i8, lang_bc_udiv_i16, lang_bc_udiv_i32, lang_bc_udiv_i64);
                    case K::SRem:
                        if (!scalar_div_nonzero(b)) throw std::runtime_error("intrinsic srem: division by zero");
                        if (!scalar_sdiv_no_overflow(a, b)) return raw_out(op.width, static_cast<U>(0));
                        return run(lang_bc_srem_i8, lang_bc_srem_i16, lang_bc_srem_i32, lang_bc_srem_i64);
                    case K::URem:
                        if (!scalar_div_nonzero(b)) throw std::runtime_error("intrinsic urem: division by zero");
                        return run(lang_bc_urem_i8, lang_bc_urem_i16, lang_bc_urem_i32, lang_bc_urem_i64);
                    case K::BitAnd: return run(lang_bc_bitand_i8, lang_bc_bitand_i16, lang_bc_bitand_i32, lang_bc_bitand_i64);
                    case K::BitOr:  return run(lang_bc_bitor_i8,  lang_bc_bitor_i16,  lang_bc_bitor_i32,  lang_bc_bitor_i64);
                    case K::BitXor: return run(lang_bc_bitxor_i8, lang_bc_bitxor_i16, lang_bc_bitxor_i32, lang_bc_bitxor_i64);
                    case K::Shl:
                        if (!scalar_shift_ok(b)) throw std::runtime_error("intrinsic shl: shift amount out of range");
                        return run(lang_bc_shl_i8, lang_bc_shl_i16, lang_bc_shl_i32, lang_bc_shl_i64);
                    case K::AShr:
                        if (!scalar_shift_ok(b)) throw std::runtime_error("intrinsic ashr: shift amount out of range");
                        return run(lang_bc_ashr_i8, lang_bc_ashr_i16, lang_bc_ashr_i32, lang_bc_ashr_i64);
                    case K::LShr:
                        if (!scalar_shift_ok(b)) throw std::runtime_error("intrinsic lshr: shift amount out of range");
                        return run(lang_bc_lshr_i8, lang_bc_lshr_i16, lang_bc_lshr_i32, lang_bc_lshr_i64);
                }
                throw std::runtime_error("Runtime::eval_intrinsic: unknown IntBinKind");
            });
        },

        [&](const IntUnaryOp& op) -> Value {
            if (op.op != IntUnaryKind::BitNot) {
                throw std::runtime_error("Runtime::eval_intrinsic: unknown IntUnaryOp");
            }
            auto src_val = read_slot_bytes(rt, op.src, op.width);
            return dispatch_int(op.width, [&]<typename U>() -> Value {
                const U v = rt.as<U>(src_val);
                if constexpr (sizeof(U) == 1) return raw_out(1, lang_bc_bitnot_i8(v));
                else if constexpr (sizeof(U) == 2) return raw_out(2, lang_bc_bitnot_i16(v));
                else if constexpr (sizeof(U) == 4) return raw_out(4, lang_bc_bitnot_i32(v));
                else return raw_out(8, lang_bc_bitnot_i64(v));
            });
        },

        [&](const FloatBinOp& op) -> Value {
            using K = FloatBinKind;
            auto a_val = read_slot_bytes(rt, op.lhs, op.width);
            auto b_val = read_slot_bytes(rt, op.rhs, op.width);
            return dispatch_fp(op.width, [&]<typename F>() -> Value {
                const F a = rt.as<F>(a_val), b = rt.as<F>(b_val);
                auto run = [&](auto f32, auto f64) -> Value {
                    if constexpr (sizeof(F) == 4) return raw_out(4, f32(a, b));
                    else return raw_out(8, f64(a, b));
                };
                switch (op.op) {
                    case K::Add: return run(lang_bc_fadd_f32, lang_bc_fadd_f64);
                    case K::Sub: return run(lang_bc_fsub_f32, lang_bc_fsub_f64);
                    case K::Mul: return run(lang_bc_fmul_f32, lang_bc_fmul_f64);
                    case K::Div: return run(lang_bc_fdiv_f32, lang_bc_fdiv_f64);
                }
                throw std::runtime_error("Runtime::eval_intrinsic: unknown FloatBinOp");
            });
        },

        [&](const CastOp& op) -> Value {
            using K = CastKind;
            auto src_val = read_slot_bytes(rt, op.src, op.from_width);
            switch (op.op) {
                case K::SExt:
                case K::ZExt:
                case K::Trunc:
                    return dispatch_int(op.from_width, [&]<typename SrcU>() -> Value {
                        const SrcU v = rt.as<SrcU>(src_val);
                        return dispatch_int(op.to_width, [&]<typename DstU>() -> Value {
                            if (op.op == K::SExt) {
                                return raw_out(op.to_width, static_cast<DstU>(static_cast<std::make_signed_t<DstU>>(static_cast<std::make_signed_t<SrcU>>(v))));
                            }
                            return raw_out(op.to_width, static_cast<DstU>(v));
                        });
                    });
                case K::FPExt:   return raw_out(8, lang_bc_fpext_f32_to_f64(rt.as<float>(src_val)));
                case K::FPTrunc: return raw_out(4, lang_bc_fptrunc_f64_to_f32(rt.as<double>(src_val)));
                case K::SIToFP:
                case K::UIToFP:
                    return dispatch_int(op.from_width, [&]<typename SrcU>() -> Value {
                        const SrcU v = rt.as<SrcU>(src_val);
                        return dispatch_fp(op.to_width, [&]<typename DstF>() -> Value {
                            return raw_out(op.to_width, op.op == K::SIToFP
                                ? static_cast<DstF>(static_cast<std::make_signed_t<SrcU>>(v))
                                : static_cast<DstF>(v));
                        });
                    });
                case K::FPToSI:
                case K::FPToUI:
                    return dispatch_fp(op.from_width, [&]<typename SrcF>() -> Value {
                        const SrcF v = rt.as<SrcF>(src_val);
                        return dispatch_int(op.to_width, [&]<typename DstU>() -> Value {
                            return raw_out(op.to_width, op.op == K::FPToSI
                                ? static_cast<DstU>(static_cast<std::make_signed_t<DstU>>(v))
                                : static_cast<DstU>(v));
                        });
                    });
            }
            throw std::runtime_error("Runtime::eval_intrinsic: unknown CastKind");
        },

        [&](const CmpOp& op) -> Value {
            using K = CmpKind;
            auto a_val = read_slot_bytes(rt, op.lhs, op.width);
            auto b_val = read_slot_bytes(rt, op.rhs, op.width);
            if (op.op == K::EqBytes) {
                return flag_out(lang_bc_eq_bytes(rt.bytes(a_val).data(), rt.bytes(b_val).data(), op.width) != 0);
            }
            if (op.op == K::FEq || op.op == K::FLt || op.op == K::FLe) {
                return dispatch_fp(op.width, [&]<typename F>() -> Value {
                    const F a = rt.as<F>(a_val), b = rt.as<F>(b_val);
                    if constexpr (sizeof(F) == 4) {
                        return flag_out((op.op == K::FEq ? lang_bc_feq_f32 : (op.op == K::FLt ? lang_bc_flt_f32 : lang_bc_fle_f32))(a, b) != 0);
                    } else {
                        return flag_out((op.op == K::FEq ? lang_bc_feq_f64 : (op.op == K::FLt ? lang_bc_flt_f64 : lang_bc_fle_f64))(a, b) != 0);
                    }
                });
            }
            return dispatch_int(op.width, [&]<typename U>() -> Value {
                const U a = rt.as<U>(a_val), b = rt.as<U>(b_val);
                auto run = [&](auto f8, auto f16, auto f32, auto f64) -> Value {
                    if constexpr (sizeof(U) == 1) return flag_out(f8(a, b) != 0);
                    else if constexpr (sizeof(U) == 2) return flag_out(f16(a, b) != 0);
                    else if constexpr (sizeof(U) == 4) return flag_out(f32(a, b) != 0);
                    else return flag_out(f64(a, b) != 0);
                };
                switch (op.op) {
                    case K::SLt: return run(lang_bc_slt_i8, lang_bc_slt_i16, lang_bc_slt_i32, lang_bc_slt_i64);
                    case K::ULt: return run(lang_bc_ult_i8, lang_bc_ult_i16, lang_bc_ult_i32, lang_bc_ult_i64);
                    case K::SLe: return run(lang_bc_sle_i8, lang_bc_sle_i16, lang_bc_sle_i32, lang_bc_sle_i64);
                    case K::ULe: return run(lang_bc_ule_i8, lang_bc_ule_i16, lang_bc_ule_i32, lang_bc_ule_i64);
                    default: throw std::runtime_error("Runtime::eval_intrinsic: unknown CmpKind");
                }
            });
        },

        [&](const RuntimeOp& op) -> Value {
            Profiler::record_intrinsic(op.op);
            const auto sig = runtime_intrinsic_signature(op.op);
            const auto in = read_intrinsic_inputs(rt, sig);
            using K = RuntimeIntrinsicKind;
            switch (op.op) {
                case K::FieldMapEmpty: {
                    FieldMapInline fm{};
                    lang_bc_field_map_empty(&fm);
                    return rt.push(rt.shapes.field_map_shape, fm);
                }
                case K::FieldMapIsEmpty: {
                    auto fm = rt.as<FieldMapInline>(in[0]);
                    return flag_out(lang_bc_field_map_is_empty(&fm) != 0);
                }
                case K::FieldMapCount: {
                    auto fm = rt.as<FieldMapInline>(in[0]);
                    return rt.push<uint64_t>(rt.shapes.raw8_shape, lang_bc_field_map_count(&fm));
                }
                case K::FieldMapGet: {
                    auto fm = rt.as<FieldMapInline>(in[0]);
                    PointerLayout out{};
                    lang_bc_field_map_get(&fm, rt.as<SymbolId>(in[1]), &out);
                    return rt.make_pointer(out);
                }
                case K::FieldMapAt: {
                    auto fm = rt.as<FieldMapInline>(in[0]);
                    FieldEntry out{};
                    lang_bc_field_map_at(&fm, rt.as<uint64_t>(in[1]), &out);
                    return rt.push(rt.shapes.field_entry_shape, out);
                }
                case K::FieldMapInsert: {
                    auto next = rt.shapes.field_maps.insert(
                        rt.as<FieldMapInline>(in[0]), rt.as<SymbolId>(in[1]), rt.as<PointerLayout>(in[2]));
                    return rt.push(rt.shapes.field_map_shape, next);
                }
                case K::InternShape:
                    return rt.make_pointer(rt.intern_shape(rt.as<ShapeLayout>(in[0])));
                case K::SymbolByteLen:
                    return rt.push<uint64_t>(rt.shapes.raw8_shape, rt.symbols.name(rt.as<SymbolId>(in[0])).size());
                case K::SymbolByteAt:
                    return rt.push<uint8_t>(rt.shapes.raw1_shape, rt.symbol_byte_at(rt.as<SymbolId>(in[0]), rt.as<uint64_t>(in[1])));
                case K::SymbolToBytes:
                    return rt.make_raw_bytes(rt.symbols.name(rt.as<SymbolId>(in[0])));
                case K::SymbolInternBytes:
                    return rt.make_symbol(rt.symbol_intern_bytes(in[0]));
                case K::BytesAt:
                    return rt.push<uint8_t>(rt.shapes.raw1_shape, rt.bytes_at(in[0], rt.as<uint64_t>(in[1])));
                case K::BytesSlice:
                    return rt.bytes_slice(in[0], rt.as<uint64_t>(in[1]), rt.as<uint64_t>(in[2]));
                case K::BytesConcat:
                    return rt.bytes_concat(in[0], in[1]);
                case K::CliArgCount:
                    return rt.push<uint64_t>(rt.shapes.raw8_shape, rt.cli_arg_count());
                case K::CliArgAt:
                    return rt.cli_arg_at(rt.as<uint64_t>(in[0]));
            }
            throw std::runtime_error("Runtime::eval_intrinsic: unknown RuntimeIntrinsicKind");
        },
    }, spec);
}

EvalOutcome eval_sync_proto(RuntimeContext& rt, uint64_t proto_addr) {
    uint8_t* const m = rt.mark();
    const PrototypeObject* obj = rt.prototypes.get(proto_addr);
    if (const auto* np = std::get_if<NativeProto>(&obj->payload)) {
        if (!np->fn) {
            throw std::runtime_error("#evaluate: unbound native prototype '" + np->extern_name + "'");
        }
        EvalOutcome out = np->fn(rt);
        return EvalOutcome{rt.commit(m, out.value), out.is_break};
    }
    if (std::holds_alternative<AstProto>(obj->payload)) {
        throw std::runtime_error("#evaluate: AstProto requires AST Evaluator");
    }
    Value val{};
    if (const auto* p = std::get_if<FfiBindPtrProto>(&obj->payload)) {
        void* fn_ptr = reinterpret_cast<void*>(rt.as<uint64_t>(read_slot_bytes(rt, p->spec.fn_slot, 8)));
        if (!fn_ptr) {
            throw std::runtime_error("#evaluate: ffi.bind_ptr received null function pointer");
        }
        NativeFn bound_fn = rt.ffi_cache.bind_fn_ptr(
            rt, fn_ptr, p->spec.args_shape_addr, p->spec.ret_shape_addr, p->spec.cc);
        val = rt.make_proto(rt.prototypes.create_native("ffi.bound_ptr", std::move(bound_fn)));
    } else if (const auto* p = std::get_if<IntrinsicProto>(&obj->payload)) {
        val = eval_intrinsic(rt, p->spec);
    }
    return EvalOutcome{rt.commit(m, val), false};
}

ScalarUbKind check_int_binop_ub(const IntBinOp& op, const uint8_t* a_ptr, const uint8_t* b_ptr) noexcept {
    if (!a_ptr || !b_ptr) return ScalarUbKind::None;
    auto check = [&]<typename U>() -> ScalarUbKind {
        U a = 0, b = 0;
        std::memcpy(&a, a_ptr, sizeof(U));
        std::memcpy(&b, b_ptr, sizeof(U));
        switch (op.op) {
            case IntBinKind::SDiv:
                if (!scalar_div_nonzero(b)) return ScalarUbKind::DivByZero;
                if (!scalar_sdiv_no_overflow(a, b)) return ScalarUbKind::SignedOverflow;
                return ScalarUbKind::None;
            case IntBinKind::UDiv:
            case IntBinKind::SRem:
            case IntBinKind::URem:
                return scalar_div_nonzero(b) ? ScalarUbKind::None : ScalarUbKind::DivByZero;
            case IntBinKind::Shl:
            case IntBinKind::AShr:
            case IntBinKind::LShr:
                return scalar_shift_ok(b) ? ScalarUbKind::None : ScalarUbKind::ShiftOutOfRange;
            default:
                return ScalarUbKind::None;
        }
    };
    if (op.width == 1) return check.template operator()<uint8_t>();
    if (op.width == 2) return check.template operator()<uint16_t>();
    if (op.width == 4) return check.template operator()<uint32_t>();
    if (op.width == 8) return check.template operator()<uint64_t>();
    return ScalarUbKind::None;
}

} // namespace reverSilly::Lang::Runtime
