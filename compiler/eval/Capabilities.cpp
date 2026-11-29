#include "Capabilities.h"

#include <stdexcept>

namespace reverSilly::Lang::Eval {

namespace CapabilitiesDetail {

std::optional<Runtime::PointerLayout> StructView::try_field_ptr(std::string_view name) const noexcept {
    Runtime::PointerLayout fp = rt.field(ptr, rt.symbols.intern(name));
    if (fp.is_null()) {
        return std::nullopt;
    }
    return fp;
}

Runtime::PointerLayout StructView::field_ptr(std::string_view name) const {
    auto fp = try_field_ptr(name);
    if (!fp) {
        throw std::runtime_error(
            std::string(ctx) + ": missing required field '" + std::string(name) + "'");
    }
    return *fp;
}

std::optional<StructView> StructView::try_struct(std::string_view name) const {
    auto fp = try_field_ptr(name);
    if (!fp) {
        return std::nullopt;
    }
    return StructView{rt, *fp, ctx};
}

StructView StructView::require_struct(std::string_view name) const {
    return StructView{rt, field_ptr(name), ctx};
}

Runtime::Value StructView::value(std::string_view name) const {
    return rt.deref(field_ptr(name));
}

Runtime::SymbolId StructView::symbol(std::string_view name) const {
    Runtime::Value v = value(name);
    if (v.shape_addr != rt.shapes.symbol_shape) {
        throw std::runtime_error(
            std::string(ctx) + ": field '" + std::string(name) + "' must be Symbol (got " +
            rt.describe_shape(v.shape_addr) + ")");
    }
    return v.as_pod<Runtime::SymbolId>();
}

std::string_view StructView::symbol_name(std::string_view name) const {
    return rt.symbols.name(symbol(name));
}

std::optional<std::string_view> StructView::try_symbol_name(std::string_view name) const {
    auto fp = try_field_ptr(name);
    if (!fp) {
        return std::nullopt;
    }
    Runtime::Value v = rt.deref(*fp);
    if (v.shape_addr != rt.shapes.symbol_shape) {
        throw std::runtime_error(
            std::string(ctx) + ": field '" + std::string(name) + "' must be Symbol (got " +
            rt.describe_shape(v.shape_addr) + ")");
    }
    return rt.symbols.name(v.as_pod<Runtime::SymbolId>());
}

uint64_t StructView::shape_addr(std::string_view name) const {
    Runtime::Value v = value(name);
    if (v.shape_addr != rt.shapes.pointer_shape) {
        throw std::runtime_error(
            std::string(ctx) + ": field '" + std::string(name) + "' must be Pointer(Shape) (got " +
            rt.describe_shape(v.shape_addr) + ")");
    }
    auto sp = v.as_pod<Runtime::PointerLayout>();
    if (sp.shape_ptr != rt.shapes.shape_meta || sp.addr == 0 || !rt.shapes.owns(sp.addr)) {
        throw std::runtime_error(
            std::string(ctx) + ": field '" + std::string(name) +
            "' must be a valid Pointer(Shape) in ShapeArena");
    }
    return sp.addr;
}

uint64_t StructView::u64(std::string_view name) const {
    return value(name).as_pod<uint64_t>();
}

uint8_t StructView::u8(std::string_view name) const {
    return value(name).as_pod<uint8_t>();
}

bool StructView::flag(std::string_view name) const {
    return u8(name) != 0;
}

std::vector<uint8_t> StructView::raw_bytes(std::string_view name) const {
    Runtime::Value v = value(name);
    const auto* sl = v.shape();
    if (!sl || !sl->is_leaf() || sl->align != 1) {
        throw std::runtime_error(
            std::string(ctx) + ": field '" + std::string(name) +
            "' must be a RawBytes leaf value (align = 1, got " +
            rt.describe_shape(v.shape_addr) + ")");
    }
    return std::move(v.bytes);
}

std::string StructView::string_bytes(std::string_view name) const {
    std::vector<uint8_t> raw = raw_bytes(name);
    return std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
}

StructView frame_view(Evaluator& ev, std::string_view ctx) {
    Runtime::ConstructingFrame* f = ev.rt.current_frame();
    return StructView{ev.rt, f ? f->frame_pointer() : Runtime::PointerLayout{}, ctx};
}

Runtime::Value make_sym(Runtime::RuntimeContext& rt, std::string_view name) {
    return rt.make_symbol(rt.symbols.intern(name));
}

Runtime::Value read_field(Evaluator& ev, std::string_view name) {
    return frame_view(ev, "capability").value(name);
}

std::vector<uint8_t> read_raw_bytes(Evaluator& ev, std::string_view name) {
    return frame_view(ev, "capabilities").raw_bytes(name);
}

std::vector<Runtime::Value> read_positional(Evaluator& ev) {
    Runtime::ConstructingFrame* f = ev.rt.current_frame();
    std::vector<Runtime::Value> out;
    for (size_t i = 0;; ++i) {
        Runtime::SymbolId sym = ev.rt.symbols.intern(std::to_string(i));
        Runtime::PointerLayout p = f->field(sym);
        if (p.is_null()) break;
        out.push_back(ev.rt.deref(p));
    }
    return out;
}

Runtime::Value build_struct(
    Runtime::RuntimeContext& rt,
    const std::vector<std::pair<std::string_view, Runtime::Value>>& fields) {
    Runtime::ConstructingFrame tmp;
    for (const auto& [name, val] : fields) {
        Runtime::FrameSlot* slot = tmp.allocate_val(val, false);
        tmp.bind(rt.symbols.intern(name), slot->pointer());
    }
    return tmp.close_and_flatten(rt.shapes);
}

Runtime::Value native_proto(Runtime::RuntimeContext& rt, std::string name, Runtime::NativeFn fn) {
    uint64_t addr = rt.prototypes.create_native(std::move(name), std::move(fn));
    return rt.make_proto(addr);
}

} // namespace CapabilitiesDetail

namespace {

void mount_capabilities(
    Runtime::RuntimeContext& rt,
    const std::vector<std::pair<std::string_view, Runtime::Value>>& modules) {
    Runtime::Value capabilities_obj = CapabilitiesDetail::build_struct(rt, modules);
    Runtime::ConstructingFrame* root = rt.current_frame();
    Runtime::FrameSlot* slot = root->allocate_val(capabilities_obj, false);
    root->bind(rt.symbols.intern("capabilities"), slot->pointer());
}

} // namespace

void install_runtime_capabilities(Runtime::RuntimeContext& rt) {
    using namespace CapabilitiesDetail;
    mount_capabilities(rt, {
        {"constants", build_constants_module(rt)},
        {"field_map", build_field_map_module(rt)},
        {"shapes", build_shapes_module(rt)},
        {"symbols", build_symbols_module(rt)},
        {"intrinsics", build_intrinsics_module(rt)},
    });
}

void install_runtime_with_ffi(Runtime::RuntimeContext& rt) {
    using namespace CapabilitiesDetail;
    mount_capabilities(rt, {
        {"constants", build_constants_module(rt)},
        {"field_map", build_field_map_module(rt)},
        {"shapes", build_shapes_module(rt)},
        {"symbols", build_symbols_module(rt)},
        {"intrinsics", build_intrinsics_module(rt)},
        {"ffi", build_ffi_module(rt)},
    });
}

void install_all_capabilities(Runtime::RuntimeContext& rt) {
    using namespace CapabilitiesDetail;
    mount_capabilities(rt, {
        {"constants", build_constants_module(rt)},
        {"field_map", build_field_map_module(rt)},
        {"shapes", build_shapes_module(rt)},
        {"symbols", build_symbols_module(rt)},
        {"intrinsics", build_intrinsics_module(rt)},
        {"ffi", build_ffi_module(rt)},
        {"ast", build_ast_module(rt)},
        {"syntax", build_syntax_module(rt)},
        {"backends", build_backends_module(rt)},
        {"io", build_io_module(rt)},
    });
}

} // namespace reverSilly::Lang::Eval
