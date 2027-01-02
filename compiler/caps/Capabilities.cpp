#include "Capabilities.h"

#include <stdexcept>

namespace reverSilly::Lang::Caps {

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
    return rt.as<Runtime::SymbolId>(v);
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
    return rt.symbols.name(rt.as<Runtime::SymbolId>(v));
}

uint64_t StructView::shape_addr(std::string_view name) const {
    Runtime::Value v = value(name);
    if (v.shape_addr != rt.shapes.pointer_shape) {
        throw std::runtime_error(
            std::string(ctx) + ": field '" + std::string(name) + "' must be Pointer(Shape) (got " +
            rt.describe_shape(v.shape_addr) + ")");
    }
    auto sp = rt.as<Runtime::PointerLayout>(v);
    if (!rt.shapes.is_valid_shape_ptr(sp)) {
        throw std::runtime_error(
            std::string(ctx) + ": field '" + std::string(name) +
            "' must be a valid Pointer(Shape) in ShapeArena");
    }
    return sp.addr;
}

uint64_t StructView::u64(std::string_view name) const {
    return rt.as<uint64_t>(value(name));
}

uint8_t StructView::u8(std::string_view name) const {
    return rt.as<uint8_t>(value(name));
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
    auto b = rt.bytes(v);
    return std::vector<uint8_t>(b.begin(), b.end());
}

std::string StructView::string_bytes(std::string_view name) const {
    std::vector<uint8_t> raw = raw_bytes(name);
    return std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
}

StructView frame_view(Runtime::RuntimeContext& rt, std::string_view ctx) {
    Runtime::FrameDesc* f = rt.current_frame();
    return StructView{rt, f ? f->frame_pointer(rt.shapes) : Runtime::PointerLayout{}, ctx};
}

Runtime::Value make_sym(Runtime::RuntimeContext& rt, std::string_view name) {
    return rt.make_symbol(rt.symbols.intern(name));
}

std::vector<Runtime::Value> read_positional(Runtime::RuntimeContext& rt) {
    Runtime::FrameDesc* f = rt.current_frame();
    std::vector<Runtime::Value> out;
    for (size_t i = 0;; ++i) {
        Runtime::SymbolId sym = rt.symbols.intern(std::to_string(i));
        Runtime::PointerLayout p = f->field(sym);
        if (p.is_null()) break;
        out.push_back(rt.deref(p));
    }
    return out;
}

Runtime::Value build_struct(
    Runtime::RuntimeContext& rt,
    const std::vector<std::pair<std::string_view, Runtime::Value>>& fields) {
    std::vector<Runtime::ShapeArena::FieldSpec> specs;
    specs.reserve(fields.size());
    for (const auto& [name, val] : fields) {
        specs.push_back({rt.symbols.intern(name), val.shape_addr, 0});
    }
    uint64_t sh_addr = rt.shapes.intern_struct_auto(specs);
    const auto* sl = reinterpret_cast<const Runtime::ShapeLayout*>(sh_addr);
    if (sl->size == 0) {
        return Runtime::Value{sh_addr, nullptr};
    }
    uint8_t* dst = rt.scratch().alloc(sl->size, sl->align);
    std::memset(dst, 0, sl->size);
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto* fsl = fields[i].second.shape();
        if (fsl && fsl->size > 0) {
            const Runtime::PointerLayout pl = sl->fields.get(specs[i].sym);
            if (pl.is_null()) {
                throw std::runtime_error("build_struct: missing interned field offset");
            }
            std::memcpy(dst + pl.addr, fields[i].second.ptr, fsl->size);
        }
    }
    return Runtime::Value{sh_addr, dst};
}

Runtime::Value native_proto(
    Runtime::RuntimeContext& rt, std::string name, std::function<Runtime::Value(Runtime::RuntimeContext&)> fn) {
    uint64_t addr = rt.prototypes.create_native(
        std::move(name), [fn = std::move(fn)](Runtime::RuntimeContext& r) {
            return Runtime::EvalOutcome{fn(r), false};
        });
    return rt.make_proto(addr);
}

} // namespace CapabilitiesDetail

namespace {

void mount_capabilities(
    Runtime::RuntimeContext& rt,
    const std::vector<std::pair<std::string_view, Runtime::Value>>& modules) {
    Runtime::Value capabilities_obj = CapabilitiesDetail::build_struct(rt, modules);
    Runtime::FrameDesc* root = rt.current_frame();
    Runtime::PointerLayout slot_ptr = root->allocate_val(capabilities_obj.shape_addr, rt.bytes(capabilities_obj), false);
    root->bind(rt.symbols.intern("capabilities"), slot_ptr);
    rt.scratch().clear();
}

} // namespace

namespace {
std::vector<std::pair<std::string_view, Runtime::Value>> tier1_modules(Runtime::RuntimeContext& rt) {
    using namespace CapabilitiesDetail;
    return {
        {"constants", build_constants_module(rt)},
        {"field_map", build_field_map_module(rt)},
        {"shapes", build_shapes_module(rt)},
        {"symbols", build_symbols_module(rt)},
        {"cli", build_cli_module(rt)},
        {"intrinsics", build_intrinsics_module(rt)},
    };
}
} // namespace

void install_runtime_capabilities(Runtime::RuntimeContext& rt) {
    mount_capabilities(rt, tier1_modules(rt));
}

void install_runtime_with_ffi(Runtime::RuntimeContext& rt) {
    auto mods = tier1_modules(rt);
    mods.emplace_back("ffi", CapabilitiesDetail::build_ffi_module(rt));
    mount_capabilities(rt, mods);
}

void install_all_capabilities(Runtime::RuntimeContext& rt) {
    using namespace CapabilitiesDetail;
    auto mods = tier1_modules(rt);
    mods.emplace_back("ffi", build_ffi_module(rt));
    mods.emplace_back("ast", build_ast_module(rt));
    mods.emplace_back("syntax", build_syntax_module(rt));
    mods.emplace_back("opt", build_opt_module(rt));
    mods.emplace_back("backends", build_backends_module(rt));
    mods.emplace_back("io", build_io_module(rt));
    mount_capabilities(rt, mods);
}

} // namespace reverSilly::Lang::Caps
