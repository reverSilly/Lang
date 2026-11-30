#include "CliArgs.h"

#include <string>

namespace reverSilly::Lang::Eval {

void install_cli_args(Runtime::RuntimeContext& rt, const std::vector<std::string_view>& args) {
    const uint64_t m = rt.mark();
    Runtime::ConstructingFrame tmp;
    Runtime::Value count_val = rt.push(rt.shapes.raw8_shape, static_cast<uint64_t>(args.size()));
    Runtime::FrameSlot* count_slot = tmp.allocate_val(count_val.shape_addr, rt.bytes(count_val), false);
    tmp.bind(rt.symbols.intern("count"), count_slot->pointer());

    for (size_t i = 0; i < args.size(); ++i) {
        Runtime::Value arg_val = rt.make_raw_bytes(args[i]);
        Runtime::FrameSlot* arg_slot = tmp.allocate_val(arg_val.shape_addr, rt.bytes(arg_val), false);
        tmp.bind(rt.symbols.intern(std::to_string(i)), arg_slot->pointer());
    }

    Runtime::ConstructingFrame* root = rt.current_frame();
    Runtime::FrameSlot* slot = tmp.close_into(*root, rt.shapes, false);
    root->bind(rt.symbols.intern("args"), slot->pointer());
    rt.reset(m);
}

} // namespace reverSilly::Lang::Eval
