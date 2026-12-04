#include "eval/Capabilities.h"
#include "eval/Evaluator.h"
#include "parser/Layer0.h"
#include "runtime/Profiler.h"
#include "runtime/Runtime.h"

#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

int main(int argc, char** argv) {
    reverSilly::Lang::Runtime::Profiler::SummaryGuard _profile_guard;
    if (argc < 2) {
        std::cerr << "Usage: lang <entry.lang> [args...]\n";
        return 1;
    }

    const std::string path = argv[1];
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        std::cerr << "lang: failed to open '" << path << "'\n";
        return 1;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string source = oss.str();

    std::vector<std::string_view> cli_args;
    cli_args.reserve(static_cast<size_t>(argc - 2));
    for (int i = 2; i < argc; ++i) {
        cli_args.emplace_back(argv[i]);
    }

    auto parse_env_stack = [](const char* name, size_t fallback) -> size_t {
        const char* val = std::getenv(name);
        if (!val || *val == '\0') return fallback;
        char* end = nullptr;
        unsigned long long parsed = std::strtoull(val, &end, 10);
        if (!end || *end != '\0' || parsed == 0) {
            throw std::runtime_error(std::string(name) + " must be a positive integer");
        }
        return static_cast<size_t>(parsed);
    };

    try {
        const size_t frame_bytes = parse_env_stack(
            "LANG_FRAME_STACK_BYTES", reverSilly::Lang::Utility::VirtualStack::kDefaultReserveBytes);
        const size_t scratch_bytes = parse_env_stack(
            "LANG_SCRATCH_STACK_BYTES", reverSilly::Lang::Utility::VirtualStack::kDefaultReserveBytes);
        reverSilly::Lang::Runtime::RuntimeContext rt(frame_bytes, scratch_bytes);
        reverSilly::Lang::Eval::install_all_capabilities(rt);
        reverSilly::Lang::Eval::install_cli_args(rt, cli_args);
        reverSilly::Lang::Eval::Evaluator ev(rt);
        reverSilly::Lang::Parser::Frontend fe;

        auto ast = fe.parse(source);
        (void)ev.run(ast);
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "lang error: " << ex.what() << "\n";
        return 1;
    }
}
