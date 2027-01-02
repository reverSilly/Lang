#include "AotBridge.h"

#include "../runtime/CliArgs.h"
#include "../runtime/PureOps.h"
#include "../runtime/Runtime.h"
#include "../utility/Overloaded.h"

#include <ffi.h>

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

using namespace reverSilly::Lang;
using namespace reverSilly::Lang::Runtime;

static_assert(
    sizeof(Value) == 16 && offsetof(Value, shape_addr) == 0 && offsetof(Value, ptr) == 8,
    "ProtoClosureCif expects Runtime::Value = { uint64_t shape_addr; uint8_t* ptr; }");

struct ProtoClosureEntry {
    ffi_closure* closure = nullptr;
    uint64_t proto_addr = 0;
    bool returns_proto = false;
};

struct LangRtCtx {
    RuntimeContext rt;
    // Address-stable storage for libffi closures backing dynamic FFI ProtoDesc variants.
    std::deque<ProtoClosureEntry> proto_closures;
    std::unordered_map<uint64_t, uint64_t> inner_closure_cache;

    LangRtCtx(size_t frame_bytes, size_t scratch_bytes) : rt(frame_bytes, scratch_bytes) {}
    ~LangRtCtx() {
        for (const ProtoClosureEntry& entry : proto_closures) {
            if (entry.closure) ffi_closure_free(entry.closure);
        }
    }
    LangRtCtx(const LangRtCtx&) = delete;
    LangRtCtx& operator=(const LangRtCtx&) = delete;
};

namespace {

[[noreturn]] void fatal_error(const std::string& msg) {
    std::cerr << "lang aot runtime error: " << msg << "\n";
    std::cerr.flush();
    std::_Exit(1);
}

template <typename Fn>
auto aot_try(Fn&& fn) -> decltype(fn()) {
    try {
        return fn();
    } catch (const std::exception& ex) {
        fatal_error(ex.what());
    }
}

template <typename T>
T unbox(LangRtCtx* ctx, Value v, uint64_t expected_shape, const char* msg) {
    if (v.shape_addr != expected_shape) {
        fatal_error(std::string(msg) + " (got " + ctx->rt.describe_shape(v.shape_addr) + ")");
    }
    return aot_try([&] { return ctx->rt.as<T>(v); });
}

uint64_t unbox_shape_addr(LangRtCtx* ctx, Value v, const char* fn_name) {
    const auto sp = unbox<PointerLayout>(ctx, v, ctx->rt.shapes.pointer_shape, fn_name);
    if (!ctx->rt.shapes.is_valid_shape_ptr(sp)) {
        fatal_error(std::string(fn_name) + ": expected valid Pointer(Shape)");
    }
    return sp.addr;
}

template <typename BodyFn>
Value run_aot_block(
    LangRtCtx* ctx,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const Value* seed_vals,
    const uint8_t* seed_muts,
    uint8_t* dst_ptr,
    BodyFn&& body) {
    return aot_try([&] {
        BlockScope scope(ctx->rt);
        for (uint32_t i = 0; i < seed_count; ++i) {
            scope.bind_seed(seed_syms[i], seed_vals[i], seed_muts[i] != 0);
        }
        EvalOutcome out = body();
        return scope.finish(out.is_break, out.value, dst_ptr);
    });
}

} // namespace

extern "C" {

LangRtCtx* lang_rt_ctx_create_with_stacks(
    int argc, const char* const* argv, uint64_t frame_bytes, uint64_t scratch_bytes) {
    const size_t fb = frame_bytes ? static_cast<size_t>(frame_bytes) : Utility::VirtualStack::kDefaultReserveBytes;
    const size_t sb = scratch_bytes ? static_cast<size_t>(scratch_bytes) : Utility::VirtualStack::kDefaultReserveBytes;
    auto ctx = aot_try([&] { return std::make_unique<LangRtCtx>(fb, sb); });
    if (argc > 0 && argv != nullptr) {
        aot_try([&] { install_cli_args(ctx->rt, argc, argv, 0); return 0; });
    }
    return ctx.release();
}

void lang_rt_ctx_destroy(LangRtCtx* ctx) {
    delete ctx;
}

int lang_rt_extract_exit_code(LangRtCtx* ctx, Value val) {
    return ctx ? ctx->rt.extract_exit_code(val) : 0;
}

[[noreturn]] void lang_rt_trap(const char* msg) {
    fatal_error(msg ? msg : "runtime trap");
}

uint8_t* lang_rt_scratch_mark(LangRtCtx* ctx) { return ctx->rt.scratch().mark(); }
uint8_t* lang_rt_scratch_alloc(LangRtCtx* ctx, uint64_t size, uint64_t align) {
    return aot_try([&] { return ctx->rt.scratch().alloc(size, align); });
}
uint8_t* lang_rt_scratch_push(LangRtCtx* ctx, const void* src, uint64_t size, uint64_t align) {
    return aot_try([&] { return ctx->rt.scratch().push(src, size, align); });
}
void lang_rt_scratch_reset(LangRtCtx* ctx, uint8_t* mark) { ctx->rt.scratch().reset(mark); }

Value lang_rt_scratch_commit(LangRtCtx* ctx, uint8_t* mark, Value keep) {
    return aot_try([&] { return ctx->rt.commit(mark, keep); });
}

uint8_t* lang_rt_frame_stack_mark(LangRtCtx* ctx) {
    return ctx->rt.active_coro->frame_stack.mark();
}

uint8_t* lang_rt_push_static_frame(
    LangRtCtx* ctx, uint64_t body_size, uint64_t align, const ShapeLayout* open_shape) {
    return aot_try([&] {
        return ctx->rt.active_coro->push_static_frame(body_size, align, open_shape);
    });
}

void lang_rt_pop_frame(LangRtCtx* ctx) {
    aot_try([&] {
        ctx->rt.active_coro->pop_frame();
        return 0;
    });
}

Value lang_rt_register_live_slot(LangRtCtx* ctx, Value placed_val, uint8_t is_mut) {
    return aot_try([&] {
        PointerLayout slot_ptr = ctx->rt.current_frame()->register_live_slot(
            placed_val.ptr, placed_val.shape_addr, is_mut != 0);
        return ctx->rt.make_pointer(slot_ptr);
    });
}

Value lang_rt_finish_frame_break(LangRtCtx* ctx, Value break_val, uint8_t* dst_ptr) {
    return aot_try([&] {
        return ctx->rt.active_coro->finish_frame_break(break_val, dst_ptr);
    });
}

Value lang_rt_finish_static_frame_close(
    LangRtCtx* ctx,
    const ShapeLayout* closed_shape,
    uint32_t field_count,
    const uint64_t* src_offsets,
    uint8_t* dst_ptr) {
    return aot_try([&] {
        std::span<const uint64_t> offs(src_offsets, field_count);
        return ctx->rt.active_coro->finish_static_frame_close(closed_shape, offs, dst_ptr);
    });
}

void lang_rt_register_static_shape(LangRtCtx* ctx, const ShapeLayout* layout) {
    if (ctx && layout) {
        ctx->rt.shapes.register_static_shape(layout);
    }
}

uint64_t lang_rt_intern_sym(LangRtCtx* ctx, const char* name, uint64_t len) {
    return ctx->rt.symbols.intern(std::string_view(name ? name : "", static_cast<size_t>(len)));
}

uint64_t lang_rt_register_aot_proto_desc(LangRtCtx* ctx, const char* name, LangAotProtoFn fn) {
    if (!fn) {
        fatal_error("lang_rt_register_aot_proto_desc: null function pointer");
    }
    return aot_try([&] {
        std::string label = name ? std::string(name) : std::string("aot_proto");
        return ctx->rt.proto_descs.intern_aot_fn(std::move(label), reinterpret_cast<void*>(fn));
    });
}

uint64_t lang_rt_make_ffi_extern_desc(
    LangRtCtx* ctx,
    const char* lib_name,
    uint64_t lib_len,
    const char* sym_name,
    uint64_t sym_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len) {
    return aot_try([&] {
        FfiBinding b{
            std::string(lib_name ? lib_name : "", static_cast<size_t>(lib_len)),
            std::string(sym_name ? sym_name : "", static_cast<size_t>(sym_len)),
            args_shape,
            ret_shape,
            ctx->rt.symbols.intern(std::string_view(cc ? cc : "", static_cast<size_t>(cc_len))),
        };
        return ctx->rt.proto_descs.intern_ffi_extern(std::move(b));
    });
}

uint64_t lang_rt_make_ffi_bind_ptr_desc(
    LangRtCtx* ctx,
    const char* fn_slot,
    uint64_t fn_slot_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len) {
    return aot_try([&] {
        FfiBindPtrSpec spec{
            ctx->rt.symbols.intern(std::string_view(fn_slot ? fn_slot : "", static_cast<size_t>(fn_slot_len))),
            args_shape,
            ret_shape,
            ctx->rt.symbols.intern(std::string_view(cc ? cc : "", static_cast<size_t>(cc_len))),
        };
        return ctx->rt.proto_descs.intern_ffi_bind_ptr(spec);
    });
}

void lang_rt_field_map_insert(
    LangRtCtx* ctx, const void* fm, uint64_t sym, const void* rel_ptr, void* out_fm) {
    FieldMapInline base{};
    PointerLayout rel{};
    std::memcpy(&base, fm, sizeof(FieldMapInline));
    std::memcpy(&rel, rel_ptr, sizeof(PointerLayout));
    FieldMapInline next = ctx->rt.shapes.field_maps.insert(base, sym, rel);
    std::memcpy(out_fm, &next, sizeof(FieldMapInline));
}

void lang_rt_intern_shape(LangRtCtx* ctx, const void* shape_layout, void* out_ptr) {
    ShapeLayout sl{};
    std::memcpy(&sl, shape_layout, sizeof(ShapeLayout));
    PointerLayout out = aot_try([&] { return ctx->rt.intern_shape(sl); });
    std::memcpy(out_ptr, &out, sizeof(PointerLayout));
}

uint64_t lang_rt_symbol_byte_len(LangRtCtx* ctx, uint64_t sym) {
    return aot_try([&] { return ctx->rt.symbols.name(sym).size(); });
}

uint8_t lang_rt_symbol_byte_at(LangRtCtx* ctx, uint64_t sym, uint64_t idx) {
    return aot_try([&] { return ctx->rt.symbol_byte_at(sym, idx); });
}

Value lang_rt_symbol_to_bytes(LangRtCtx* ctx, uint64_t sym) {
    return aot_try([&] { return ctx->rt.make_raw_bytes(ctx->rt.symbols.name(sym)); });
}

uint64_t lang_rt_symbol_intern_bytes(LangRtCtx* ctx, Value bytes_val) {
    return aot_try([&] { return ctx->rt.symbol_intern_bytes(bytes_val); });
}

Value lang_rt_bytes_slice(LangRtCtx* ctx, Value bytes_val, uint64_t start, uint64_t len) {
    return aot_try([&] { return ctx->rt.bytes_slice(bytes_val, start, len); });
}

uint64_t lang_rt_cli_arg_count(LangRtCtx* ctx) {
    return ctx ? ctx->rt.cli_arg_count() : 0;
}

Value lang_rt_cli_arg_at(LangRtCtx* ctx, uint64_t index) {
    return aot_try([&] { return ctx->rt.cli_arg_at(index); });
}

Value lang_rt_bytes_concat(LangRtCtx* ctx, Value lhs_val, Value rhs_val) {
    return aot_try([&] { return ctx->rt.bytes_concat(lhs_val, rhs_val); });
}

Value lang_rt_this(LangRtCtx* ctx) {
    return aot_try([&] {
        FrameDesc* frame = ctx->rt.current_frame();
        return ctx->rt.make_pointer(frame ? frame->frame_pointer(ctx->rt.shapes) : PointerLayout{});
    });
}

Value lang_rt_caller(LangRtCtx* ctx) {
    return aot_try([&] { return ctx->rt.make_handle(ctx->rt.active_coro->caller_handle); });
}

Value lang_rt_in(LangRtCtx* ctx) {
    return aot_try([&] { return ctx->rt.make_pointer(ctx->rt.active_coro->in_pointer()); });
}

Value lang_rt_alloc(LangRtCtx* ctx, Value shape_ptr_val, uint8_t is_mut) {
    uint64_t shape_addr = unbox_shape_addr(ctx, shape_ptr_val, "#allocate");
    return aot_try([&] {
        return ctx->rt.make_pointer(ctx->rt.current_frame()->allocate(shape_addr, is_mut != 0));
    });
}

Value lang_rt_alloc_val(LangRtCtx* ctx, Value val, uint8_t is_mut) {
    return aot_try([&] { return ctx->rt.make_pointer(ctx->rt.allocate_val(val, is_mut != 0)); });
}

void lang_rt_touch(LangRtCtx* ctx, Value ptr_val) {
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#touch: argument must be a Pointer");
    aot_try([&] { ctx->rt.current_frame()->touch(p); return 0; });
}

Value lang_rt_bind(LangRtCtx* ctx, Value sym_val, Value ptr_val) {
    const auto s = unbox<SymbolId>(ctx, sym_val, ctx->rt.shapes.symbol_shape, "#bind: arg 0 must be a Symbol");
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#bind: arg 1 must be a Pointer");
    return aot_try([&] {
        uint8_t ok = ctx->rt.current_frame()->bind(s, p) ? 1 : 0;
        return ctx->rt.push(ctx->rt.shapes.raw1_shape, ok);
    });
}

void lang_rt_drop(LangRtCtx* ctx, Value ptr_val) {
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#drop: argument must be a Pointer");
    aot_try([&] { ctx->rt.active_coro->drop_in_chain(p); return 0; });
}

Value lang_rt_move(LangRtCtx* ctx, Value ptr_val) {
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#move: argument must be a Pointer");
    return aot_try([&] {
        Value val = ctx->rt.deref(p);
        ctx->rt.active_coro->drop_in_chain(p);
        return val;
    });
}

Value lang_rt_deref(LangRtCtx* ctx, Value ptr_val) {
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#deref: argument must be a Pointer");
    return aot_try([&] { return ctx->rt.deref(p); });
}

void lang_rt_write(LangRtCtx* ctx, Value dst_ptr_val, Value val) {
    const auto dst = unbox<PointerLayout>(ctx, dst_ptr_val, ctx->rt.shapes.pointer_shape, "#write: arg 0 must be a Pointer");
    aot_try([&] { ctx->rt.write(dst, val); return 0; });
}

} // extern "C"

namespace {

struct ProtoClosureCif {
    ffi_type* val_elems[3];
    ffi_type val_type{};
    ffi_type* arg_types[2];
    ffi_cif cif{};
    bool ok = false;

    ProtoClosureCif() {
        val_elems[0] = &ffi_type_uint64;
        val_elems[1] = &ffi_type_pointer;
        val_elems[2] = nullptr;
        val_type.size = 0;
        val_type.alignment = 0;
        val_type.type = FFI_TYPE_STRUCT;
        val_type.elements = val_elems;
        arg_types[0] = &ffi_type_pointer;
        arg_types[1] = &ffi_type_pointer;
        ok = (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &val_type, arg_types) == FFI_OK);
    }
};

uint64_t make_proto_closure(LangRtCtx* ctx, uint64_t proto_addr, bool returns_proto = false);

void proto_closure_trampoline(ffi_cif*, void* ret, void** args, void* user_data) {
    const auto* entry = static_cast<const ProtoClosureEntry*>(user_data);
    auto* ctx = *static_cast<LangRtCtx**>(args[0]);
    auto* out_is_break = *static_cast<uint8_t**>(args[1]);
    Value out_val{};
    aot_try([&] {
        EvalOutcome out = eval_sync_proto(ctx->rt, entry->proto_addr);
        out_val = out.value;
        // Stage 2 of FfiBindPtrProto returns a PrototypeArena handle; adapt it to LangAotProtoFn for AOT.
        if (entry->returns_proto && out_val.shape_addr == ctx->rt.shapes.prototype_shape) {
            const uint64_t inner_proto = ctx->rt.as<uint64_t>(out_val);
            auto it = ctx->inner_closure_cache.find(inner_proto);
            uint64_t inner_fn = 0;
            if (it != ctx->inner_closure_cache.end()) {
                inner_fn = it->second;
            } else {
                inner_fn = make_proto_closure(ctx, inner_proto, false);
                ctx->inner_closure_cache.emplace(inner_proto, inner_fn);
            }
            std::memcpy(out_val.ptr, &inner_fn, sizeof(inner_fn));
        }
        if (out_is_break) *out_is_break = out.is_break ? 1 : 0;
        return 0;
    });
    std::memcpy(ret, &out_val, sizeof(Value));
}

uint64_t make_proto_closure(LangRtCtx* ctx, uint64_t proto_addr, bool returns_proto) {
    static const ProtoClosureCif kCif;
    if (!kCif.ok) {
        throw std::runtime_error("#proto: failed to prepare libffi closure CIF");
    }
    void* code = nullptr;
    auto* closure = static_cast<ffi_closure*>(ffi_closure_alloc(sizeof(ffi_closure), &code));
    if (!closure || !code) {
        if (closure) ffi_closure_free(closure);
        throw std::runtime_error("#proto: ffi_closure_alloc failed");
    }
    ctx->proto_closures.push_back(ProtoClosureEntry{closure, proto_addr, returns_proto});
    ProtoClosureEntry& entry = ctx->proto_closures.back();
    if (ffi_prep_closure_loc(
            closure, const_cast<ffi_cif*>(&kCif.cif), &proto_closure_trampoline, &entry, code) != FFI_OK) {
        ffi_closure_free(closure);
        ctx->proto_closures.pop_back();
        throw std::runtime_error("#proto: ffi_prep_closure_loc failed");
    }
    return reinterpret_cast<uint64_t>(code);
}

} // namespace

extern "C" {

uint64_t lang_rt_proto_from_desc_addr(LangRtCtx* ctx, uint64_t desc_addr) {
    return aot_try([&] {
        if (auto cached = ctx->rt.proto_descs.cached_proto(desc_addr)) {
            return *cached;
        }
        const ProtoDescObject* desc = ctx->rt.proto_descs.get(desc_addr);
        if (!desc) {
            throw std::runtime_error("#proto: invalid ProtoDesc handle");
        }
        // AOT Prototype handles store an 8-byte LangAotProtoFn directly:
        // AotFnDesc returns its compiled function address with zero wrapper/arena allocation,
        // while FFI variants adapt through a cached libffi closure.
        const uint64_t fn_addr = std::visit(Utility::Overloaded{
            [&](const AotFnDesc& af) -> uint64_t {
                if (!af.fn_ptr) {
                    throw std::runtime_error("#proto: null AotFnDesc function pointer");
                }
                return reinterpret_cast<uint64_t>(af.fn_ptr);
            },
            [&](const FfiExternDesc& fe) -> uint64_t {
                NativeFn fn = ctx->rt.ffi_cache.materialize_extern(ctx->rt, fe.binding);
                std::string label = fe.binding.lib_name.empty()
                    ? ("ffi:" + fe.binding.symbol_name)
                    : ("ffi:" + fe.binding.lib_name + ":" + fe.binding.symbol_name);
                return make_proto_closure(ctx, ctx->rt.prototypes.create_native(std::move(label), std::move(fn)));
            },
            [&](const FfiBindPtrDesc& fb) -> uint64_t {
                return make_proto_closure(
                    ctx, ctx->rt.prototypes.create_ffi_bind_ptr(fb.spec), /*returns_proto=*/true);
            },
            [&](const AstProtoDesc&) -> uint64_t {
                throw std::runtime_error("#proto: AstProtoDesc cannot be instantiated in AOT runtime");
            },
            [&](const IntrinsicDesc&) -> uint64_t {
                throw std::runtime_error("#proto: IntrinsicDesc cannot be instantiated in AOT runtime");
            },
        }, desc->payload);
        ctx->rt.proto_descs.cache_proto(desc_addr, fn_addr);
        return fn_addr;
    });
}

Value lang_rt_make_proto(LangRtCtx* ctx, Value desc_val) {
    const uint64_t desc_addr = unbox<uint64_t>(
        ctx, desc_val, ctx->rt.shapes.proto_desc_shape, "#proto: argument must be a ProtoDesc");
    return aot_try([&] { return ctx->rt.make_proto(lang_rt_proto_from_desc_addr(ctx, desc_addr)); });
}

Value lang_rt_block_fn(
    LangRtCtx* ctx,
    LangAotProtoFn fn,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const Value* seed_vals,
    const uint8_t* seed_muts,
    uint8_t* dst_ptr) {
    return run_aot_block(ctx, seed_count, seed_syms, seed_vals, seed_muts, dst_ptr, [&] {
        uint8_t is_break = 0;
        Value out = fn(ctx, &is_break);
        return EvalOutcome{out, is_break != 0};
    });
}

Value lang_rt_destroy(LangRtCtx* ctx, Value handle_val) {
    const uint64_t h = unbox<uint64_t>(ctx, handle_val, ctx->rt.shapes.handle_shape, "#destroy: argument must be a Handle");
    return aot_try([&] {
        uint8_t ok = ctx->rt.coroutines.destroy(h) ? 1 : 0;
        return ctx->rt.push(ctx->rt.shapes.raw1_shape, ok);
    });
}

Value lang_rt_coro_root_frame(LangRtCtx* ctx, Value handle_val) {
    const uint64_t h = unbox<uint64_t>(ctx, handle_val, ctx->rt.shapes.handle_shape, "#coro_root_frame: argument must be a Handle");
    return aot_try([&] {
        Coroutine* target = ctx->rt.coroutines.resolve(h);
        return ctx->rt.make_pointer(target ? target->root_frame_pointer(ctx->rt.shapes) : PointerLayout{});
    });
}

} // extern "C"
