#pragma once

#include <cstdint>
#include <span>

namespace reverSilly::Lang::Backend {

// Returns the compiled LLVM bitcode (`embedded_ops.bc` from `runtime/PureOps.cpp`)
// embedded inside `lang_compiler` when built with LANG_HAS_LLVM=1.
std::span<const uint8_t> embedded_pure_ops_bc();

} // namespace reverSilly::Lang::Backend
