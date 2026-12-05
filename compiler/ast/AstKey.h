#pragma once

#include "Ast.h"
#include "../utility/Overloaded.h"
#include "../utility/SymbolHash.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace reverSilly::Lang::Ast {

// Canonical collision-free key for AstIntrinsicSpec, shared by Analysis and Backend.
inline std::string intrinsic_spec_key(const AstIntrinsicSpec& spec) {
    auto bin_key = [](const char* tag, auto op_enum, uint8_t width, std::string_view lhs, std::string_view rhs) {
        return std::string(tag) + ":" + std::to_string(static_cast<uint8_t>(op_enum)) + ":" +
               std::to_string(width) + ":" + std::to_string(Utility::hash_symbol(lhs)) + ":" +
               std::to_string(Utility::hash_symbol(rhs));
    };
    return std::visit(
        Utility::Overloaded{
            [&](const AstIntBinOp& op)   { return bin_key("IB", op.op, op.width, op.lhs, op.rhs); },
            [&](const AstFloatBinOp& op) { return bin_key("FB", op.op, op.width, op.lhs, op.rhs); },
            [&](const AstCmpOp& op)      { return bin_key("CM", op.op, op.width, op.lhs, op.rhs); },
            [&](const AstIntUnaryOp& op) {
                return "IU:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":" +
                       std::to_string(Utility::hash_symbol(op.src));
            },
            [&](const AstCastOp& op) {
                return "CA:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" +
                       std::to_string(op.from_width) + ":" + std::to_string(op.to_width) + ":" +
                       std::to_string(Utility::hash_symbol(op.src));
            },
            [&](const AstRuntimeOp& op) {
                return "RT:" + std::to_string(static_cast<uint8_t>(op.op));
            },
        },
        spec);
}

// Canonical collision-free key for AstValue, parameterized by how shapes, AstProtoVal bodies,
// and StructVal children are keyed.
template <typename ShapeKeyFn, typename ProtoIdFn, typename StructFieldIdFn>
inline std::string ast_value_key(
    const AstValue& av,
    ShapeKeyFn&& shape_key_fn,
    ProtoIdFn&& proto_id_fn,
    StructFieldIdFn&& struct_field_id_fn) {
    return std::visit(
        Utility::Overloaded{
            [&](const RawBytes& v) -> std::string {
                std::string k = "R:" + std::to_string(v.align) + ":" + std::to_string(v.bytes.size()) + ":";
                k.append(reinterpret_cast<const char*>(v.bytes.data()), v.bytes.size());
                return k;
            },
            [&](const SymbolVal& v) -> std::string {
                return "S:" + std::to_string(Utility::hash_symbol(v.name));
            },
            [&](const ShapeVal& v) -> std::string {
                return "H:" + shape_key_fn(v.shape);
            },
            [&](const AstProtoVal& v) -> std::string {
                return "P:" + std::to_string(proto_id_fn(v.ast));
            },
            [&](const IntrinsicVal& v) -> std::string {
                return "I:" + intrinsic_spec_key(v.spec);
            },
            [&](const FfiExternVal& v) -> std::string {
                return "E:" + std::to_string(Utility::hash_symbol(v.lib_name)) + ":" +
                       std::to_string(Utility::hash_symbol(v.symbol_name)) + ":" +
                       std::to_string(Utility::hash_symbol(v.cc)) + ":" +
                       shape_key_fn(v.args) + ":" + shape_key_fn(v.ret);
            },
            [&](const FfiBindPtrVal& v) -> std::string {
                return "B:" + std::to_string(Utility::hash_symbol(v.fn_slot)) + ":" +
                       std::to_string(Utility::hash_symbol(v.cc)) + ":" +
                       shape_key_fn(v.args) + ":" + shape_key_fn(v.ret);
            },
            [&](const StructVal& v) -> std::string {
                std::string k = "T:" + std::to_string(v.size) + ":" + std::to_string(v.align) + ":" +
                                std::to_string(v.fields.size()) + ":";
                for (const auto& f : v.fields) {
                    k += std::to_string(Utility::hash_symbol(f.name)) + "@" + std::to_string(f.offset) + ":" +
                         std::to_string(f.mutability) + "=" + std::to_string(struct_field_id_fn(f.value)) + ",";
                }
                return k;
            },
        },
        av.data);
}

} // namespace reverSilly::Lang::Ast
