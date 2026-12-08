#pragma once

#include "Runtime.h"

#include <string_view>
#include <vector>

namespace reverSilly::Lang::Runtime {

// Store process CLI arguments on RuntimeContext (queried via RuntimeIntrinsicKind::CliArgCount/CliArgAt;
// does NOT inject any implicit bindings into root #this).
void install_cli_args(RuntimeContext& rt, const std::vector<std::string_view>& args);
void install_cli_args(RuntimeContext& rt, int argc, const char* const* argv, int start_idx = 0);

} // namespace reverSilly::Lang::Runtime
