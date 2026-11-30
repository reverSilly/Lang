#include "AotBridge.h"

#include "../eval/CliArgs.h"
#include "../eval/Evaluator.h"
#include "Runtime.h"

#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace reverSilly::Lang::Runtime;
using namespace reverSilly::Lang::Eval;

struct LangRtCtx {
    RuntimeContext rt;
    Evaluator ev;

    LangRtCtx() : rt(), ev(rt) {}
};

struct LangVal {
    Value v;
};

namespace {

LangVal* box_val(Value v) {
    return new LangVal{std::move(v)};
}

const Value& unbox_const(const LangVal* v, const char* fn_name) {
    if (!v) {
        throw std::runtime_error(std::string(fn_name) + ": null LangVal");
    }
    return v->v;
}

void expect_shape(RuntimeContext& rt, const Value& v, uint64_t expected, const char* msg) {
    if (v.shape_addr != expected) {
        throw std::runtime_error(std::string(msg) + " (got " + rt.describe_shape(v.shape_addr) + ")");
    }
}

struct AotBreakSignal {
    Value value;
};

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

int lang_rt_extract_exit_code(LangRtCtx* ctx, const LangVal* val) {
    if (!ctx || !val) return 0;
    const Value& v = val->v;
    RuntimeContext& rt = ctx->rt;

    auto low_byte = [&](uint64_t shape_addr, size_t offset) -> int {
        if (shape_addr == rt.shapes.raw1_shape && offset + 1 <= v.bytes.size()) {
            uint8_t x = 0; std::memcpy(&x, v.bytes.data() + offset, 1);
            return static_cast<int>(x);
        }
        if (shape_addr == rt.shapes.raw2_shape && offset + 2 <= v.bytes.size()) {
            uint16_t x = 0; std::memcpy(&x, v.bytes.data() + offset, 2);
            return static_cast<int>(x & 0xFFu);
        }
        if (shape_addr == rt.shapes.raw4_shape && offset + 4 <= v.bytes.size()) {
            uint32_t x = 0; std::memcpy(&x, v.bytes.data() + offset, 4);
            return static_cast<int>(x & 0xFFu);
        }
        if (shape_addr == rt.shapes.raw8_shape && offset + 8 <= v.bytes.size()) {
            uint64_t x = 0; std::memcpy(&x, v.bytes.data() + offset, 8);
            return static_cast<int>(x & 0xFFu);
        }
        return -1;
    };
    if (int r = low_byte(v.shape_addr, 0); r >= 0) return r;
    if (const auto* sl = v.shape()) {
        const SymbolId raw_sym = rt.symbols.intern("__raw");
        const PointerLayout rel = FieldMapArena::get(sl->fields, raw_sym);
        if (!rel.is_null()) {
            if (int r = low_byte(rel.shape_ptr, static_cast<size_t>(rel.addr)); r >= 0) return r;
        }
    }
    return 0;
}

void lang_rt_val_free(LangVal* val) {
    delete val;
}

LangVal* lang_rt_make_unit(LangRtCtx* ctx) {
    return box_val(ctx->rt.make_unit());
}

LangVal* lang_rt_make_raw1(LangRtCtx* ctx, uint8_t v) {
    return box_val(Value::from_pod<uint8_t>(ctx->rt.shapes.raw1_shape, v));
}

LangVal* lang_rt_make_raw4(LangRtCtx* ctx, uint32_t v) {
    return box_val(Value::from_pod<uint32_t>(ctx->rt.shapes.raw4_shape, v));
}

LangVal* lang_rt_make_raw8(LangRtCtx* ctx, uint64_t v) {
    return box_val(Value::from_pod<uint64_t>(ctx->rt.shapes.raw8_shape, v));
}

LangVal* lang_rt_make_sym(LangRtCtx* ctx, const char* name, uint64_t len) {
    std::string_view sv(name ? name : "", static_cast<size_t>(len));
    return box_val(ctx->rt.make_symbol(ctx->rt.symbols.intern(sv)));
}

LangVal* lang_rt_make_raw_bytes(LangRtCtx* ctx, const uint8_t* data, uint64_t len) {
    return box_val(ctx->rt.make_raw_bytes(data, len));
}

uint8_t lang_rt_val_as_bool(const LangVal* val) {
    const Value& v = unbox_const(val, "lang_rt_val_as_bool");
    if (v.bytes.size() != 1) {
        throw std::runtime_error("lang_rt_val_as_bool: expected 1-byte raw1 condition");
    }
    return v.as_pod<uint8_t>() != 0 ? 1 : 0;
}

uint64_t lang_rt_val_as_u64(const LangVal* val) {
    const Value& v = unbox_const(val, "lang_rt_val_as_u64");
    return v.as_pod<uint64_t>();
}

LangVal* lang_rt_this(LangRtCtx* ctx) {
    ConstructingFrame* frame = ctx->rt.current_frame();
    return box_val(ctx->rt.make_pointer(frame ? frame->frame_pointer() : PointerLayout{}));
}

LangVal* lang_rt_parent(LangRtCtx* ctx, const LangVal* ptr_val) {
    const Value& pv = unbox_const(ptr_val, "lang_rt_parent");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.pointer_shape, "#parent: argument must be a Pointer");
    ConstructingFrame* target = ctx->rt.find_open_frame(pv.as_pod<PointerLayout>());
    return box_val(ctx->rt.make_pointer(
        (target && target->parent) ? target->parent->frame_pointer() : PointerLayout{}));
}

LangVal* lang_rt_field(LangRtCtx* ctx, const LangVal* ptr_val, const LangVal* sym_val) {
    const Value& pv = unbox_const(ptr_val, "lang_rt_field");
    const Value& sv = unbox_const(sym_val, "lang_rt_field");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.pointer_shape, "#field: arg 0 must be a Pointer");
    expect_shape(ctx->rt, sv, ctx->rt.shapes.symbol_shape, "#field: arg 1 must be a Symbol");
    return box_val(ctx->rt.make_pointer(
        ctx->rt.field(pv.as_pod<PointerLayout>(), sv.as_pod<SymbolId>())));
}

LangVal* lang_rt_shape(LangRtCtx* ctx, const LangVal* val) {
    const Value& v = unbox_const(val, "lang_rt_shape");
    if (!v.shape()) {
        throw std::runtime_error("#shape: value has null shape");
    }
    return box_val(ctx->rt.make_pointer(PointerLayout{v.shape_addr, ctx->rt.shapes.shape_meta, 0}));
}

LangVal* lang_rt_alloc(LangRtCtx* ctx, const LangVal* shape_ptr_val, uint8_t is_mut) {
    const Value& spv = unbox_const(shape_ptr_val, "lang_rt_alloc");
    expect_shape(ctx->rt, spv, ctx->rt.shapes.pointer_shape, "#allocate: arg 0 must be Pointer(Shape)");
    const auto sp = spv.as_pod<PointerLayout>();
    if (sp.shape_ptr != ctx->rt.shapes.shape_meta || sp.addr == 0 || !ctx->rt.shapes.owns(sp.addr)) {
        throw std::runtime_error("#allocate: arg 0 must be a valid Pointer(Shape) in ShapeArena");
    }
    FrameSlot* slot = ctx->rt.current_frame()->allocate(sp.addr, is_mut != 0);
    return box_val(ctx->rt.make_pointer(slot->pointer()));
}

LangVal* lang_rt_alloc_val(LangRtCtx* ctx, const LangVal* val, uint8_t is_mut) {
    const Value& v = unbox_const(val, "lang_rt_alloc_val");
    FrameSlot* slot = ctx->rt.current_frame()->allocate_val(v, is_mut != 0);
    return box_val(ctx->rt.make_pointer(slot->pointer()));
}

void lang_rt_touch(LangRtCtx* ctx, const LangVal* ptr_val) {
    const Value& pv = unbox_const(ptr_val, "lang_rt_touch");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.pointer_shape, "#touch: argument must be a Pointer");
    ctx->rt.current_frame()->touch(pv.as_pod<PointerLayout>());
}

LangVal* lang_rt_bind(LangRtCtx* ctx, const LangVal* sym_val, const LangVal* ptr_val) {
    const Value& sv = unbox_const(sym_val, "lang_rt_bind");
    const Value& pv = unbox_const(ptr_val, "lang_rt_bind");
    expect_shape(ctx->rt, sv, ctx->rt.shapes.symbol_shape, "#bind: arg 0 must be a Symbol");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.pointer_shape, "#bind: arg 1 must be a Pointer");
    bool ok = ctx->rt.current_frame()->bind(sv.as_pod<SymbolId>(), pv.as_pod<PointerLayout>());
    return box_val(Value::from_pod<uint8_t>(ctx->rt.shapes.raw1_shape, ok ? 1 : 0));
}

void lang_rt_drop(LangRtCtx* ctx, const LangVal* ptr_val) {
    const Value& pv = unbox_const(ptr_val, "lang_rt_drop");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.pointer_shape, "#drop: argument must be a Pointer");
    ctx->rt.current_frame()->drop_in_chain(pv.as_pod<PointerLayout>());
}

LangVal* lang_rt_deref(LangRtCtx* ctx, const LangVal* ptr_val) {
    const Value& pv = unbox_const(ptr_val, "lang_rt_deref");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.pointer_shape, "#deref: argument must be a Pointer");
    return box_val(ctx->rt.deref(pv.as_pod<PointerLayout>()));
}

void lang_rt_write(LangRtCtx* ctx, const LangVal* dst_ptr_val, const LangVal* val) {
    const Value& dpv = unbox_const(dst_ptr_val, "lang_rt_write");
    const Value& v = unbox_const(val, "lang_rt_write");
    expect_shape(ctx->rt, dpv, ctx->rt.shapes.pointer_shape, "#write: arg 0 must be a Pointer");
    const auto dst = dpv.as_pod<PointerLayout>();
    if (!dst.is_null() && dst.shape_ptr != 0 && dst.shape_ptr != v.shape_addr) {
        throw std::runtime_error(
            "#write: shape mismatch (destination expects " + ctx->rt.describe_shape(dst.shape_ptr) +
            ", got " + ctx->rt.describe_shape(v.shape_addr) + ")");
    }
    ctx->rt.write(dst, v);
}

LangVal* lang_rt_register_aot_proto(LangRtCtx* ctx, const char* name, LangAotProtoFn fn) {
    if (!fn) {
        throw std::runtime_error("lang_rt_register_aot_proto: null function pointer");
    }
    std::string label = name ? std::string(name) : std::string("aot_proto");
    uint64_t addr = ctx->rt.prototypes.create_native(
        std::move(label),
        [ctx, fn](Evaluator&) -> Value {
            LangVal* raw = fn(ctx);
            if (!raw) {
                return ctx->rt.make_unit();
            }
            Value out = std::move(raw->v);
            delete raw;
            return out;
        });
    return box_val(ctx->rt.make_proto(addr));
}

LangVal* lang_rt_eval_proto(LangRtCtx* ctx, const LangVal* proto_val) {
    const Value& pv = unbox_const(proto_val, "lang_rt_eval_proto");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.prototype_shape, "#evaluate: argument must be a Prototype");
    return box_val(ctx->ev.eval_proto_sync(pv.as_pod<uint64_t>()));
}

LangVal* lang_rt_block(LangRtCtx* ctx, const LangVal* proto_val, uint8_t is_mut) {
    const Value& pv = unbox_const(proto_val, "lang_rt_block");
    expect_shape(ctx->rt, pv, ctx->rt.shapes.prototype_shape, "#block: first argument must be a Prototype");
    uint64_t proto_addr = pv.as_pod<uint64_t>();

    ctx->rt.active_coro->push_frame();
    Value result_val;
    try {
        (void)ctx->ev.eval_proto_sync(proto_addr);
        result_val = ctx->rt.active_coro->current_frame()->close_and_flatten(ctx->rt.shapes);
    } catch (AotBreakSignal& sig) {
        result_val = std::move(sig.value);
    } catch (...) {
        ctx->rt.active_coro->pop_frame();
        throw;
    }
    ctx->rt.active_coro->pop_frame();

    FrameSlot* slot = ctx->rt.active_coro->current_frame()->allocate_val(result_val, is_mut != 0);
    return box_val(ctx->rt.make_pointer(slot->pointer()));
}

void lang_rt_break(LangVal* val) {
    Value out;
    if (val) {
        out = std::move(val->v);
        delete val;
    }
    throw AotBreakSignal{std::move(out)};
}

} // extern "C"
