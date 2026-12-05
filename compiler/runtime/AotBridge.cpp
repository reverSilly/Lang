#include "AotBridge.h"

#include "../eval/CliArgs.h"
#include "../eval/Evaluator.h"
#include "PureOps.h"
#include "Runtime.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace reverSilly::Lang;
using namespace reverSilly::Lang::Runtime;
using namespace reverSilly::Lang::Eval;

struct LangRtCtx {
    RuntimeContext rt;
    Evaluator ev;
    std::unordered_map<const void*, uint64_t> aot_proto_cache;

    LangRtCtx(size_t frame_bytes, size_t scratch_bytes) : rt(frame_bytes, scratch_bytes), ev(rt) {}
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

} // namespace

extern "C" {

LangRtCtx* lang_rt_ctx_create_with_stacks(
    int argc, const char* const* argv, uint64_t frame_bytes, uint64_t scratch_bytes) {
    const size_t fb = frame_bytes ? static_cast<size_t>(frame_bytes) : Utility::VirtualStack::kDefaultReserveBytes;
    const size_t sb = scratch_bytes ? static_cast<size_t>(scratch_bytes) : Utility::VirtualStack::kDefaultReserveBytes;
    auto ctx = aot_try([&] { return std::make_unique<LangRtCtx>(fb, sb); });
    if (argc > 0 && argv != nullptr) {
        install_cli_args(ctx->rt, argc, argv, 0);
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
uint8_t* lang_rt_scratch_alloc(LangRtCtx* ctx, uint64_t size, uint64_t align) { return ctx->rt.scratch().alloc(size, align); }
uint8_t* lang_rt_scratch_push(LangRtCtx* ctx, const void* src, uint64_t size, uint64_t align) { return ctx->rt.scratch().push(src, size, align); }
void lang_rt_scratch_reset(LangRtCtx* ctx, uint8_t* mark) { ctx->rt.scratch().reset(mark); }

Value lang_rt_scratch_commit(LangRtCtx* ctx, uint8_t* mark, Value keep) {
    return ctx->rt.commit(mark, keep);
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

uint64_t lang_rt_register_aot_proto(LangRtCtx* ctx, const char* name, LangAotProtoFn fn) {
    if (!fn) {
        fatal_error("lang_rt_register_aot_proto: null function pointer");
    }
    const void* key = reinterpret_cast<const void*>(fn);
    if (auto it = ctx->aot_proto_cache.find(key); it != ctx->aot_proto_cache.end()) {
        return it->second;
    }
    std::string label = name ? std::string(name) : std::string("aot_proto");
    uint64_t addr = ctx->rt.prototypes.create_native(
        std::move(label),
        [ctx, fn](Evaluator& ev) -> Value {
            uint8_t is_break = 0;
            Value out = fn(ctx, &is_break);
            if (is_break != 0) {
                ev.mark_native_break();
            }
            return out;
        });
    ctx->aot_proto_cache.emplace(key, addr);
    return addr;
}

uint64_t lang_rt_make_ffi_extern(
    LangRtCtx* ctx,
    const char* lib_name,
    uint64_t lib_len,
    const char* sym_name,
    uint64_t sym_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len) {
    FfiBinding b{
        std::string(lib_name ? lib_name : "", static_cast<size_t>(lib_len)),
        std::string(sym_name ? sym_name : "", static_cast<size_t>(sym_len)),
        args_shape,
        ret_shape,
        ctx->rt.symbols.intern(std::string_view(cc ? cc : "", static_cast<size_t>(cc_len))),
    };
    return ctx->rt.prototypes.create_ffi_extern(std::move(b));
}

uint64_t lang_rt_make_ffi_bind_ptr(
    LangRtCtx* ctx,
    const char* fn_slot,
    uint64_t fn_slot_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len) {
    FfiBindPtrSpec spec{
        ctx->rt.symbols.intern(std::string_view(fn_slot ? fn_slot : "", static_cast<size_t>(fn_slot_len))),
        args_shape,
        ret_shape,
        ctx->rt.symbols.intern(std::string_view(cc ? cc : "", static_cast<size_t>(cc_len))),
    };
    return ctx->rt.prototypes.create_ffi_bind_ptr(spec);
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

uint8_t lang_rt_bytes_at(LangRtCtx* ctx, Value bytes_val, uint64_t idx) {
    return aot_try([&] { return ctx->rt.bytes_at(bytes_val, idx); });
}

Value lang_rt_bytes_slice(LangRtCtx* ctx, Value bytes_val, uint64_t start, uint64_t len) {
    return aot_try([&] { return ctx->rt.bytes_slice(bytes_val, start, len); });
}

Value lang_rt_bytes_concat(LangRtCtx* ctx, Value lhs_val, Value rhs_val) {
    return aot_try([&] { return ctx->rt.bytes_concat(lhs_val, rhs_val); });
}

Value lang_rt_this(LangRtCtx* ctx) {
    FrameDesc* frame = ctx->rt.current_frame();
    return ctx->rt.make_pointer(frame ? frame->frame_pointer() : PointerLayout{});
}

Value lang_rt_caller(LangRtCtx* ctx) {
    return ctx->rt.make_handle(ctx->rt.active_coro->caller_handle);
}

Value lang_rt_in(LangRtCtx* ctx) {
    return ctx->rt.make_pointer(ctx->rt.active_coro->in_pointer());
}

Value lang_rt_field(LangRtCtx* ctx, Value ptr_val, Value sym_val) {
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#field: arg 0 must be a Pointer");
    const auto s = unbox<SymbolId>(ctx, sym_val, ctx->rt.shapes.symbol_shape, "#field: arg 1 must be a Symbol");
    return ctx->rt.make_pointer(ctx->rt.field(p, s));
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
    uint8_t ok = ctx->rt.current_frame()->bind(s, p) ? 1 : 0;
    return ctx->rt.push(ctx->rt.shapes.raw1_shape, ok);
}

void lang_rt_drop(LangRtCtx* ctx, Value ptr_val) {
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#drop: argument must be a Pointer");
    aot_try([&] { ctx->rt.active_coro->drop_in_chain(p); return 0; });
}

Value lang_rt_deref(LangRtCtx* ctx, Value ptr_val) {
    const auto p = unbox<PointerLayout>(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#deref: argument must be a Pointer");
    return aot_try([&] { return ctx->rt.deref(p); });
}

void lang_rt_write(LangRtCtx* ctx, Value dst_ptr_val, Value val) {
    const auto dst = unbox<PointerLayout>(ctx, dst_ptr_val, ctx->rt.shapes.pointer_shape, "#write: arg 0 must be a Pointer");
    aot_try([&] { ctx->rt.write(dst, val); return 0; });
}

Value lang_rt_eval_proto(LangRtCtx* ctx, Value proto_val, uint8_t* out_is_break) {
    const uint64_t proto_addr = unbox<uint64_t>(ctx, proto_val, ctx->rt.shapes.prototype_shape, "#evaluate: argument must be a Prototype");
    return aot_try([&] {
        bool brk = false;
        Value out = ctx->ev.eval_proto_sync(proto_addr, &brk);
        if (out_is_break) *out_is_break = brk ? 1 : 0;
        return out;
    });
}

Value lang_rt_block(
    LangRtCtx* ctx,
    Value proto_val,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const Value* seed_vals,
    const uint8_t* seed_muts,
    uint8_t* dst_ptr) {
    const uint64_t proto_addr = unbox<uint64_t>(ctx, proto_val, ctx->rt.shapes.prototype_shape, "#block: first argument must be a Prototype");
    std::vector<Evaluator::BlockSeed> seeds;
    seeds.reserve(seed_count);
    for (uint32_t i = 0; i < seed_count; ++i) {
        seeds.push_back(Evaluator::BlockSeed{seed_syms[i], seed_vals[i], seed_muts[i] != 0});
    }
    return aot_try([&] { return ctx->ev.eval_block_sync(proto_addr, seeds, dst_ptr); });
}

Value lang_rt_block_fn(
    LangRtCtx* ctx,
    LangAotProtoFn fn,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const Value* seed_vals,
    const uint8_t* seed_muts,
    uint8_t* dst_ptr) {
    uint8_t* const m = ctx->rt.mark();
    FrameDesc* child_frame = ctx->rt.active_coro->push_frame();
    Value placed{};
    try {
        for (uint32_t i = 0; i < seed_count; ++i) {
            PointerLayout sp = child_frame->allocate_val(
                seed_vals[i].shape_addr, ctx->rt.bytes(seed_vals[i]), seed_muts[i] != 0);
            if (!child_frame->bind(seed_syms[i], sp)) {
                throw std::runtime_error("#block: duplicate seed symbol");
            }
        }
        uint8_t is_break = 0;
        Value out = fn(ctx, &is_break);
        placed = (is_break != 0)
            ? ctx->rt.active_coro->finish_frame_break(out, dst_ptr)
            : ctx->rt.active_coro->finish_frame_close(ctx->rt.shapes, dst_ptr);
    } catch (const std::exception& ex) {
        ctx->rt.active_coro->pop_frame();
        ctx->rt.reset(m);
        fatal_error(ex.what());
    } catch (...) {
        ctx->rt.active_coro->pop_frame();
        ctx->rt.reset(m);
        fatal_error("lang_rt_block_fn: unknown exception");
    }
    ctx->rt.reset(m);
    return placed;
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
    Coroutine* target = ctx->rt.coroutines.resolve(h);
    return ctx->rt.make_pointer(target ? target->root_frame_pointer() : PointerLayout{});
}

} // extern "C"
