#include "runtime/AotBridge.h"

#include <cstdint>

// Defined by the AOT-compiled user object file (`app.o`).
extern "C" const uint64_t lang_root_frame_bytes;
extern "C" const uint64_t lang_root_scratch_bytes;
extern "C" reverSilly::Lang::Runtime::Value lang_user_main(LangRtCtx* ctx, uint8_t* out_is_break);

int main(int argc, char** argv) {
    LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(
        argc, argv, lang_root_frame_bytes, lang_root_scratch_bytes);
    uint8_t is_break = 0;
    reverSilly::Lang::Runtime::Value res = lang_user_main(ctx, &is_break);
    int rc = lang_rt_extract_exit_code(ctx, res);
    lang_rt_ctx_destroy(ctx);
    return rc;
}
