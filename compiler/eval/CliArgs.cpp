#include "CliArgs.h"

#include <string>

namespace reverSilly::Lang::Eval {

void install_cli_args(Runtime::RuntimeContext& rt, const std::vector<std::string_view>& args) {
    uint8_t* const m = rt.mark();
    Runtime::FrameDesc* tmp = rt.active_coro->push_frame();
    Runtime::Value count_val = rt.push(rt.shapes.raw8_shape, static_cast<uint64_t>(args.size()));
    tmp->bind(rt.symbols.intern("count"), tmp->allocate_val(count_val.shape_addr, rt.bytes(count_val), false));

    for (size_t i = 0; i < args.size(); ++i) {
        Runtime::Value arg_val = rt.make_raw_bytes(args[i]);
        tmp->bind(rt.symbols.intern(std::to_string(i)), tmp->allocate_val(arg_val.shape_addr, rt.bytes(arg_val), false));
    }

    Runtime::PointerLayout slot_ptr = rt.active_coro->close_current_frame(rt.shapes, false);
    rt.current_frame()->bind(rt.symbols.intern("args"), slot_ptr);
    rt.reset(m);
}

void install_cli_args(Runtime::RuntimeContext& rt, int argc, const char* const* argv, int start_idx) {
    std::vector<std::string_view> args;
    if (argv && argc > start_idx) {
        args.reserve(static_cast<size_t>(argc - start_idx));
        for (int i = start_idx; i < argc; ++i) {
            args.emplace_back(argv[i] ? argv[i] : "");
        }
    }
    install_cli_args(rt, args);
}

} // namespace reverSilly::Lang::Eval
