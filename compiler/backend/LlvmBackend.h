#pragma once

#include "../ast/Ast.h"
#include "../utility/VirtualStack.h"

#include <cstdint>
#include <string>
#include <vector>

namespace reverSilly::Lang::Opt {
struct ConstPropAnalysis;
}

namespace reverSilly::Lang::Backend {

enum class LlvmEmitKind : uint8_t {
    Ir,
    Object,
};

struct LlvmEmitOptions {
    LlvmEmitKind kind = LlvmEmitKind::Object;
    std::string target_triple; // Empty means host default target triple.
    uint8_t opt_level = 0;     // 0, 1, 2, or 3.
    uint64_t frame_bytes = Utility::VirtualStack::kDefaultReserveBytes;
    uint64_t scratch_bytes = Utility::VirtualStack::kDefaultReserveBytes;
};

struct LlvmEmitResult {
    LlvmEmitKind kind = LlvmEmitKind::Object;
    std::string format; // "llvm_ir", "elf", "macho", "coff", or "unknown"
    std::string triple;
    std::string arch;
    std::string os;
    std::string abi;
    std::vector<uint8_t> bytes;
};

// Returns true when built with -DLANG_ENABLE_LLVM=ON (or AUTO with LLVM >= 18 found).
bool llvm_backend_available() noexcept;

// Returns the linked LLVM version string (e.g. "18.1.3" or "21.1.0"), or empty if disabled.
std::string llvm_backend_version();

// Lowers a standalone Core AST into LLVM IR text or a relocatable native object file (.o)
// exporting `extern "C" LangVal* lang_user_main(LangRtCtx*)`.
// When `analysis != nullptr`, `analysis->analyzed_root` must equal `ast.get()` and enables
// static-frame / constprop-driven specialization; when `analysis == nullptr`, lowers purely
// dynamically without running any hidden analysis pass (RFC-010 §5.1).
LlvmEmitResult emit_llvm(const Ast::ExprPtr& ast,
                         const LlvmEmitOptions& opts = {},
                         const Opt::ConstPropAnalysis* analysis = nullptr);

} // namespace reverSilly::Lang::Backend
