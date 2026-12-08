#include "CliArgs.h"

#include <stdexcept>
#include <string>

namespace reverSilly::Lang::Runtime {

void install_cli_args(RuntimeContext& rt, const std::vector<std::string_view>& args) {
    rt.cli_args.clear();
    rt.cli_args.reserve(args.size());
    for (std::string_view a : args) {
        rt.cli_args.emplace_back(a);
    }
}

void install_cli_args(RuntimeContext& rt, int argc, const char* const* argv, int start_idx) {
    std::vector<std::string_view> args;
    if (argv && argc > start_idx) {
        args.reserve(static_cast<size_t>(argc - start_idx));
        for (int i = start_idx; i < argc; ++i) {
            args.emplace_back(argv[i] ? argv[i] : "");
        }
    }
    install_cli_args(rt, args);
}

Value RuntimeContext::cli_arg_at(uint64_t index) {
    if (index >= cli_args.size()) {
        throw std::runtime_error(
            "cli.at: index " + std::to_string(index) +
            " out of bounds (count = " + std::to_string(cli_args.size()) + ")");
    }
    return make_raw_bytes(cli_args[static_cast<size_t>(index)]);
}

} // namespace reverSilly::Lang::Runtime
