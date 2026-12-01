#pragma once

#include "Ast.h"
#include "../utility/SymbolPool.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Ast {

// 1-based canonical IDs for Core built-in shapes, mirrored in compiler/runtime/Shape.cpp
// (ShapeArena::bootstrap) and compiler/analysis/static_analysis.dl.
enum BuiltinShapeId : int32_t {
    SH_UNIT      = 1,
    SH_RAW1      = 2,
    SH_RAW2      = 3,
    SH_RAW4      = 4,
    SH_RAW8      = 5,
    SH_SYMBOL    = 6,
    SH_POINTER   = 7,
    SH_PROTOTYPE = 8,
    SH_HANDLE    = 9,
};

// Unified compile-time AstShape interner (dense 1-based ShapeId <-> AstShape).
// Pre-registers Core built-in shapes (SH_UNIT..SH_HANDLE) with the exact layouts from
// ShapeArena::bootstrap so ShapeVal literals and builtin type rules always deduplicate
// to the same ShapeId. Field order is canonicalized by (offset, name) when computing keys.
class ShapeInterner {
public:
    ShapeInterner() {
        shapes_.emplace_back(); // index 0 unused (ShapeId is 1-based)
        bootstrap();
    }

    int32_t intern(const AstShape& shape) {
        std::string key = make_key(shape);
        if (auto it = id_by_key_.find(key); it != id_by_key_.end()) {
            return it->second;
        }
        int32_t id = static_cast<int32_t>(shapes_.size());
        shapes_.push_back(shape);
        id_by_key_.emplace(std::move(key), id);
        return id;
    }

    const AstShape* layout(int32_t id) const noexcept {
        if (id <= 0 || static_cast<size_t>(id) >= shapes_.size()) return nullptr;
        return &shapes_[static_cast<size_t>(id)];
    }

    // Number of interned shapes (excluding sentinel slot 0).
    size_t size() const noexcept { return shapes_.size() > 0 ? shapes_.size() - 1 : 0; }
    const std::vector<AstShape>& all() const noexcept { return shapes_; }

private:
    static uint64_t align_up(uint64_t v, uint64_t a) noexcept {
        if (a <= 1) return v;
        return (v + a - 1) & ~(a - 1);
    }

    static AstShape make_struct_auto(
        std::initializer_list<std::tuple<const char*, AstShape, uint8_t>> specs) {
        AstShape out;
        uint64_t max_align = 1;
        uint64_t offset = 0;
        out.fields.reserve(specs.size());
        for (const auto& [fname, fshape, fmut] : specs) {
            uint64_t fa = std::max<uint64_t>(1, fshape.align);
            max_align = std::max(max_align, fa);
            offset = align_up(offset, fa);
            out.fields.push_back(AstField{fname, offset, fshape, fmut});
            offset += fshape.size;
        }
        out.size = align_up(offset, max_align);
        out.align = max_align;
        return out;
    }

    void bootstrap() {
        AstShape unit{0, 1, {}};
        AstShape raw1{1, 1, {}};
        AstShape raw2{2, 2, {}};
        AstShape raw4{4, 4, {}};
        AstShape raw8{8, 8, {}};

        AstShape sym = make_struct_auto({
            {"__raw", raw4, 0},
            {"__sym_tag", unit, 0},
        });
        AstShape ptr = make_struct_auto({
            {"addr", raw8, 0},
            {"shape_ptr", raw8, 0},
            {"mutability", raw1, 0},
            {"__ptr_tag", unit, 0},
        });
        AstShape proto = make_struct_auto({
            {"__raw", raw8, 0},
            {"__proto_tag", unit, 0},
        });
        AstShape handle = make_struct_auto({
            {"__raw", raw8, 0},
            {"__handle_tag", unit, 0},
        });

        // Must match BuiltinShapeId (1..9) in exact order.
        (void)intern(unit);   // SH_UNIT      = 1
        (void)intern(raw1);   // SH_RAW1      = 2
        (void)intern(raw2);   // SH_RAW2      = 3
        (void)intern(raw4);   // SH_RAW4      = 4
        (void)intern(raw8);   // SH_RAW8      = 5
        (void)intern(sym);    // SH_SYMBOL    = 6
        (void)intern(ptr);    // SH_POINTER   = 7
        (void)intern(proto);  // SH_PROTOTYPE = 8
        (void)intern(handle); // SH_HANDLE    = 9
    }

    std::string make_key(const AstShape& s) {
        std::string key = "S:" + std::to_string(s.size) + ":" + std::to_string(s.align) + ":";
        if (s.fields.empty()) return key;

        struct NormField {
            uint64_t offset;
            std::string_view name;
            uint8_t mutability;
            int32_t sub_id;
        };
        std::vector<NormField> norm;
        norm.reserve(s.fields.size());
        for (const auto& f : s.fields) {
            norm.push_back(NormField{f.offset, f.name, f.mutability, intern(f.shape)});
        }
        std::sort(norm.begin(), norm.end(), [](const NormField& a, const NormField& b) {
            if (a.offset != b.offset) return a.offset < b.offset;
            return a.name < b.name;
        });

        for (const auto& f : norm) {
            key += std::to_string(f.name.size());
            key.push_back(':');
            key.append(f.name.data(), f.name.size());
            key.push_back('@');
            key += std::to_string(f.offset);
            key.push_back(':');
            key += std::to_string(f.mutability);
            key.push_back('=');
            key += std::to_string(f.sub_id);
            key.push_back(',');
        }
        return key;
    }

    std::vector<AstShape> shapes_;
    std::unordered_map<std::string, int32_t> id_by_key_;
};

// Canonical collision-free key for AstIntrinsicSpec, shared by StaticAnalysis and LlvmBackend.
inline std::string intrinsic_spec_key(const AstIntrinsicSpec& spec, Utility::SymbolPool& symbols) {
    return std::visit(
        [&](const auto& op) -> std::string {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, AstIntBinOp>) {
                return "IB:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":" +
                       std::to_string(symbols.intern(op.lhs)) + ":" + std::to_string(symbols.intern(op.rhs));
            } else if constexpr (std::is_same_v<T, AstIntUnaryOp>) {
                return "IU:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":" +
                       std::to_string(symbols.intern(op.src));
            } else if constexpr (std::is_same_v<T, AstFloatBinOp>) {
                return "FB:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":" +
                       std::to_string(symbols.intern(op.lhs)) + ":" + std::to_string(symbols.intern(op.rhs));
            } else if constexpr (std::is_same_v<T, AstCastOp>) {
                return "CA:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" +
                       std::to_string(op.from_width) + ":" + std::to_string(op.to_width) + ":" +
                       std::to_string(symbols.intern(op.src));
            } else if constexpr (std::is_same_v<T, AstCmpOp>) {
                return "CM:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":" +
                       std::to_string(symbols.intern(op.lhs)) + ":" + std::to_string(symbols.intern(op.rhs));
            } else if constexpr (std::is_same_v<T, AstRuntimeOp>) {
                return "RT:" + std::to_string(static_cast<uint8_t>(op.op));
            }
        },
        spec);
}

// Canonical collision-free key for AstValue, parameterized by how AstProtoVal bodies are identified
// (e.g. pointer identity in StaticAnalysis vs. structural AST hash in LlvmBackend).
template <typename ProtoIdFn, typename StructFieldIdFn>
inline std::string ast_value_key(
    const AstValue& av,
    Utility::SymbolPool& symbols,
    ShapeInterner& shapes,
    ProtoIdFn&& proto_id_fn,
    StructFieldIdFn&& struct_field_id_fn) {
    return std::visit(
        [&](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, RawBytes>) {
                std::string k = "R:" + std::to_string(v.align) + ":" + std::to_string(v.bytes.size()) + ":";
                k.append(reinterpret_cast<const char*>(v.bytes.data()), v.bytes.size());
                return k;
            } else if constexpr (std::is_same_v<T, SymbolVal>) {
                return "S:" + std::to_string(symbols.intern(v.name));
            } else if constexpr (std::is_same_v<T, ShapeVal>) {
                return "H:" + std::to_string(shapes.intern(v.shape));
            } else if constexpr (std::is_same_v<T, AstProtoVal>) {
                return "P:" + std::to_string(proto_id_fn(v.ast));
            } else if constexpr (std::is_same_v<T, IntrinsicVal>) {
                return "I:" + intrinsic_spec_key(v.spec, symbols);
            } else if constexpr (std::is_same_v<T, FfiExternVal>) {
                return "E:" + std::to_string(symbols.intern(v.lib_name)) + ":" +
                       std::to_string(symbols.intern(v.symbol_name)) + ":" +
                       std::to_string(symbols.intern(v.cc)) + ":" +
                       std::to_string(shapes.intern(v.args)) + ":" +
                       std::to_string(shapes.intern(v.ret));
            } else if constexpr (std::is_same_v<T, FfiBindPtrVal>) {
                return "B:" + std::to_string(symbols.intern(v.fn_slot)) + ":" +
                       std::to_string(symbols.intern(v.cc)) + ":" +
                       std::to_string(shapes.intern(v.args)) + ":" +
                       std::to_string(shapes.intern(v.ret));
            } else if constexpr (std::is_same_v<T, StructVal>) {
                std::string k = "T:" + std::to_string(v.size) + ":" + std::to_string(v.align) + ":" +
                                std::to_string(v.fields.size()) + ":";
                for (const auto& f : v.fields) {
                    k += std::to_string(symbols.intern(f.name)) + "@" + std::to_string(f.offset) + ":" +
                         std::to_string(f.mutability) + "=" + std::to_string(struct_field_id_fn(f.value)) + ",";
                }
                return k;
            }
        },
        av.data);
}

} // namespace reverSilly::Lang::Ast
