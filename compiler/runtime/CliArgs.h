#pragma once

#include "Runtime.h"

#include <string_view>
#include <vector>

namespace reverSilly::Lang::Runtime {

// Bind CLI arguments as a pure immutable struct `args` in root #this:
//   args { count: raw8 (u64), 0: RawBytes, 1: RawBytes, ... }
void install_cli_args(RuntimeContext& rt, const std::vector<std::string_view>& args);
void install_cli_args(RuntimeContext& rt, int argc, const char* const* argv, int start_idx = 0);

} // namespace reverSilly::Lang::Runtime
