#include "AotBridge.h"

#include "../eval/CliArgs.h"
#include "../eval/Evaluator.h"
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

    LangRtCtx() : rt(), ev(rt) {}
};

namespace {

[[noreturn]] void fatal_error(const std::string& msg) {
    std::cerr << "lang aot runtime error: " << msg << "\n";
    std::cerr.flush();
    std::_Exit(1);
}

ScratchStack& cur_scratch(LangRtCtx* ctx) {
    return ctx->rt.scratch();
}

template <typename T>
T read_pod(LangRtCtx* ctx, Value v, const char* fn_name) {
    const ShapeLayout* sl = v.shape();
    if (!sl || sl->size != sizeof(T)) {
        fatal_error(std::string(fn_name) + ": byte size mismatch");
    }
    T out{};
    std::memcpy(&out, cur_scratch(ctx).base + v.offset, sizeof(T));
    return out;
}

void expect_shape(LangRtCtx* ctx, Value v, uint64_t expected, const char* msg) {
    if (v.shape_addr != expected) {
        fatal_error(std::string(msg) + " (got " + ctx->rt.describe_shape(v.shape_addr) + ")");
    }
}

uint64_t unbox_shape_addr(LangRtCtx* ctx, Value v, const char* fn_name) {
    expect_shape(ctx, v, ctx->rt.shapes.pointer_shape, fn_name);
    const auto sp = read_pod<PointerLayout>(ctx, v, fn_name);
    if (sp.shape_ptr != ctx->rt.shapes.shape_meta || sp.addr == 0 || !ctx->rt.shapes.owns(sp.addr)) {
        fatal_error(std::string(fn_name) + ": expected valid Pointer(Shape)");
    }
    return sp.addr;
}

const ShapeLayout* expect_raw_bytes_leaf(LangRtCtx* ctx, Value v, const char* msg) {
    const ShapeLayout* sl = v.shape();
    if (!sl || !sl->is_leaf() || sl->align != 1) {
        fatal_error(std::string(msg) + " (align = 1, got " + ctx->rt.describe_shape(v.shape_addr) + ")");
    }
    return sl;
}

} // namespace

extern "C" {

LangRtCtx* lang_rt_ctx_create(int argc, const char* const* argv) {
    auto ctx = std::make_unique<LangRtCtx>();
    if (argc > 0 && argv != nullptr) {
        std::vector<std::string_view> cli_args;
        cli_args.reserve(static_cast<size_t>(argc));
        for (int i = 0; i < argc; ++i) {
            cli_args.emplace_back(argv[i] ? argv[i] : "");
        }
        install_cli_args(ctx->rt, cli_args);
    }
    return ctx.release();
}

void lang_rt_ctx_destroy(LangRtCtx* ctx) {
    delete ctx;
}

int lang_rt_extract_exit_code(LangRtCtx* ctx, Value val) {
    if (!ctx || val.shape_addr == 0) return 0;
    RuntimeContext& rt = ctx->rt;
    const ShapeLayout* sl = val.shape();
    if (!sl) return 0;
    const uint8_t* data = cur_scratch(ctx).base + val.offset;

    auto low_byte = [&](uint64_t shape_addr, size_t offset) -> int {
        if (shape_addr == rt.shapes.raw1_shape && offset + 1 <= sl->size) {
            uint8_t x = 0; std::memcpy(&x, data + offset, 1);
            return static_cast<int>(x);
        }
        if (shape_addr == rt.shapes.raw2_shape && offset + 2 <= sl->size) {
            uint16_t x = 0; std::memcpy(&x, data + offset, 2);
            return static_cast<int>(x & 0xFFu);
        }
        if (shape_addr == rt.shapes.raw4_shape && offset + 4 <= sl->size) {
            uint32_t x = 0; std::memcpy(&x, data + offset, 4);
            return static_cast<int>(x & 0xFFu);
        }
        if (shape_addr == rt.shapes.raw8_shape && offset + 8 <= sl->size) {
            uint64_t x = 0; std::memcpy(&x, data + offset, 8);
            return static_cast<int>(x & 0xFFu);
        }
        return -1;
    };
    if (int r = low_byte(val.shape_addr, 0); r >= 0) return r;
    const SymbolId raw_sym = rt.symbols.intern("__raw");
    const PointerLayout rel = FieldMapArena::get(sl->fields, raw_sym);
    if (!rel.is_null()) {
        if (int r = low_byte(rel.shape_ptr, static_cast<size_t>(rel.addr)); r >= 0) return r;
    }
    return 0;
}

[[noreturn]] void lang_rt_trap(const char* msg) {
    fatal_error(msg ? msg : "runtime trap");
}

uint8_t* lang_rt_scratch_base(LangRtCtx* ctx) {
    return cur_scratch(ctx).base;
}

uint64_t lang_rt_scratch_mark(LangRtCtx* ctx) {
    return cur_scratch(ctx).mark();
}

uint64_t lang_rt_scratch_alloc(LangRtCtx* ctx, uint64_t size, uint64_t align) {
    return cur_scratch(ctx).alloc(size, align);
}

uint64_t lang_rt_scratch_push(LangRtCtx* ctx, const void* src, uint64_t size, uint64_t align) {
    return cur_scratch(ctx).push(src, size, align);
}

void lang_rt_scratch_reset(LangRtCtx* ctx, uint64_t mark) {
    cur_scratch(ctx).reset(mark);
}

Value lang_rt_scratch_commit(LangRtCtx* ctx, uint64_t mark, Value keep) {
    return ctx->rt.commit(mark, keep);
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
    if (sl.align == 0 || (sl.align & (sl.align - 1)) != 0) {
        fatal_error("shapes.intern_shape: align must be a positive power of two");
    }
    uint64_t addr = 0;
    if (sl.fields.count == 0) {
        addr = ctx->rt.shapes.intern_leaf(sl.size, sl.align);
    } else {
        if (sl.fields.entries_ptr == 0) {
            fatal_error("shapes.intern_shape: null entries_ptr for non-empty FieldMap");
        }
        const FieldEntry* arr = sl.fields.entries_begin();
        std::vector<FieldEntry> entries;
        entries.reserve(sl.fields.count);
        for (uint32_t i = 0; i < sl.fields.count; ++i) {
            const FieldEntry& fe = arr[i];
            if (fe.sym == 0) {
                fatal_error("shapes.intern_shape: field entry must have non-null symbol");
            }
            if (fe.slot_state() != SlotState::Live) {
                fatal_error("shapes.intern_shape: field entry must be Live");
            }
            uint64_t sub_addr = fe.sub_shape_addr();
            if (sub_addr == 0 || !ctx->rt.shapes.owns(sub_addr)) {
                fatal_error("shapes.intern_shape: sub-shape must be owned by ShapeArena");
            }
            const auto* sub = reinterpret_cast<const ShapeLayout*>(sub_addr);
            if (fe.offset() > sl.size || sub->size > sl.size - fe.offset()) {
                fatal_error("shapes.intern_shape: field exceeds shape size");
            }
            entries.push_back(fe);
        }
        addr = ctx->rt.shapes.intern_struct(entries, sl.size, sl.align);
    }
    PointerLayout out{addr, ctx->rt.shapes.shape_meta, 0};
    std::memcpy(out_ptr, &out, sizeof(PointerLayout));
}

uint64_t lang_rt_symbol_byte_len(LangRtCtx* ctx, uint64_t sym) {
    try {
        return ctx->rt.symbols.name(sym).size();
    } catch (const std::exception& ex) {
        fatal_error(ex.what());
    }
}

uint8_t lang_rt_symbol_byte_at(LangRtCtx* ctx, uint64_t sym, uint64_t idx) {
    try {
        std::string_view sv = ctx->rt.symbols.name(sym);
        if (idx >= sv.size()) {
            fatal_error("symbols.byte_at: out of range");
        }
        return static_cast<uint8_t>(sv[idx]);
    } catch (const std::exception& ex) {
        fatal_error(ex.what());
    }
}

Value lang_rt_symbol_to_bytes(LangRtCtx* ctx, uint64_t sym) {
    try {
        return ctx->rt.make_raw_bytes(ctx->rt.symbols.name(sym));
    } catch (const std::exception& ex) {
        fatal_error(ex.what());
    }
}

uint64_t lang_rt_symbol_intern_bytes(LangRtCtx* ctx, Value bytes_val) {
    expect_raw_bytes_leaf(ctx, bytes_val, "symbols.intern_bytes: field 'bytes' must be a RawBytes leaf value");
    auto raw = ctx->rt.bytes(bytes_val);
    return ctx->rt.symbols.intern(
        std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()));
}

uint8_t lang_rt_bytes_at(LangRtCtx* ctx, Value bytes_val, uint64_t idx) {
    expect_raw_bytes_leaf(ctx, bytes_val, "intrinsics.bytes_at: field 'bytes' must be a RawBytes leaf value");
    auto raw = ctx->rt.bytes(bytes_val);
    if (idx >= raw.size()) {
        fatal_error("intrinsics.bytes_at: out of range");
    }
    return raw[idx];
}

Value lang_rt_bytes_slice(LangRtCtx* ctx, Value bytes_val, uint64_t start, uint64_t len) {
    const ShapeLayout* sl = expect_raw_bytes_leaf(
        ctx, bytes_val, "intrinsics.bytes_slice: field 'bytes' must be a RawBytes leaf value");
    const uint64_t total_sz = sl->size;
    if (start > total_sz || len > total_sz - start) {
        fatal_error("intrinsics.bytes_slice: out of range");
    }
    uint64_t leaf = ctx->rt.shapes.intern_leaf(len, 1);
    if (len == 0) return Value{leaf, 0};
    uint64_t dst_off = ctx->rt.scratch().alloc(len, 1);
    std::memcpy(ctx->rt.scratch().base + dst_off, ctx->rt.scratch().base + bytes_val.offset + start, len);
    return Value{leaf, dst_off};
}

Value lang_rt_bytes_concat(LangRtCtx* ctx, Value lhs_val, Value rhs_val) {
    const ShapeLayout* sl_l = expect_raw_bytes_leaf(
        ctx, lhs_val, "intrinsics.bytes_concat: field 'lhs' must be a RawBytes leaf value");
    const ShapeLayout* sl_r = expect_raw_bytes_leaf(
        ctx, rhs_val, "intrinsics.bytes_concat: field 'rhs' must be a RawBytes leaf value");
    const uint64_t lsz = sl_l->size;
    const uint64_t rsz = sl_r->size;
    const uint64_t total = lsz + rsz;
    uint64_t leaf = ctx->rt.shapes.intern_leaf(total, 1);
    if (total == 0) return Value{leaf, 0};
    uint64_t dst_off = ctx->rt.scratch().alloc(total, 1);
    uint8_t* base = ctx->rt.scratch().base;
    if (lsz > 0) std::memcpy(base + dst_off, base + lhs_val.offset, lsz);
    if (rsz > 0) std::memcpy(base + dst_off + lsz, base + rhs_val.offset, rsz);
    return Value{leaf, dst_off};
}

Value lang_rt_this(LangRtCtx* ctx) {
    ConstructingFrame* frame = ctx->rt.current_frame();
    return ctx->rt.make_pointer(frame ? frame->frame_pointer() : PointerLayout{});
}

Value lang_rt_caller(LangRtCtx* ctx) {
    return ctx->rt.make_handle(ctx->rt.active_coro->caller_handle);
}

Value lang_rt_in(LangRtCtx* ctx) {
    return ctx->rt.make_pointer(ctx->rt.active_coro->in_pointer());
}

Value lang_rt_field(LangRtCtx* ctx, Value ptr_val, Value sym_val) {
    expect_shape(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#field: arg 0 must be a Pointer");
    expect_shape(ctx, sym_val, ctx->rt.shapes.symbol_shape, "#field: arg 1 must be a Symbol");
    const auto p = read_pod<PointerLayout>(ctx, ptr_val, "lang_rt_field");
    const auto s = read_pod<SymbolId>(ctx, sym_val, "lang_rt_field");
    return ctx->rt.make_pointer(ctx->rt.field(p, s));
}

Value lang_rt_shape(LangRtCtx* ctx, Value val) {
    if (val.shape_addr == 0) {
        fatal_error("#shape: value has null shape");
    }
    return ctx->rt.make_pointer(PointerLayout{val.shape_addr, ctx->rt.shapes.shape_meta, 0});
}

Value lang_rt_alloc(LangRtCtx* ctx, Value shape_ptr_val, uint8_t is_mut) {
    uint64_t shape_addr = unbox_shape_addr(ctx, shape_ptr_val, "#allocate");
    FrameSlot* slot = ctx->rt.current_frame()->allocate(shape_addr, is_mut != 0);
    return ctx->rt.make_pointer(slot->pointer());
}

Value lang_rt_alloc_val(LangRtCtx* ctx, Value val, uint8_t is_mut) {
    FrameSlot* slot = ctx->rt.allocate_val(val, is_mut != 0);
    return ctx->rt.make_pointer(slot->pointer());
}

void lang_rt_touch(LangRtCtx* ctx, Value ptr_val) {
    expect_shape(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#touch: argument must be a Pointer");
    const auto p = read_pod<PointerLayout>(ctx, ptr_val, "lang_rt_touch");
    ctx->rt.current_frame()->touch(p);
}

Value lang_rt_bind(LangRtCtx* ctx, Value sym_val, Value ptr_val) {
    expect_shape(ctx, sym_val, ctx->rt.shapes.symbol_shape, "#bind: arg 0 must be a Symbol");
    expect_shape(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#bind: arg 1 must be a Pointer");
    const auto s = read_pod<SymbolId>(ctx, sym_val, "lang_rt_bind");
    const auto p = read_pod<PointerLayout>(ctx, ptr_val, "lang_rt_bind");
    uint8_t ok = ctx->rt.current_frame()->bind(s, p) ? 1 : 0;
    return ctx->rt.push(ctx->rt.shapes.raw1_shape, ok);
}

void lang_rt_drop(LangRtCtx* ctx, Value ptr_val) {
    expect_shape(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#drop: argument must be a Pointer");
    const auto p = read_pod<PointerLayout>(ctx, ptr_val, "lang_rt_drop");
    ctx->rt.current_frame()->drop_in_chain(p);
}

Value lang_rt_deref(LangRtCtx* ctx, Value ptr_val) {
    expect_shape(ctx, ptr_val, ctx->rt.shapes.pointer_shape, "#deref: argument must be a Pointer");
    const auto p = read_pod<PointerLayout>(ctx, ptr_val, "lang_rt_deref");
    return ctx->rt.deref(p);
}

void lang_rt_write(LangRtCtx* ctx, Value dst_ptr_val, Value val) {
    expect_shape(ctx, dst_ptr_val, ctx->rt.shapes.pointer_shape, "#write: arg 0 must be a Pointer");
    const auto dst = read_pod<PointerLayout>(ctx, dst_ptr_val, "lang_rt_write");
    ctx->rt.write(dst, val);
}

Value lang_rt_eval_proto(LangRtCtx* ctx, Value proto_val, uint8_t* out_is_break) {
    expect_shape(ctx, proto_val, ctx->rt.shapes.prototype_shape, "#evaluate: argument must be a Prototype");
    const uint64_t proto_addr = read_pod<uint64_t>(ctx, proto_val, "lang_rt_eval_proto");
    try {
        bool brk = false;
        Value out = ctx->ev.eval_proto_sync(proto_addr, &brk);
        if (out_is_break) *out_is_break = brk ? 1 : 0;
        return out;
    } catch (const std::exception& ex) {
        fatal_error(ex.what());
    }
}

Value lang_rt_block(
    LangRtCtx* ctx,
    Value proto_val,
    uint8_t is_mut,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const Value* seed_vals,
    const uint8_t* seed_muts) {
    expect_shape(ctx, proto_val, ctx->rt.shapes.prototype_shape, "#block: first argument must be a Prototype");
    const uint64_t proto_addr = read_pod<uint64_t>(ctx, proto_val, "lang_rt_block");
    std::vector<Evaluator::BlockSeed> seeds;
    seeds.reserve(seed_count);
    for (uint32_t i = 0; i < seed_count; ++i) {
        seeds.push_back(Evaluator::BlockSeed{seed_syms[i], seed_vals[i], seed_muts[i] != 0});
    }
    try {
        return ctx->ev.eval_block_sync(proto_addr, is_mut != 0, seeds);
    } catch (const std::exception& ex) {
        fatal_error(ex.what());
    }
}

Value lang_rt_block_fn(
    LangRtCtx* ctx,
    LangAotProtoFn fn,
    uint8_t is_mut,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const Value* seed_vals,
    const uint8_t* seed_muts) {
    const uint64_t m = ctx->rt.mark();
    ConstructingFrame* parent_frame = ctx->rt.current_frame();
    ConstructingFrame* child_frame = ctx->rt.active_coro->push_frame();
    FrameSlot* slot = nullptr;
    try {
        for (uint32_t i = 0; i < seed_count; ++i) {
            FrameSlot* s = child_frame->allocate_val(
                seed_vals[i].shape_addr, ctx->rt.bytes(seed_vals[i]), seed_muts[i] != 0);
            if (!child_frame->bind(seed_syms[i], s->pointer())) {
                throw std::runtime_error("#block: duplicate seed symbol");
            }
        }
        uint8_t is_break = 0;
        Value out = fn(ctx, &is_break);
        if (is_break != 0) {
            ctx->rt.active_coro->pop_frame();
            slot = ctx->rt.allocate_val(out, is_mut != 0);
        } else {
            slot = child_frame->close_into(*parent_frame, ctx->rt.shapes, is_mut != 0);
            ctx->rt.active_coro->pop_frame();
        }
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
    return ctx->rt.make_pointer(slot->pointer());
}

Value lang_rt_destroy(LangRtCtx* ctx, Value handle_val) {
    expect_shape(ctx, handle_val, ctx->rt.shapes.handle_shape, "#destroy: argument must be a Handle");
    const uint64_t h = read_pod<uint64_t>(ctx, handle_val, "lang_rt_destroy");
    uint8_t ok = ctx->rt.coroutines.destroy(h) ? 1 : 0;
    return ctx->rt.push(ctx->rt.shapes.raw1_shape, ok);
}

Value lang_rt_coro_root_frame(LangRtCtx* ctx, Value handle_val) {
    expect_shape(ctx, handle_val, ctx->rt.shapes.handle_shape, "#coro_root_frame: argument must be a Handle");
    const uint64_t h = read_pod<uint64_t>(ctx, handle_val, "lang_rt_coro_root_frame");
    Coroutine* target = ctx->rt.coroutines.resolve(h);
    return ctx->rt.make_pointer(
        (target && target->root_frame()) ? target->root_frame()->frame_pointer() : PointerLayout{});
}

} // extern "C"
