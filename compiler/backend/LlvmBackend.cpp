#include "LlvmBackend.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(LANG_HAS_LLVM)

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <memory>
#include <mutex>
#include <optional>

#endif // defined(LANG_HAS_LLVM)

namespace reverSilly::Lang::Backend {

#if !defined(LANG_HAS_LLVM)

bool llvm_backend_available() noexcept {
    return false;
}

std::string llvm_backend_version() {
    return {};
}

LlvmEmitResult emit_llvm(const Ast::ExprPtr&, const LlvmEmitOptions&) {
    throw std::runtime_error(
        "LLVM backend is not enabled in this build (configure CMake with -DLANG_ENABLE_LLVM=ON)");
}

#else // defined(LANG_HAS_LLVM)

namespace {

void ensure_llvm_native_target_initialized() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
    });
}

// Compatibility helpers across LLVM 18–23 (LLVM 21 switched Triple parameters from StringRef to llvm::Triple).
const llvm::Target* lookup_target_compat(const llvm::Triple& triple, std::string& err) {
#if LLVM_VERSION_MAJOR >= 21
    return llvm::TargetRegistry::lookupTarget(triple, err);
#else
    return llvm::TargetRegistry::lookupTarget(triple.str(), err);
#endif
}

std::unique_ptr<llvm::TargetMachine> create_target_machine_compat(
    const llvm::Target* target,
    const llvm::Triple& triple,
    const llvm::TargetOptions& opt,
    std::optional<llvm::Reloc::Model> reloc) {
#if LLVM_VERSION_MAJOR >= 21
    return std::unique_ptr<llvm::TargetMachine>(
        target->createTargetMachine(triple, "generic", "", opt, reloc));
#else
    return std::unique_ptr<llvm::TargetMachine>(
        target->createTargetMachine(triple.str(), "generic", "", opt, reloc));
#endif
}

void set_module_triple_compat(llvm::Module& mod, const llvm::Triple& triple) {
#if LLVM_VERSION_MAJOR >= 21
    mod.setTargetTriple(triple);
#else
    mod.setTargetTriple(triple.str());
#endif
}

std::string normalize_arch(const llvm::Triple& triple) {
    switch (triple.getArch()) {
        case llvm::Triple::x86_64:  return "x86_64";
        case llvm::Triple::aarch64: return "aarch64";
        case llvm::Triple::riscv64: return "riscv64";
        default:                    return std::string(triple.getArchName());
    }
}

std::string normalize_os(const llvm::Triple& triple) {
    if (triple.isOSLinux())   return "linux";
    if (triple.isOSDarwin())  return "macos";
    if (triple.isOSWindows()) return "windows";
    return std::string(triple.getOSName());
}

std::string normalize_abi(const llvm::Triple& triple) {
    if (triple.isOSDarwin()) return "apple";
    if (triple.isKnownWindowsMSVCEnvironment()) return "msvc";
    if (triple.isMusl()) return "musl";
    if (triple.isGNUEnvironment()) return "gnu";
    return std::string(triple.getEnvironmentName());
}

std::string object_format_name(const llvm::Triple& triple) {
    switch (triple.getObjectFormat()) {
        case llvm::Triple::ELF:   return "elf";
        case llvm::Triple::MachO: return "macho";
        case llvm::Triple::COFF:  return "coff";
        case llvm::Triple::Wasm:  return "wasm";
        default:                  return "unknown";
    }
}

class MinimalLowerer {
public:
    MinimalLowerer(llvm::LLVMContext& ctx, llvm::Module& mod)
        : ctx_(ctx), mod_(mod), builder_(ctx),
          ptr_ty_(llvm::PointerType::getUnqual(ctx)),
          void_ty_(llvm::Type::getVoidTy(ctx)),
          i8_ty_(llvm::Type::getInt8Ty(ctx)),
          i32_ty_(llvm::Type::getInt32Ty(ctx)),
          i64_ty_(llvm::Type::getInt64Ty(ctx)) {}

    void emit_entry(const Ast::ExprPtr& root) {
        if (!root) {
            throw std::runtime_error("LlvmBackend: null AST root");
        }
        auto* fn_ty = llvm::FunctionType::get(ptr_ty_, {ptr_ty_}, false);
        auto* fn = llvm::Function::Create(
            fn_ty, llvm::Function::ExternalLinkage, "lang_user_main", &mod_);
        fn->getArg(0)->setName("ctx");
        rt_ctx_arg_ = fn->getArg(0);

        auto* entry_bb = llvm::BasicBlock::Create(ctx_, "entry", fn);
        builder_.SetInsertPoint(entry_bb);

        llvm::Value* result = lower_expr(root);
        builder_.CreateRet(result);
    }

private:
    llvm::FunctionCallee rt_fn(
        const char* name,
        llvm::Type* ret_ty,
        llvm::ArrayRef<llvm::Type*> param_tys) {
        auto* ft = llvm::FunctionType::get(ret_ty, param_tys, false);
        return mod_.getOrInsertFunction(name, ft);
    }

    llvm::Value* emit_bytes_global(const uint8_t* data, size_t len, const char* prefix) {
        llvm::ArrayRef<uint8_t> arr(data, len);
        auto* init = llvm::ConstantDataArray::get(ctx_, arr);
        auto* gv = new llvm::GlobalVariable(
            mod_, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init, prefix);
        gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        return gv;
    }

    llvm::Value* emit_make_sym(std::string_view text) {
        llvm::Value* str_ptr = emit_bytes_global(
            reinterpret_cast<const uint8_t*>(text.data()), text.size(), ".sym");
        auto callee = rt_fn("lang_rt_make_sym", ptr_ty_, {ptr_ty_, ptr_ty_, i64_ty_});
        return builder_.CreateCall(
            callee, {rt_ctx_arg_, str_ptr, llvm::ConstantInt::get(i64_ty_, text.size())});
    }

    void emit_val_free(llvm::Value* val) {
        auto callee = rt_fn("lang_rt_val_free", void_ty_, {ptr_ty_});
        builder_.CreateCall(callee, {val});
    }

    llvm::Value* lower_value(const Ast::AstValue& av) {
        return std::visit(
            [&](const auto& v) -> llvm::Value* {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, Ast::RawBytes>) {
                    const size_t n = v.bytes.size();
                    if (n == 0) {
                        auto callee = rt_fn("lang_rt_make_unit", ptr_ty_, {ptr_ty_});
                        return builder_.CreateCall(callee, {rt_ctx_arg_});
                    }
                    if (n == 1) {
                        auto callee = rt_fn("lang_rt_make_raw1", ptr_ty_, {ptr_ty_, i8_ty_});
                        return builder_.CreateCall(
                            callee, {rt_ctx_arg_, llvm::ConstantInt::get(i8_ty_, v.bytes[0])});
                    }
                    if (n == 4) {
                        uint32_t x = 0;
                        std::memcpy(&x, v.bytes.data(), 4);
                        auto callee = rt_fn("lang_rt_make_raw4", ptr_ty_, {ptr_ty_, i32_ty_});
                        return builder_.CreateCall(
                            callee, {rt_ctx_arg_, llvm::ConstantInt::get(i32_ty_, x)});
                    }
                    if (n == 8) {
                        uint64_t x = 0;
                        std::memcpy(&x, v.bytes.data(), 8);
                        auto callee = rt_fn("lang_rt_make_raw8", ptr_ty_, {ptr_ty_, i64_ty_});
                        return builder_.CreateCall(
                            callee, {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, x)});
                    }
                    llvm::Value* buf_ptr = emit_bytes_global(v.bytes.data(), n, ".raw");
                    auto callee = rt_fn("lang_rt_make_raw_bytes", ptr_ty_, {ptr_ty_, ptr_ty_, i64_ty_});
                    return builder_.CreateCall(
                        callee, {rt_ctx_arg_, buf_ptr, llvm::ConstantInt::get(i64_ty_, n)});
                } else if constexpr (std::is_same_v<T, Ast::SymbolVal>) {
                    return emit_make_sym(v.name);
                } else {
                    throw std::runtime_error(
                        "LlvmBackend (Step 0b): unsupported ValueExpr variant; full lowering lands in Step 0c");
                }
            },
            av.data);
    }

    llvm::Value* lower_expr(const Ast::ExprPtr& expr) {
        if (!expr) {
            throw std::runtime_error("LlvmBackend: null ExprPtr");
        }
        return std::visit(
            [&](const auto& node) -> llvm::Value* {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, Ast::WordExpr>) {
                    return emit_make_sym(node.text);
                } else if constexpr (std::is_same_v<T, Ast::ValueExpr>) {
                    return lower_value(node.value);
                } else if constexpr (std::is_same_v<T, Ast::SequenceExpr>) {
                    if (node.items.empty()) {
                        auto callee = rt_fn("lang_rt_make_unit", ptr_ty_, {ptr_ty_});
                        return builder_.CreateCall(callee, {rt_ctx_arg_});
                    }
                    llvm::Value* last = nullptr;
                    for (size_t i = 0; i < node.items.size(); ++i) {
                        llvm::Value* v = lower_expr(node.items[i]);
                        if (i + 1 < node.items.size()) {
                            emit_val_free(v);
                        } else {
                            last = v;
                        }
                    }
                    return last;
                } else if constexpr (std::is_same_v<T, Ast::BuiltinExpr>) {
                    throw std::runtime_error(
                        "LlvmBackend (Step 0b): BuiltinExpr lowering lands in Step 0c");
                }
            },
            expr->node);
    }

    llvm::LLVMContext& ctx_;
    llvm::Module& mod_;
    llvm::IRBuilder<> builder_;
    llvm::PointerType* ptr_ty_;
    llvm::Type* void_ty_;
    llvm::IntegerType* i8_ty_;
    llvm::IntegerType* i32_ty_;
    llvm::IntegerType* i64_ty_;
    llvm::Value* rt_ctx_arg_ = nullptr;
};

void run_opt_pipeline(llvm::Module& mod, llvm::TargetMachine* tm, uint8_t opt_level) {
    if (opt_level == 0) {
        return;
    }
    llvm::OptimizationLevel level = llvm::OptimizationLevel::O2;
    switch (opt_level) {
        case 1:  level = llvm::OptimizationLevel::O1; break;
        case 2:  level = llvm::OptimizationLevel::O2; break;
        case 3:  level = llvm::OptimizationLevel::O3; break;
        default:
            throw std::runtime_error(
                "LlvmBackend: invalid opt_level " + std::to_string(opt_level) + " (expected 0..3)");
    }

    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;

    llvm::PassBuilder pb(tm);
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    llvm::ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(level);
    mpm.run(mod, mam);
}

} // namespace

bool llvm_backend_available() noexcept {
    return true;
}

std::string llvm_backend_version() {
    return LLVM_VERSION_STRING;
}

LlvmEmitResult emit_llvm(const Ast::ExprPtr& ast, const LlvmEmitOptions& opts) {
    ensure_llvm_native_target_initialized();

    const std::string triple_str = opts.target_triple.empty()
        ? llvm::sys::getDefaultTargetTriple()
        : opts.target_triple;
    const llvm::Triple triple(llvm::Triple::normalize(triple_str));

    std::string target_err;
    const llvm::Target* target = lookup_target_compat(triple, target_err);
    if (!target) {
        throw std::runtime_error(
            "LlvmBackend: failed to lookup target '" + triple.str() + "': " + target_err);
    }

    llvm::TargetOptions target_opts;
    auto tm = create_target_machine_compat(target, triple, target_opts, llvm::Reloc::PIC_);
    if (!tm) {
        throw std::runtime_error(
            "LlvmBackend: failed to create TargetMachine for '" + triple.str() + "'");
    }

    llvm::LLVMContext ctx;
    llvm::Module mod("lang_aot_module", ctx);
    set_module_triple_compat(mod, triple);
    mod.setDataLayout(tm->createDataLayout());

    MinimalLowerer lowerer(ctx, mod);
    lowerer.emit_entry(ast);

    std::string verify_err;
    llvm::raw_string_ostream verify_os(verify_err);
    if (llvm::verifyModule(mod, &verify_os)) {
        verify_os.flush();
        throw std::runtime_error("LlvmBackend: LLVM module verification failed:\n" + verify_err);
    }

    run_opt_pipeline(mod, tm.get(), opts.opt_level);

    LlvmEmitResult res;
    res.kind = opts.kind;
    res.triple = triple.str();
    res.arch = normalize_arch(triple);
    res.os = normalize_os(triple);
    res.abi = normalize_abi(triple);

    if (opts.kind == LlvmEmitKind::Ir) {
        std::string ir_text;
        llvm::raw_string_ostream ir_os(ir_text);
        mod.print(ir_os, nullptr);
        ir_os.flush();
        res.format = "llvm_ir";
        res.bytes.assign(
            reinterpret_cast<const uint8_t*>(ir_text.data()),
            reinterpret_cast<const uint8_t*>(ir_text.data()) + ir_text.size());
        return res;
    }

    llvm::SmallVector<char, 0> obj_buf;
    llvm::raw_svector_ostream obj_os(obj_buf);
    llvm::legacy::PassManager codegen_pm;
    if (tm->addPassesToEmitFile(codegen_pm, obj_os, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        throw std::runtime_error(
            "LlvmBackend: TargetMachine cannot emit object file for '" + triple.str() + "'");
    }
    codegen_pm.run(mod);

    res.format = object_format_name(triple);
    res.bytes.assign(
        reinterpret_cast<const uint8_t*>(obj_buf.data()),
        reinterpret_cast<const uint8_t*>(obj_buf.data()) + obj_buf.size());
    return res;
}

#endif // defined(LANG_HAS_LLVM)

} // namespace reverSilly::Lang::Backend
