#pragma once

#include "../runtime/Runtime.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Caps {

// Stateless capability installers (zero hidden host state).
//   - install_runtime_capabilities: Tier 1 only (constants, field_map, shapes, symbols, intrinsics, cli)
//   - install_runtime_with_ffi:     Tier 1 + Tier 2 (adds ffi)
//   - install_all_capabilities:     Tier 1 + Tier 2 + Tier 3 (adds ast, syntax, opt, backends, temporary io)
void install_runtime_capabilities(Runtime::RuntimeContext& rt);
void install_runtime_with_ffi(Runtime::RuntimeContext& rt);
void install_all_capabilities(Runtime::RuntimeContext& rt);

namespace CapabilitiesDetail {

// Lightweight non-owning view over an open frame (#this) or closed struct PointerLayout.
// Provides typed & optional field readers without copying parent structs.
struct StructView {
    Runtime::RuntimeContext& rt;
    Runtime::PointerLayout ptr;
    std::string_view ctx;

    std::optional<Runtime::PointerLayout> try_field_ptr(std::string_view name) const noexcept;
    Runtime::PointerLayout field_ptr(std::string_view name) const;
    std::optional<StructView> try_struct(std::string_view name) const;
    StructView require_struct(std::string_view name) const;

    Runtime::Value value(std::string_view name) const;
    Runtime::SymbolId symbol(std::string_view name) const;
    std::string_view symbol_name(std::string_view name) const;
    std::optional<std::string_view> try_symbol_name(std::string_view name) const;
    uint64_t shape_addr(std::string_view name) const;
    uint64_t u64(std::string_view name) const;
    uint8_t u8(std::string_view name) const;
    bool flag(std::string_view name) const;
    std::vector<uint8_t> raw_bytes(std::string_view name) const;
    std::string string_bytes(std::string_view name) const;
};

StructView frame_view(Runtime::RuntimeContext& rt, std::string_view ctx = "capabilities");
Runtime::Value make_sym(Runtime::RuntimeContext& rt, std::string_view name);

std::vector<Runtime::Value> read_positional(Runtime::RuntimeContext& rt);
Runtime::Value build_struct(
    Runtime::RuntimeContext& rt,
    const std::vector<std::pair<std::string_view, Runtime::Value>>& fields);
Runtime::Value native_proto(Runtime::RuntimeContext& rt, std::string name, std::function<Runtime::Value(Runtime::RuntimeContext&)> fn);

// Tier 1: Core Factories & Reflection (CoreCaps.cpp)
Runtime::Value build_constants_module(Runtime::RuntimeContext& rt);
Runtime::Value build_field_map_module(Runtime::RuntimeContext& rt);
Runtime::Value build_shapes_module(Runtime::RuntimeContext& rt);
Runtime::Value build_symbols_module(Runtime::RuntimeContext& rt);
Runtime::Value build_cli_module(Runtime::RuntimeContext& rt);
Runtime::Value build_intrinsics_module(Runtime::RuntimeContext& rt);

// Tier 2: Unified Declarative FFI (FfiCaps.cpp)
Runtime::Value build_ffi_module(Runtime::RuntimeContext& rt);

// Tier 3: Compiler Frontend & Backends (CompilerCaps.cpp)
Runtime::Value build_ast_module(Runtime::RuntimeContext& rt);
Runtime::Value build_syntax_module(Runtime::RuntimeContext& rt);
Runtime::Value build_opt_module(Runtime::RuntimeContext& rt);
Runtime::Value build_backends_module(Runtime::RuntimeContext& rt);
Runtime::Value build_io_module(Runtime::RuntimeContext& rt);

} // namespace CapabilitiesDetail

} // namespace reverSilly::Lang::Caps
