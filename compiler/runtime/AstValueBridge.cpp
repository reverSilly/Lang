#include "AstValueBridge.h"
#include "../utility/Overloaded.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Runtime {

namespace {

Ast::AstIntrinsicSpec reify_intrinsic(const RuntimeContext& rt, const IntrinsicSpec& spec) {
    return std::visit(Utility::Overloaded{
        [&](const IntBinOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstIntBinOp{
                op.op, op.width, std::string(rt.symbols.name(op.lhs)), std::string(rt.symbols.name(op.rhs))};
        },
        [&](const IntUnaryOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstIntUnaryOp{op.op, op.width, std::string(rt.symbols.name(op.src))};
        },
        [&](const FloatBinOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstFloatBinOp{
                op.op, op.width, std::string(rt.symbols.name(op.lhs)), std::string(rt.symbols.name(op.rhs))};
        },
        [&](const CastOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstCastOp{op.op, op.from_width, op.to_width, std::string(rt.symbols.name(op.src))};
        },
        [&](const CmpOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstCmpOp{
                op.op, op.width, std::string(rt.symbols.name(op.lhs)), std::string(rt.symbols.name(op.rhs))};
        },
        [&](const RuntimeOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstRuntimeOp{op.op};
        },
    }, spec);
}

IntrinsicSpec intern_intrinsic(RuntimeContext& rt, const Ast::AstIntrinsicSpec& spec) {
    return std::visit(Utility::Overloaded{
        [&](const Ast::AstIntBinOp& op) -> IntrinsicSpec {
            return IntBinOp{op.op, op.width, rt.symbols.intern(op.lhs), rt.symbols.intern(op.rhs)};
        },
        [&](const Ast::AstIntUnaryOp& op) -> IntrinsicSpec {
            return IntUnaryOp{op.op, op.width, rt.symbols.intern(op.src)};
        },
        [&](const Ast::AstFloatBinOp& op) -> IntrinsicSpec {
            return FloatBinOp{op.op, op.width, rt.symbols.intern(op.lhs), rt.symbols.intern(op.rhs)};
        },
        [&](const Ast::AstCastOp& op) -> IntrinsicSpec {
            return CastOp{op.op, op.from_width, op.to_width, rt.symbols.intern(op.src)};
        },
        [&](const Ast::AstCmpOp& op) -> IntrinsicSpec {
            return CmpOp{op.op, op.width, rt.symbols.intern(op.lhs), rt.symbols.intern(op.rhs)};
        },
        [&](const Ast::AstRuntimeOp& op) -> IntrinsicSpec {
            return RuntimeOp{op.op};
        },
    }, spec);
}

} // namespace

Ast::AstShape reify_shape(const Utility::SymbolPool& symbols, const ShapeLayout* sl) {
    if (!sl) {
        throw std::runtime_error("reify_shape: null ShapeLayout");
    }
    Ast::AstShape out;
    out.size = sl->size;
    out.align = sl->align;
    if (!sl->is_leaf()) {
        const FieldEntry* arr = sl->fields.entries_begin();
        out.fields.reserve(sl->fields.count);
        for (uint32_t i = 0; i < sl->fields.count; ++i) {
            const auto* sub = reinterpret_cast<const ShapeLayout*>(arr[i].sub_shape_addr());
            out.fields.push_back(Ast::AstField{
                arr[i].sym == 0 ? std::string{} : std::string(symbols.name(arr[i].sym)),
                arr[i].offset(),
                reify_shape(symbols, sub),
                arr[i].mutability(),
            });
        }
    }
    return out;
}

uint64_t intern_ast_shape(Utility::SymbolPool& symbols, ShapeArena& shapes, const Ast::AstShape& s) {
    const uint64_t align = s.align ? s.align : 1;
    if (s.fields.empty()) {
        return shapes.intern_leaf(s.size, align);
    }
    std::vector<const Ast::AstField*> ordered;
    ordered.reserve(s.fields.size());
    for (const auto& f : s.fields) ordered.push_back(&f);
    std::sort(ordered.begin(), ordered.end(), [](const Ast::AstField* a, const Ast::AstField* b) {
        if (a->offset != b->offset) return a->offset < b->offset;
        return a->name < b->name;
    });

    std::vector<FieldEntry> entries;
    entries.reserve(ordered.size());
    for (const Ast::AstField* f : ordered) {
        FieldEntry fe{};
        fe.sym = f->name.empty() ? 0ULL : symbols.intern(f->name);
        fe.state = static_cast<uint8_t>(SlotState::Live);
        fe.rel_ptr = PointerLayout{f->offset, intern_ast_shape(symbols, shapes, f->shape), f->mutability};
        entries.push_back(fe);
    }
    return shapes.intern_struct(entries, s.size, align);
}

Ast::AstValue reify_ast_value(const RuntimeContext& rt, const Value& val) {
    if (val.shape_addr == rt.shapes.symbol_shape) {
        auto id = rt.as<SymbolId>(val);
        try {
            return Ast::AstValue{Ast::SymbolVal{std::string(rt.symbols.name(id))}};
        } catch (const std::out_of_range& ex) {
            throw std::runtime_error(ex.what());
        }
    }
    if (val.shape_addr == rt.shapes.field_map_shape || val.shape_addr == rt.shapes.field_entry_shape) {
        throw std::runtime_error("ast.value: runtime FieldMap/FieldEntry cannot be embedded");
    }
    if (val.shape_addr == rt.shapes.shape_meta) {
        throw std::runtime_error(
            "ast.value: dereferenced ShapeLayout cannot be embedded; pass Pointer(Shape) instead");
    }
    if (val.shape_addr == rt.shapes.pointer_shape) {
        auto p = rt.as<PointerLayout>(val);
        if (p.mutability == 0 && rt.shapes.is_valid_shape_ptr(p)) {
            const auto* sl = reinterpret_cast<const ShapeLayout*>(p.addr);
            return Ast::AstValue{Ast::ShapeVal{reify_shape(rt.symbols, sl)}};
        }
        throw std::runtime_error(
            "ast.value: Pointer is runtime-bound and cannot be embedded in standalone Ast");
    }
    if (val.shape_addr == rt.shapes.handle_shape) {
        throw std::runtime_error(
            "ast.value: Handle is runtime-bound and cannot be embedded in standalone Ast");
    }
    if (val.shape_addr == rt.shapes.prototype_shape) {
        const PrototypeObject* obj = rt.prototypes.get(rt.as<uint64_t>(val));
        return std::visit(Utility::Overloaded{
            [&](const AstProto& p) -> Ast::AstValue {
                return Ast::AstValue{Ast::AstProtoVal{p.ast}};
            },
            [&](const IntrinsicProto& p) -> Ast::AstValue {
                return Ast::AstValue{Ast::IntrinsicVal{reify_intrinsic(rt, p.spec)}};
            },
            [&](const FfiProto& p) -> Ast::AstValue {
                const auto* args_s = reinterpret_cast<const ShapeLayout*>(p.binding.args_shape_addr);
                const auto* ret_s = reinterpret_cast<const ShapeLayout*>(p.binding.ret_shape_addr);
                return Ast::AstValue{Ast::FfiExternVal{
                    p.binding.lib_name,
                    p.binding.symbol_name,
                    reify_shape(rt.symbols, args_s),
                    reify_shape(rt.symbols, ret_s),
                    std::string(rt.symbols.name(p.binding.cc)),
                }};
            },
            [&](const FfiBindPtrProto& p) -> Ast::AstValue {
                const auto* args_s = reinterpret_cast<const ShapeLayout*>(p.spec.args_shape_addr);
                const auto* ret_s = reinterpret_cast<const ShapeLayout*>(p.spec.ret_shape_addr);
                return Ast::AstValue{Ast::FfiBindPtrVal{
                    std::string(rt.symbols.name(p.spec.fn_slot)),
                    reify_shape(rt.symbols, args_s),
                    reify_shape(rt.symbols, ret_s),
                    std::string(rt.symbols.name(p.spec.cc)),
                }};
            },
            [&](const NativeProto& p) -> Ast::AstValue {
                throw std::runtime_error(
                    "ast.value: NativeProto '" + p.extern_name +
                    "' is runtime-bound and cannot be embedded in standalone Ast");
            },
        }, obj->payload);
    }

    const ShapeLayout* sl = val.shape();
    if (!sl) {
        throw std::runtime_error("ast.value: value has null Shape");
    }
    if (sl->is_leaf()) {
        auto raw = rt.bytes(val);
        return Ast::AstValue{Ast::RawBytes{sl->align, std::vector<uint8_t>(raw.begin(), raw.end())}};
    }

    Ast::StructVal st;
    st.size = sl->size;
    st.align = sl->align;
    const FieldEntry* arr = sl->fields.entries_begin();
    st.fields.reserve(sl->fields.count);
    for (uint32_t i = 0; i < sl->fields.count; ++i) {
        const auto* sub = reinterpret_cast<const ShapeLayout*>(arr[i].sub_shape_addr());
        Value fv{arr[i].sub_shape_addr(), (sub && sub->size > 0) ? (val.ptr + arr[i].offset()) : nullptr};
        st.fields.push_back(Ast::AstStructField{
            arr[i].sym == 0 ? std::string{} : std::string(rt.symbols.name(arr[i].sym)),
            arr[i].offset(),
            reify_ast_value(rt, fv),
            arr[i].mutability(),
        });
    }
    return Ast::AstValue{std::move(st)};
}

namespace {

void preload_ffi_in_expr(
    RuntimeContext& rt,
    const Ast::Expr* expr,
    std::unordered_set<const Ast::Expr*>& seen_exprs,
    FfiExternPreloadMap& out);

void preload_ffi_in_value(
    RuntimeContext& rt,
    const Ast::AstValue& av,
    std::unordered_set<const Ast::Expr*>& seen_exprs,
    FfiExternPreloadMap& out) {
    if (const auto* fv = std::get_if<Ast::FfiExternVal>(&av.data)) {
        if (out.contains(fv)) return;
        FfiBinding b{
            fv->lib_name,
            fv->symbol_name,
            intern_ast_shape(rt, fv->args),
            intern_ast_shape(rt, fv->ret),
            rt.symbols.intern(fv->cc),
        };
        NativeFn fn = rt.ffi_cache.materialize_extern(rt, b);
        std::string label = b.lib_name.empty()
            ? ("ffi:" + b.symbol_name)
            : ("ffi:" + b.lib_name + ":" + b.symbol_name);
        uint64_t proto_addr = rt.prototypes.create_native(std::move(label), std::move(fn));
        out.emplace(fv, proto_addr);
    } else if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
        preload_ffi_in_expr(rt, ap->ast.get(), seen_exprs, out);
    } else if (const auto* st = std::get_if<Ast::StructVal>(&av.data)) {
        for (const auto& f : st->fields) {
            preload_ffi_in_value(rt, f.value, seen_exprs, out);
        }
    }
}

void preload_ffi_in_expr(
    RuntimeContext& rt,
    const Ast::Expr* expr,
    std::unordered_set<const Ast::Expr*>& seen_exprs,
    FfiExternPreloadMap& out) {
    if (!expr || !seen_exprs.insert(expr).second) return;
    if (const auto* ve = std::get_if<Ast::ValueExpr>(&expr->node)) {
        preload_ffi_in_value(rt, ve->value, seen_exprs, out);
    } else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&expr->node)) {
        for (const auto& item : seq->items) {
            preload_ffi_in_expr(rt, item.get(), seen_exprs, out);
        }
    } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
        for (const auto& arg : b->args) {
            preload_ffi_in_expr(rt, arg.get(), seen_exprs, out);
        }
    }
}

} // namespace

void preload_ffi_externs(RuntimeContext& rt, const Ast::ExprPtr& root, FfiExternPreloadMap& out) {
    std::unordered_set<const Ast::Expr*> seen_exprs;
    preload_ffi_in_expr(rt, root.get(), seen_exprs, out);
}

Value intern_ast_value(
    RuntimeContext& rt,
    const Ast::AstValue& av,
    const FfiExternPreloadMap* preloaded_ffi) {
    return std::visit(Utility::Overloaded{
        [&](const Ast::RawBytes& rb) -> Value {
            uint64_t sh = rt.shapes.intern_leaf(rb.bytes.size(), rb.align);
            return rt.push(sh, rb.bytes);
        },
        [&](const Ast::SymbolVal& sv) -> Value {
            return rt.make_symbol(rt.symbols.intern(sv.name));
        },
        [&](const Ast::ShapeVal& sv) -> Value {
            uint64_t addr = intern_ast_shape(rt, sv.shape);
            return rt.make_pointer(PointerLayout{addr, rt.shapes.shape_meta, 0});
        },
        [&](const Ast::AstProtoVal& pv) -> Value {
            return rt.make_proto(rt.prototypes.create_ast(pv.ast));
        },
        [&](const Ast::IntrinsicVal& iv) -> Value {
            return rt.make_proto(rt.prototypes.create_intrinsic(intern_intrinsic(rt, iv.spec)));
        },
        [&](const Ast::FfiExternVal& fv) -> Value {
            if (preloaded_ffi) {
                if (auto it = preloaded_ffi->find(&fv); it != preloaded_ffi->end()) {
                    return rt.make_proto(it->second);
                }
            }
            FfiBinding b{
                fv.lib_name,
                fv.symbol_name,
                intern_ast_shape(rt, fv.args),
                intern_ast_shape(rt, fv.ret),
                rt.symbols.intern(fv.cc),
            };
            return rt.make_proto(rt.prototypes.create_ffi_extern(std::move(b)));
        },
        [&](const Ast::FfiBindPtrVal& bv) -> Value {
            FfiBindPtrSpec spec{
                rt.symbols.intern(bv.fn_slot),
                intern_ast_shape(rt, bv.args),
                intern_ast_shape(rt, bv.ret),
                rt.symbols.intern(bv.cc),
            };
            return rt.make_proto(rt.prototypes.create_ffi_bind_ptr(spec));
        },
        [&](const Ast::StructVal& st) -> Value {
            uint8_t* const m = rt.mark();
            std::vector<uint8_t> buf(st.size, 0);
            std::vector<FieldEntry> entries;
            entries.reserve(st.fields.size());
            for (const auto& f : st.fields) {
                Value fv = intern_ast_value(rt, f.value, preloaded_ffi);
                auto fb = rt.bytes(fv);
                if (!fb.empty()) {
                    std::memcpy(buf.data() + f.offset, fb.data(), fb.size());
                }
                FieldEntry fe{};
                fe.sym = rt.symbols.intern(f.name);
                fe.state = static_cast<uint8_t>(SlotState::Live);
                fe.rel_ptr = PointerLayout{f.offset, fv.shape_addr, f.mutability};
                entries.push_back(fe);
                rt.reset(m);
            }
            uint64_t sh = rt.shapes.intern_struct(entries, st.size, st.align);
            return rt.push(sh, buf);
        },
    }, av.data);
}

} // namespace reverSilly::Lang::Runtime
