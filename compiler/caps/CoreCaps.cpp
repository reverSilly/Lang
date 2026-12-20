#include "Capabilities.h"

#include <limits>
#include <stdexcept>
#include <string>

namespace reverSilly::Lang::Caps::CapabilitiesDetail {

namespace {

uint8_t read_int_width(const StructView& args, std::string_view field_name, std::string_view op_name) {
    uint64_t w = args.u64(field_name);
    if (w != 1 && w != 2 && w != 4 && w != 8) {
        throw std::runtime_error(
            "capabilities.intrinsics." + std::string(op_name) + ": invalid integer width " + std::to_string(w));
    }
    return static_cast<uint8_t>(w);
}

uint8_t read_float_width(const StructView& args, std::string_view field_name, std::string_view op_name) {
    uint64_t w = args.u64(field_name);
    if (w != 4 && w != 8) {
        throw std::runtime_error(
            "capabilities.intrinsics." + std::string(op_name) + ": invalid float width " + std::to_string(w));
    }
    return static_cast<uint8_t>(w);
}

Runtime::Value runtime_intrinsic(Runtime::RuntimeContext& rt, Runtime::RuntimeIntrinsicKind kind) {
    return rt.make_proto_desc(rt.proto_descs.intern_intrinsic(Runtime::RuntimeOp{kind}));
}

template <typename OpT, auto WidthFn, auto Kind>
Runtime::Value make_binop_factory(Runtime::RuntimeContext& rt, std::string name) {
    return native_proto(rt, "capabilities.intrinsics." + name, [name](Runtime::RuntimeContext& r) {
        auto args = frame_view(r, "capabilities.intrinsics");
        OpT op{Kind, WidthFn(args, "width", name), args.symbol("lhs"), args.symbol("rhs")};
        return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
    });
}

template <typename OpT, auto SignedKind, auto UnsignedKind>
Runtime::Value make_signed_binop_factory(Runtime::RuntimeContext& rt, std::string name) {
    return native_proto(rt, "capabilities.intrinsics." + name, [name](Runtime::RuntimeContext& r) {
        auto args = frame_view(r, "capabilities.intrinsics");
        OpT op{args.flag("signed") ? SignedKind : UnsignedKind,
               read_int_width(args, "width", name), args.symbol("lhs"), args.symbol("rhs")};
        return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
    });
}

template <Runtime::CastKind Kind, uint8_t FromW, uint8_t ToW>
Runtime::Value make_fixed_cast_factory(Runtime::RuntimeContext& rt, const char* name) {
    std::string full = std::string("capabilities.intrinsics.") + name;
    return native_proto(rt, full, [full](Runtime::RuntimeContext& r) {
        Runtime::CastOp op{Kind, FromW, ToW, frame_view(r, full).symbol("src")};
        return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
    });
}

} // namespace

Runtime::Value build_constants_module(Runtime::RuntimeContext& rt) {
    auto& s = rt.shapes;
    auto shape_val = [&](uint64_t addr) {
        return rt.make_pointer(Runtime::PointerLayout{addr, s.shape_meta, 0});
    };

    return build_struct(rt, {
        {"true", rt.push<uint8_t>(s.raw1_shape, 1)},
        {"false", rt.push<uint8_t>(s.raw1_shape, 0)},
        {"u64_zero", rt.push<uint64_t>(s.raw8_shape, 0ULL)},
        {"u64_one", rt.push<uint64_t>(s.raw8_shape, 1ULL)},
        {"u64_max", rt.push<uint64_t>(s.raw8_shape, std::numeric_limits<uint64_t>::max())},
        {"unit_shape", shape_val(s.unit_shape)},
        {"raw1_shape", shape_val(s.raw1_shape)},
        {"raw2_shape", shape_val(s.raw2_shape)},
        {"raw4_shape", shape_val(s.raw4_shape)},
        {"raw8_shape", shape_val(s.raw8_shape)},
        {"symbol_shape", shape_val(s.symbol_shape)},
        {"pointer_shape", shape_val(s.pointer_shape)},
        {"field_entry_shape", shape_val(s.field_entry_shape)},
        {"field_map_shape", shape_val(s.field_map_shape)},
        {"shape_meta", shape_val(s.shape_meta)},
        {"prototype_shape", shape_val(s.prototype_shape)},
        {"proto_desc_shape", shape_val(s.proto_desc_shape)},
        {"handle_shape", shape_val(s.handle_shape)},
    });
}

Runtime::Value build_field_map_module(Runtime::RuntimeContext& rt) {
    using RK = Runtime::RuntimeIntrinsicKind;
    return build_struct(rt, {
        {"empty", runtime_intrinsic(rt, RK::FieldMapEmpty)},
        {"is_empty", runtime_intrinsic(rt, RK::FieldMapIsEmpty)},
        {"count", runtime_intrinsic(rt, RK::FieldMapCount)},
        {"get", runtime_intrinsic(rt, RK::FieldMapGet)},
        {"at", runtime_intrinsic(rt, RK::FieldMapAt)},
        {"insert", runtime_intrinsic(rt, RK::FieldMapInsert)},
    });
}

Runtime::Value build_shapes_module(Runtime::RuntimeContext& rt) {
    using RK = Runtime::RuntimeIntrinsicKind;
    return build_struct(rt, {
        {"intern_shape", runtime_intrinsic(rt, RK::InternShape)},
    });
}

Runtime::Value build_symbols_module(Runtime::RuntimeContext& rt) {
    using RK = Runtime::RuntimeIntrinsicKind;
    return build_struct(rt, {
        {"byte_len", runtime_intrinsic(rt, RK::SymbolByteLen)},
        {"byte_at", runtime_intrinsic(rt, RK::SymbolByteAt)},
        {"to_bytes", runtime_intrinsic(rt, RK::SymbolToBytes)},
        {"intern_bytes", runtime_intrinsic(rt, RK::SymbolInternBytes)},
    });
}

Runtime::Value build_intrinsics_module(Runtime::RuntimeContext& rt) {
    using IB = Runtime::IntBinKind;
    using IU = Runtime::IntUnaryKind;
    using FB = Runtime::FloatBinKind;
    using CK = Runtime::CastKind;
    using CM = Runtime::CmpKind;

    return build_struct(rt, {
        // Integer binary arithmetic -> bytes(width)
        {"add_int", make_binop_factory<Runtime::IntBinOp, read_int_width, IB::Add>(rt, "add_int")},
        {"sub_int", make_binop_factory<Runtime::IntBinOp, read_int_width, IB::Sub>(rt, "sub_int")},
        {"mul_int", make_binop_factory<Runtime::IntBinOp, read_int_width, IB::Mul>(rt, "mul_int")},
        {"div_int", make_signed_binop_factory<Runtime::IntBinOp, IB::SDiv, IB::UDiv>(rt, "div_int")},
        {"rem_int", make_signed_binop_factory<Runtime::IntBinOp, IB::SRem, IB::URem>(rt, "rem_int")},

        // Bitwise & shift -> bytes(width)
        {"bit_and", make_binop_factory<Runtime::IntBinOp, read_int_width, IB::BitAnd>(rt, "bit_and")},
        {"bit_or",  make_binop_factory<Runtime::IntBinOp, read_int_width, IB::BitOr>(rt, "bit_or")},
        {"bit_xor", make_binop_factory<Runtime::IntBinOp, read_int_width, IB::BitXor>(rt, "bit_xor")},
        {"bit_not", native_proto(rt, "capabilities.intrinsics.bit_not", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.intrinsics.bit_not");
            Runtime::IntUnaryOp op{IU::BitNot, read_int_width(args, "width", "bit_not"), args.symbol("src")};
            return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
        })},
        {"shl", make_binop_factory<Runtime::IntBinOp, read_int_width, IB::Shl>(rt, "shl")},
        {"shr", make_signed_binop_factory<Runtime::IntBinOp, IB::AShr, IB::LShr>(rt, "shr")},

        // Integer width conversions -> bytes(to_width)
        {"ext_int", native_proto(rt, "capabilities.intrinsics.ext_int", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.intrinsics.ext_int");
            uint8_t from_w = read_int_width(args, "from", "ext_int");
            uint8_t to_w = read_int_width(args, "to", "ext_int");
            if (from_w >= to_w) throw std::runtime_error("capabilities.intrinsics.ext_int: requires from < to");
            Runtime::CastOp op{args.flag("signed") ? CK::SExt : CK::ZExt, from_w, to_w, args.symbol("src")};
            return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
        })},
        {"trunc_int", native_proto(rt, "capabilities.intrinsics.trunc_int", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.intrinsics.trunc_int");
            uint8_t from_w = read_int_width(args, "from", "trunc_int");
            uint8_t to_w = read_int_width(args, "to", "trunc_int");
            if (from_w <= to_w) throw std::runtime_error("capabilities.intrinsics.trunc_int: requires from > to");
            Runtime::CastOp op{CK::Trunc, from_w, to_w, args.symbol("src")};
            return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
        })},

        // Float binary arithmetic -> bytes(width)
        {"add_float", make_binop_factory<Runtime::FloatBinOp, read_float_width, FB::Add>(rt, "add_float")},
        {"sub_float", make_binop_factory<Runtime::FloatBinOp, read_float_width, FB::Sub>(rt, "sub_float")},
        {"mul_float", make_binop_factory<Runtime::FloatBinOp, read_float_width, FB::Mul>(rt, "mul_float")},
        {"div_float", make_binop_factory<Runtime::FloatBinOp, read_float_width, FB::Div>(rt, "div_float")},

        // Float / integer conversions -> bytes(to_width)
        {"ext_float",   make_fixed_cast_factory<CK::FPExt, 4, 8>(rt, "ext_float")},
        {"trunc_float", make_fixed_cast_factory<CK::FPTrunc, 8, 4>(rt, "trunc_float")},
        {"int_to_float", native_proto(rt, "capabilities.intrinsics.int_to_float", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.intrinsics.int_to_float");
            uint8_t from_w = read_int_width(args, "from", "int_to_float");
            uint8_t to_w = read_float_width(args, "to", "int_to_float");
            Runtime::CastOp op{args.flag("signed") ? CK::SIToFP : CK::UIToFP, from_w, to_w, args.symbol("src")};
            return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
        })},
        {"float_to_int", native_proto(rt, "capabilities.intrinsics.float_to_int", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.intrinsics.float_to_int");
            uint8_t from_w = read_float_width(args, "from", "float_to_int");
            uint8_t to_w = read_int_width(args, "to", "float_to_int");
            Runtime::CastOp op{args.flag("signed") ? CK::FPToSI : CK::FPToUI, from_w, to_w, args.symbol("src")};
            return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
        })},

        // Comparisons -> bytes(1, 1) (0x01 / 0x00)
        {"eq_bytes", native_proto(rt, "capabilities.intrinsics.eq_bytes", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.intrinsics.eq_bytes");
            uint64_t w = args.u64("width");
            if (w == 0 || w > 255) {
                throw std::runtime_error("capabilities.intrinsics.eq_bytes: width must be in 1..255");
            }
            Runtime::CmpOp op{CM::EqBytes, static_cast<uint8_t>(w), args.symbol("lhs"), args.symbol("rhs")};
            return r.make_proto_desc(r.proto_descs.intern_intrinsic(op));
        })},
        {"lt_int",   make_signed_binop_factory<Runtime::CmpOp, CM::SLt, CM::ULt>(rt, "lt_int")},
        {"le_int",   make_signed_binop_factory<Runtime::CmpOp, CM::SLe, CM::ULe>(rt, "le_int")},
        {"eq_float", make_binop_factory<Runtime::CmpOp, read_float_width, CM::FEq>(rt, "eq_float")},
        {"lt_float", make_binop_factory<Runtime::CmpOp, read_float_width, CM::FLt>(rt, "lt_float")},
        {"le_float", make_binop_factory<Runtime::CmpOp, read_float_width, CM::FLe>(rt, "le_float")},

        // RawBytes indexing, slicing & concatenation (stageable IntrinsicProto)
        {"bytes_at", runtime_intrinsic(rt, Runtime::RuntimeIntrinsicKind::BytesAt)},
        {"bytes_slice", runtime_intrinsic(rt, Runtime::RuntimeIntrinsicKind::BytesSlice)},
        {"bytes_concat", runtime_intrinsic(rt, Runtime::RuntimeIntrinsicKind::BytesConcat)},
    });
}

Runtime::Value build_cli_module(Runtime::RuntimeContext& rt) {
    return build_struct(rt, {
        {"count", runtime_intrinsic(rt, Runtime::RuntimeIntrinsicKind::CliArgCount)},
        {"at", runtime_intrinsic(rt, Runtime::RuntimeIntrinsicKind::CliArgAt)},
    });
}

} // namespace reverSilly::Lang::Caps::CapabilitiesDetail
