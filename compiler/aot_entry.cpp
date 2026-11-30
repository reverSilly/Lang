#include "runtime/AotBridge.h"

#include <cstdint>

// Defined by the AOT-compiled user object file (`app.o`).
extern "C" reverSilly::Lang::Runtime::Value lang_user_main(LangRtCtx* ctx, uint8_t* out_is_break);

int main(int argc, char** argv) {
    LangRtCtx* ctx = lang_rt_ctx_create(argc, argv);
    uint8_t is_break = 0;
    reverSilly::Lang::Runtime::Value res = lang_user_main(ctx, &is_break);
    int rc = lang_rt_extract_exit_code(ctx, res);
    lang_rt_ctx_destroy(ctx);
    return rc;
}
