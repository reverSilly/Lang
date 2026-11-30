#include "runtime/AotBridge.h"

#include <exception>
#include <iostream>

// Defined by the AOT-compiled user object file (`app.o`).
extern "C" LangVal* lang_user_main(LangRtCtx* ctx);

int main(int argc, char** argv) {
    LangRtCtx* ctx = nullptr;
    try {
        ctx = lang_rt_ctx_create(argc, argv);
        LangVal* res = lang_user_main(ctx);
        int rc = lang_rt_extract_exit_code(ctx, res);
        lang_rt_val_free(res);
        lang_rt_ctx_destroy(ctx);
        return rc;
    } catch (const std::exception& ex) {
        std::cerr << "lang aot runtime error: " << ex.what() << "\n";
        if (ctx) {
            lang_rt_ctx_destroy(ctx);
        }
        return 1;
    }
}
