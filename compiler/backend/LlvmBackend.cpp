#include "LlvmBackend.h"
#include "../analysis/StaticAnalysis.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(LANG_HAS_LLVM)

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Constants.h>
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
#include <unordered_map>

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

class HybridLowerer {
public:
    HybridLowerer(llvm::LLVMContext& ctx, llvm::Module& mod)
        : ctx_(ctx), mod_(mod), builder_(ctx),
          ptr_ty_(llvm::PointerType::getUnqual(ctx)),
          void_ty_(llvm::Type::getVoidTy(ctx)),
          i8_ty_(llvm::Type::getInt8Ty(ctx)),
          i16_ty_(llvm::Type::getInt16Ty(ctx)),
          i32_ty_(llvm::Type::getInt32Ty(ctx)),
          i64_ty_(llvm::Type::getInt64Ty(ctx)),
          f32_ty_(llvm::Type::getFloatTy(ctx)),
          f64_ty_(llvm::Type::getDoubleTy(ctx)),
          lang_val_ty_(llvm::StructType::create(ctx, {i64_ty_, i64_ty_}, "LangVal")) {}

    void emit_entry(const Ast::ExprPtr& root) {
        if (!root) {
            throw std::runtime_error("LlvmBackend: null AST root");
        }
        analysis_ = Analysis::analyze_ast(root);

        // Create module-private constant table placeholders & init function upfront.
        // Replaced with exact-sized [K x i64] / [TOTAL_BYTES x i8] globals after lowering.
        const_ctx_gv_ = new llvm::GlobalVariable(
            mod_, ptr_ty_, false, llvm::GlobalValue::InternalLinkage,
            llvm::ConstantPointerNull::get(ptr_ty_), ".lang_const_ctx");
        const_shapes_gv_ = new llvm::GlobalVariable(
            mod_, i64_ty_, false, llvm::GlobalValue::InternalLinkage, nullptr, ".lang_const_shapes.tmp");
        const_data_gv_ = new llvm::GlobalVariable(
            mod_, i8_ty_, false, llvm::GlobalValue::InternalLinkage, nullptr, ".lang_const_data.tmp");
        const_init_fn_ = llvm::Function::Create(
            llvm::FunctionType::get(void_ty_, {ptr_ty_}, false),
            llvm::GlobalValue::InternalLinkage, "lang_module_const_init", &mod_);
        const_init_fn_->getArg(0)->setName("ctx");

        llvm::Function* main_fn = create_proto_fn("lang_user_main", llvm::Function::ExternalLinkage);
        {
            FnScopeGuard guard(*this, main_fn);

            // Idempotent module-level constant interning guard (safe for repeated calls & dynamic loading)
            llvm::Value* cur_ctx = builder_.CreateLoad(ptr_ty_, const_ctx_gv_, "const.ctx");
            llvm::Value* need_init = builder_.CreateICmpNE(cur_ctx, rt_ctx_arg_, "const.need_init");
            auto* init_bb = llvm::BasicBlock::Create(ctx_, "const.init", main_fn);
            auto* ready_bb = llvm::BasicBlock::Create(ctx_, "const.ready", main_fn);
            builder_.CreateCondBr(need_init, init_bb, ready_bb);

            builder_.SetInsertPoint(init_bb);
            builder_.CreateCall(const_init_fn_, {rt_ctx_arg_});
            builder_.CreateStore(rt_ctx_arg_, const_ctx_gv_);
            builder_.CreateBr(ready_bb);

            builder_.SetInsertPoint(ready_bb);

            llvm::Value* result = lower_expr(root);
            if (result != nullptr && !builder_.GetInsertBlock()->getTerminator()) {
                emit_return(0, result);
            }
        }

        finalize_const_table_and_emit_init();
    }

private:
    struct StaticSlotInfo {
        int32_t sym_id = 0;
        int32_t shape_id = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        llvm::AllocaInst* data_alloca = nullptr;
        llvm::AllocaInst* shape_alloca = nullptr;
        llvm::Type* scalar_ty = nullptr;
    };

    struct ActiveStaticFrame {
        int32_t frame_id = 0;
        llvm::BasicBlock* exit_bb = nullptr;
        llvm::PHINode* exit_phi = nullptr;
        std::unordered_map<int32_t, StaticSlotInfo> slots;
        std::unordered_map<std::string, int32_t> sym_name_to_id;
    };

    struct FnScopeGuard {
        HybridLowerer& self;
        llvm::BasicBlock* saved_bb;
        llvm::Value* saved_ctx;
        llvm::Value* saved_brk_out;
        llvm::Value* saved_sub_brk;
        llvm::Value* saved_mark;
        llvm::Function* saved_fn;
        std::vector<ActiveStaticFrame> saved_static_frames;
        std::unordered_set<uint64_t> saved_inline_protos;

        FnScopeGuard(HybridLowerer& s, llvm::Function* fn)
            : self(s),
              saved_bb(s.builder_.GetInsertBlock()),
              saved_ctx(s.rt_ctx_arg_),
              saved_brk_out(s.out_is_break_arg_),
              saved_sub_brk(s.sub_brk_slot_),
              saved_mark(s.entry_mark_),
              saved_fn(s.current_fn_),
              saved_static_frames(std::move(s.active_static_frames_)),
              saved_inline_protos(std::move(s.active_inline_protos_)) {
            self.active_static_frames_.clear();
            self.active_inline_protos_.clear();
            self.current_fn_ = fn;
            self.rt_ctx_arg_ = fn->getArg(0);
            self.out_is_break_arg_ = fn->getArg(1);

            auto* entry_bb = llvm::BasicBlock::Create(self.ctx_, "entry", fn);
            self.builder_.SetInsertPoint(entry_bb);
            self.builder_.CreateStore(llvm::ConstantInt::get(self.i8_ty_, 0), self.out_is_break_arg_);
            self.sub_brk_slot_ = self.builder_.CreateAlloca(self.i8_ty_, nullptr, "sub.brk");
            self.entry_mark_ = self.builder_.CreateCall(
                self.rt_fn("lang_rt_scratch_mark", self.i64_ty_, {self.ptr_ty_}),
                {self.rt_ctx_arg_});
        }

        ~FnScopeGuard() {
            if (saved_bb) {
                self.builder_.SetInsertPoint(saved_bb);
            }
            self.rt_ctx_arg_ = saved_ctx;
            self.out_is_break_arg_ = saved_brk_out;
            self.sub_brk_slot_ = saved_sub_brk;
            self.entry_mark_ = saved_mark;
            self.current_fn_ = saved_fn;
            self.active_static_frames_ = std::move(saved_static_frames);
            self.active_inline_protos_ = std::move(saved_inline_protos);
        }
    };

    struct ConstInitScopeGuard {
        HybridLowerer& self;
        llvm::BasicBlock* saved_bb;
        llvm::Value* saved_ctx;
        llvm::Value* saved_brk_out;
        llvm::Value* saved_sub_brk;
        llvm::Value* saved_mark;
        llvm::Function* saved_fn;

        ConstInitScopeGuard(HybridLowerer& s, llvm::Function* fn)
            : self(s),
              saved_bb(s.builder_.GetInsertBlock()),
              saved_ctx(s.rt_ctx_arg_),
              saved_brk_out(s.out_is_break_arg_),
              saved_sub_brk(s.sub_brk_slot_),
              saved_mark(s.entry_mark_),
              saved_fn(s.current_fn_) {
            self.current_fn_ = fn;
            self.rt_ctx_arg_ = fn->getArg(0);
            self.out_is_break_arg_ = nullptr;
            self.sub_brk_slot_ = nullptr;
            self.entry_mark_ = nullptr;
            auto* entry_bb = llvm::BasicBlock::Create(self.ctx_, "entry", fn);
            self.builder_.SetInsertPoint(entry_bb);
        }

        ~ConstInitScopeGuard() {
            if (saved_bb) {
                self.builder_.SetInsertPoint(saved_bb);
            }
            self.rt_ctx_arg_ = saved_ctx;
            self.out_is_break_arg_ = saved_brk_out;
            self.sub_brk_slot_ = saved_sub_brk;
            self.entry_mark_ = saved_mark;
            self.current_fn_ = saved_fn;
        }
    };

    llvm::Function* create_proto_fn(const std::string& name, llvm::GlobalValue::LinkageTypes linkage) {
        auto* fn_ty = llvm::FunctionType::get(lang_val_ty_, {ptr_ty_, ptr_ty_}, false);
        auto* fn = llvm::Function::Create(fn_ty, linkage, name, &mod_);
        fn->getArg(0)->setName("ctx");
        fn->getArg(1)->setName("out_is_break");
        return fn;
    }



    void emit_return(uint8_t is_break, llvm::Value* val) {
        llvm::Value* committed = builder_.CreateCall(
            rt_fn("lang_rt_scratch_commit", lang_val_ty_, {ptr_ty_, i64_ty_, lang_val_ty_}),
            {rt_ctx_arg_, entry_mark_, val});
        builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, is_break), out_is_break_arg_);
        builder_.CreateRet(committed);
    }

    llvm::Function* emit_function(
        const std::string& name,
        llvm::GlobalValue::LinkageTypes linkage,
        const Ast::ExprPtr& body) {
        llvm::Function* fn = create_proto_fn(name, linkage);
        FnScopeGuard guard(*this, fn);
        llvm::Value* result = lower_expr(body);
        if (result != nullptr && !builder_.GetInsertBlock()->getTerminator()) {
            emit_return(0, result);
        }
        return fn;
    }

    llvm::IntegerType* int_ty_for_width(uint8_t width) {
        switch (width) {
            case 1: return i8_ty_;
            case 2: return i16_ty_;
            case 4: return i32_ty_;
            case 8: return i64_ty_;
            default:
                throw std::runtime_error("LlvmBackend: unsupported integer byte width " + std::to_string(width));
        }
    }

    llvm::Type* float_ty_for_width(uint8_t width) {
        switch (width) {
            case 4: return f32_ty_;
            case 8: return f64_ty_;
            default:
                throw std::runtime_error("LlvmBackend: unsupported float byte width " + std::to_string(width));
        }
    }

    llvm::AllocaInst* create_entry_alloca(llvm::Type* ty, const char* name) {
        llvm::IRBuilder<> eb(&current_fn_->getEntryBlock(), current_fn_->getEntryBlock().begin());
        return eb.CreateAlloca(ty, nullptr, name);
    }

    llvm::FunctionCallee rt_fn(
        const char* name,
        llvm::Type* ret_ty,
        llvm::ArrayRef<llvm::Type*> param_tys) {
        auto* ft = llvm::FunctionType::get(ret_ty, param_tys, false);
        return mod_.getOrInsertFunction(name, ft);
    }

    static void append_len_str(std::string& out, std::string_view s) {
        out += std::to_string(s.size());
        out.push_back(':');
        out.append(s.data(), s.size());
        out.push_back(';');
    }

    uint64_t intern_struct_key(const std::string& key) {
        auto [it, inserted] = intern_key_id_.emplace(key, next_struct_id_);
        if (inserted) {
            ++next_struct_id_;
        }
        return it->second;
    }

    uint64_t shape_struct_id(const Ast::AstShape& s) {
        return static_cast<uint64_t>(analysis_.shapes.intern(s));
    }

    static std::string intrinsic_spec_key(const Ast::AstIntrinsicSpec& spec) {
        return std::visit(
            [](const auto& op) -> std::string {
                using T = std::decay_t<decltype(op)>;
                std::string k;
                if constexpr (std::is_same_v<T, Ast::AstIntBinOp>) {
                    k = "IB:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.lhs);
                    append_len_str(k, op.rhs);
                } else if constexpr (std::is_same_v<T, Ast::AstIntUnaryOp>) {
                    k = "IU:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.src);
                } else if constexpr (std::is_same_v<T, Ast::AstFloatBinOp>) {
                    k = "FB:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.lhs);
                    append_len_str(k, op.rhs);
                } else if constexpr (std::is_same_v<T, Ast::AstCastOp>) {
                    k = "CA:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" +
                        std::to_string(op.from_width) + ":" + std::to_string(op.to_width) + ":";
                    append_len_str(k, op.src);
                } else if constexpr (std::is_same_v<T, Ast::AstCmpOp>) {
                    k = "CM:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.lhs);
                    append_len_str(k, op.rhs);
                } else if constexpr (std::is_same_v<T, Ast::AstRuntimeOp>) {
                    k = "RT:" + std::to_string(static_cast<uint8_t>(op.op));
                }
                return k;
            },
            spec);
    }

    uint64_t value_struct_id(const Ast::AstValue& av) {
        std::string key = std::visit(
            [&](const auto& v) -> std::string {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, Ast::RawBytes>) {
                    std::string k = "RV:" + std::to_string(v.align) + ":" + std::to_string(v.bytes.size()) + ":";
                    k.append(reinterpret_cast<const char*>(v.bytes.data()), v.bytes.size());
                    return k;
                } else if constexpr (std::is_same_v<T, Ast::SymbolVal>) {
                    std::string k = "SV:";
                    append_len_str(k, v.name);
                    return k;
                } else if constexpr (std::is_same_v<T, Ast::ShapeVal>) {
                    return "SHV:" + std::to_string(shape_struct_id(v.shape));
                } else if constexpr (std::is_same_v<T, Ast::AstProtoVal>) {
                    return "PV:" + std::to_string(expr_struct_id(v.ast));
                } else if constexpr (std::is_same_v<T, Ast::IntrinsicVal>) {
                    return "IV:" + intrinsic_spec_key(v.spec);
                } else if constexpr (std::is_same_v<T, Ast::FfiExternVal>) {
                    std::string k = "FE:";
                    append_len_str(k, v.lib_name);
                    append_len_str(k, v.symbol_name);
                    k += std::to_string(shape_struct_id(v.args)) + ":" + std::to_string(shape_struct_id(v.ret)) + ":";
                    append_len_str(k, v.cc);
                    return k;
                } else if constexpr (std::is_same_v<T, Ast::FfiBindPtrVal>) {
                    std::string k = "FB:";
                    append_len_str(k, v.fn_slot);
                    k += std::to_string(shape_struct_id(v.args)) + ":" + std::to_string(shape_struct_id(v.ret)) + ":";
                    append_len_str(k, v.cc);
                    return k;
                } else if constexpr (std::is_same_v<T, Ast::StructVal>) {
                    std::string k = "ST:" + std::to_string(v.size) + ":" + std::to_string(v.align) + ":" +
                                    std::to_string(v.fields.size()) + ":";
                    for (const auto& f : v.fields) {
                        append_len_str(k, f.name);
                        k += std::to_string(f.offset) + ":" + std::to_string(f.mutability) + ":" +
                             std::to_string(value_struct_id(f.value)) + ",";
                    }
                    return k;
                }
            },
            av.data);
        return intern_struct_key(key);
    }

    uint64_t expr_struct_id(const Ast::ExprPtr& expr) {
        if (!expr) {
            return 0;
        }
        if (auto it = expr_ptr_id_.find(expr.get()); it != expr_ptr_id_.end()) {
            return it->second;
        }
        std::string key = std::visit(
            [&](const auto& node) -> std::string {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, Ast::ValueExpr>) {
                    return "EV:" + std::to_string(value_struct_id(node.value));
                } else if constexpr (std::is_same_v<T, Ast::BuiltinExpr>) {
                    std::string k = "EB:" + std::to_string(static_cast<uint8_t>(node.kind)) + ":" +
                                    std::to_string(node.args.size()) + ":";
                    for (const auto& a : node.args) {
                        k += std::to_string(expr_struct_id(a));
                        k.push_back(',');
                    }
                    return k;
                } else if constexpr (std::is_same_v<T, Ast::SequenceExpr>) {
                    std::string k = "ES:" + std::to_string(node.items.size()) + ":";
                    for (const auto& it : node.items) {
                        k += std::to_string(expr_struct_id(it));
                        k.push_back(',');
                    }
                    return k;
                }
            },
            expr->node);
        uint64_t id = intern_struct_key(key);
        expr_ptr_id_.emplace(expr.get(), id);
        return id;
    }

    llvm::Value* emit_bytes_global(const uint8_t* data, size_t len, const char* prefix) {
        if (len == 0) {
            return llvm::ConstantPointerNull::get(ptr_ty_);
        }
        std::string key(reinterpret_cast<const char*>(data), len);
        if (auto it = bytes_global_cache_.find(key); it != bytes_global_cache_.end()) {
            return it->second;
        }
        llvm::ArrayRef<uint8_t> arr(data, len);
        auto* init = llvm::ConstantDataArray::get(ctx_, arr);
        auto* gv = new llvm::GlobalVariable(
            mod_, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init, prefix);
        gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        bytes_global_cache_.emplace(std::move(key), gv);
        return gv;
    }

    llvm::Value* emit_cstr_global(std::string_view text, const char* prefix) {
        std::string key(text);
        if (auto it = cstr_global_cache_.find(key); it != cstr_global_cache_.end()) {
            return it->second;
        }
        auto* init = llvm::ConstantDataArray::getString(
            ctx_, llvm::StringRef(text.data(), text.size()), /*AddNull=*/true);
        auto* gv = new llvm::GlobalVariable(
            mod_, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init, prefix);
        gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        cstr_global_cache_.emplace(std::move(key), gv);
        return gv;
    }

    llvm::Value* make_lang_val(llvm::Value* shape_addr, llvm::Value* offset) {
        llvm::Value* v = llvm::UndefValue::get(lang_val_ty_);
        v = builder_.CreateInsertValue(v, shape_addr, {0});
        v = builder_.CreateInsertValue(v, offset, {1});
        return v;
    }

    llvm::Value* scratch_base_ptr() {
        return builder_.CreateCall(rt_fn("lang_rt_scratch_base", ptr_ty_, {ptr_ty_}), {rt_ctx_arg_});
    }

    llvm::Value* scratch_data_ptr(llvm::Value* offset) {
        return builder_.CreateInBoundsGEP(i8_ty_, scratch_base_ptr(), offset);
    }

    llvm::Value* emit_read_scalar(llvm::Value* val, llvm::Type* ty) {
        llvm::Value* off = builder_.CreateExtractValue(val, {1});
        llvm::Value* ptr = scratch_data_ptr(off);
        return builder_.CreateLoad(ty, ptr);
    }

    llvm::Value* emit_push_scalar(llvm::Value* shape_addr, llvm::Value* scalar_val, uint64_t size, uint64_t align) {
        llvm::Value* off = builder_.CreateCall(
            rt_fn("lang_rt_scratch_alloc", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
            {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
        llvm::Value* ptr = scratch_data_ptr(off);
        builder_.CreateStore(scalar_val, ptr);
        return make_lang_val(shape_addr, off);
    }

    llvm::Value* emit_push_bytes(llvm::Value* shape_addr, llvm::Value* src_ptr, uint64_t size, uint64_t align) {
        llvm::Value* off = builder_.CreateCall(
            rt_fn("lang_rt_scratch_push", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_}),
            {rt_ctx_arg_, src_ptr, llvm::ConstantInt::get(i64_ty_, size), llvm::ConstantInt::get(i64_ty_, align)});
        return make_lang_val(shape_addr, off);
    }

    llvm::Value* emit_shape_for_raw_width(uint8_t width) {
        const char* fn_name = nullptr;
        switch (width) {
            case 1: fn_name = "lang_rt_shape_raw1"; break;
            case 2: fn_name = "lang_rt_shape_raw2"; break;
            case 4: fn_name = "lang_rt_shape_raw4"; break;
            case 8: fn_name = "lang_rt_shape_raw8"; break;
            default:
                throw std::runtime_error("LlvmBackend: unsupported raw width " + std::to_string(width));
        }
        return builder_.CreateCall(rt_fn(fn_name, i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
    }

    struct ConstRawSpec { uint64_t size = 0; uint64_t align = 1; };
    struct ConstSymSpec { std::string name; };
    struct ConstShapeSpec { Ast::AstShape shape; };
    struct ConstProtoSpec { llvm::Function* fn = nullptr; };
    struct ConstRuntimeIntrSpec { Ast::RuntimeIntrinsicKind op; };
    struct ConstFfiExternSpec { std::string lib, sym, cc; Ast::AstShape args, ret; };
    struct ConstFfiBindPtrSpec { std::string fn_slot, cc; Ast::AstShape args, ret; };
    struct ConstStructFieldRef { std::string name; uint64_t offset = 0; uint8_t mutability = 0; uint32_t child_id = 0; };
    struct ConstStructSpec { uint64_t size = 0; uint64_t align = 1; std::vector<ConstStructFieldRef> fields; };

    using ConstSpec = std::variant<
        ConstRawSpec,
        ConstSymSpec,
        ConstShapeSpec,
        ConstProtoSpec,
        ConstRuntimeIntrSpec,
        ConstFfiExternSpec,
        ConstFfiBindPtrSpec,
        ConstStructSpec>;

    struct ConstEntry {
        uint32_t id = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        uint64_t data_off = 0;
        bool is_rodata = false;
        llvm::Value* rodata_ptr = nullptr;
        ConstSpec spec;
    };

    static uint64_t align_up(uint64_t off, uint64_t align) {
        const uint64_t a = (align == 0) ? 1 : align;
        return (off + a - 1) & ~(a - 1);
    }

    uint32_t register_const_entry(
        uint64_t struct_id,
        uint64_t size,
        uint64_t align,
        bool is_rodata,
        llvm::Value* rodata_ptr,
        ConstSpec spec) {
        const uint32_t cid = static_cast<uint32_t>(const_entries_.size());
        const uint64_t eff_align = (align == 0) ? 1 : align;
        uint64_t data_off = 0;
        if (!is_rodata && size > 0) {
            const_data_size_ = align_up(const_data_size_, eff_align);
            data_off = const_data_size_;
            const_data_size_ += size;
            if (eff_align > const_data_max_align_) {
                const_data_max_align_ = eff_align;
            }
        }
        const_entries_.push_back(ConstEntry{cid, size, eff_align, data_off, is_rodata, rodata_ptr, std::move(spec)});
        const_id_by_struct_id_.emplace(struct_id, cid);
        return cid;
    }

    llvm::Value* emit_load_const(uint32_t cid) {
        const ConstEntry& e = const_entries_[cid];
        llvm::Value* sh_ptr = builder_.CreateInBoundsGEP(
            i64_ty_, const_shapes_gv_, llvm::ConstantInt::get(i64_ty_, cid));
        llvm::Value* sh = builder_.CreateLoad(i64_ty_, sh_ptr, "const.sh");
        if (e.size == 0) {
            return make_lang_val(sh, llvm::ConstantInt::get(i64_ty_, 0));
        }
        llvm::Value* src_ptr = e.is_rodata
            ? e.rodata_ptr
            : builder_.CreateInBoundsGEP(i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, e.data_off));
        return emit_push_bytes(sh, src_ptr, e.size, e.align);
    }

    uint32_t intern_const_unit() {
        Ast::AstValue uv(Ast::RawBytes{1, {}});
        return intern_const_value(uv);
    }

    uint32_t intern_const_sym(std::string_view text) {
        Ast::AstValue sv(Ast::SymbolVal{std::string(text)});
        return intern_const_value(sv);
    }

    llvm::Value* emit_make_unit() {
        return emit_load_const(intern_const_unit());
    }

    llvm::Value* emit_make_sym(std::string_view text) {
        return emit_load_const(intern_const_sym(text));
    }

    void emit_trap_if(llvm::Value* cond_i1, const char* msg) {
        auto* trap_bb = llvm::BasicBlock::Create(ctx_, "trap", current_fn_);
        auto* ok_bb = llvm::BasicBlock::Create(ctx_, "ok", current_fn_);
        builder_.CreateCondBr(cond_i1, trap_bb, ok_bb);

        builder_.SetInsertPoint(trap_bb);
        llvm::Value* msg_ptr = emit_cstr_global(msg, ".trap");
        builder_.CreateCall(rt_fn("lang_rt_trap", void_ty_, {ptr_ty_}), {msg_ptr});
        builder_.CreateUnreachable();

        builder_.SetInsertPoint(ok_bb);
    }

    llvm::Value* emit_builtin_shape_addr(int32_t shape_id) {
        switch (shape_id) {
            case Analysis::SH_UNIT:      return builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_RAW1:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw1", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_RAW2:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw2", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_RAW4:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw4", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_RAW8:      return builder_.CreateCall(rt_fn("lang_rt_shape_raw8", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_SYMBOL:    return builder_.CreateCall(rt_fn("lang_rt_shape_symbol", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_POINTER:   return builder_.CreateCall(rt_fn("lang_rt_shape_pointer", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_PROTOTYPE: return builder_.CreateCall(rt_fn("lang_rt_shape_proto", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case Analysis::SH_HANDLE:    return builder_.CreateCall(rt_fn("lang_rt_shape_handle", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            default:                     return nullptr;
        }
    }

    struct StaticFieldTarget {
        StaticSlotInfo* root_slot = nullptr;
        uint64_t byte_offset = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        bool is_whole_slot = true;
        int32_t leaf_shape_id = 0; // 1..9 if sub-field has known builtin shape
    };

    struct StaticFallthroughField {
        int32_t sym_id = 0;
        std::string name;
        uint64_t offset = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        uint8_t mutability = 0;
    };

    struct StaticFallthroughPlan {
        bool valid = false;
        uint64_t total_size = 0;
        uint64_t total_align = 1;
        std::vector<StaticFallthroughField> fields;
    };

    llvm::Type* scalar_ty_for_builtin_shape(int32_t shape_id) const {
        switch (shape_id) {
            case Analysis::SH_RAW1:      return i8_ty_;
            case Analysis::SH_RAW2:      return i16_ty_;
            case Analysis::SH_RAW4:
            case Analysis::SH_SYMBOL:    return i32_ty_;
            case Analysis::SH_RAW8:
            case Analysis::SH_PROTOTYPE:
            case Analysis::SH_HANDLE:    return i64_ty_;
            default:                     return nullptr;
        }
    }

    const StaticSlotInfo* find_current_static_slot_by_name(std::string_view slot_name) const {
        if (active_static_frames_.empty()) return nullptr;
        const auto& cur = active_static_frames_.back();
        auto nit = cur.sym_name_to_id.find(std::string(slot_name));
        if (nit == cur.sym_name_to_id.end()) return nullptr;
        auto sit = cur.slots.find(nit->second);
        return (sit != cur.slots.end()) ? &sit->second : nullptr;
    }

    void emit_store_static_slot(const StaticSlotInfo& slot, llvm::Value* lang_val) {
        if (slot.size == 0) return;
        llvm::Value* sh = builder_.CreateExtractValue(lang_val, {0});
        builder_.CreateStore(sh, slot.shape_alloca);
        if (slot.scalar_ty) {
            llvm::Value* sv = emit_read_scalar(lang_val, slot.scalar_ty);
            builder_.CreateStore(sv, slot.data_alloca);
        } else {
            llvm::Value* off = builder_.CreateExtractValue(lang_val, {1});
            llvm::Value* src_ptr = scratch_data_ptr(off);
            builder_.CreateMemCpy(
                slot.data_alloca, llvm::MaybeAlign(static_cast<unsigned>(slot.align)),
                src_ptr, llvm::MaybeAlign(1),
                llvm::ConstantInt::get(i64_ty_, slot.size));
        }
    }

    llvm::Value* emit_load_static_slot(const StaticSlotInfo& slot) {
        if (slot.size == 0) {
            return emit_make_unit();
        }
        llvm::Value* sh = builder_.CreateLoad(i64_ty_, slot.shape_alloca);
        if (slot.scalar_ty) {
            llvm::Value* sv = builder_.CreateLoad(slot.scalar_ty, slot.data_alloca);
            return emit_push_scalar(sh, sv, slot.size, slot.align);
        }
        return emit_push_bytes(sh, slot.data_alloca, slot.size, slot.align);
    }

    llvm::Value* emit_make_raw1(uint8_t v) {
        Ast::RawBytes rb;
        rb.align = 1;
        rb.bytes = {v};
        return emit_load_const(intern_const_value(Ast::AstValue(std::move(rb))));
    }

    void emit_break_current(llvm::Value* val) {
        if (!active_static_frames_.empty()) {
            auto& cur = active_static_frames_.back();
            llvm::BasicBlock* from_bb = builder_.GetInsertBlock();
            cur.exit_phi->addIncoming(val, from_bb);
            builder_.CreateBr(cur.exit_bb);
            return;
        }
        emit_return(1, val);
    }

    llvm::Value* emit_read_slot_val(std::string_view slot_name) {
        if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
            return emit_load_static_slot(*slot);
        }
        llvm::Value* self_ptr = builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
        llvm::Value* sym_val = emit_make_sym(slot_name);
        llvm::Value* f_ptr = builder_.CreateCall(
            rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
            {rt_ctx_arg_, self_ptr, sym_val});
        return builder_.CreateCall(
            rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
            {rt_ctx_arg_, f_ptr});
    }

    llvm::Value* emit_read_slot_scalar(std::string_view slot_name, llvm::Type* ty) {
        if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
            if (slot->data_alloca) {
                return builder_.CreateLoad(ty, slot->data_alloca);
            }
        }
        return emit_read_scalar(emit_read_slot_val(slot_name), ty);
    }

    llvm::Value* emit_read_slot_data_ptr(std::string_view slot_name) {
        if (const StaticSlotInfo* slot = find_current_static_slot_by_name(slot_name)) {
            if (slot->data_alloca) {
                return slot->data_alloca;
            }
        }
        llvm::Value* v = emit_read_slot_val(slot_name);
        return scratch_data_ptr(builder_.CreateExtractValue(v, {1}));
    }

    llvm::Function* get_or_emit_ast_proto_fn(const Ast::ExprPtr& ast) {
        const uint64_t body_id = expr_struct_id(ast);
        if (auto it = ast_proto_fn_cache_.find(body_id); it != ast_proto_fn_cache_.end()) {
            return it->second;
        }
        // Forward-declare and insert into cache BEFORE lowering body so self- and
        // mutual-recursive monomorphic calls resolve cleanly without infinite recursion.
        std::string fn_name = "lang_proto_" + std::to_string(proto_counter_++);
        llvm::Function* pfn = create_proto_fn(fn_name, llvm::Function::InternalLinkage);
        ast_proto_fn_cache_.emplace(body_id, pfn);
        {
            FnScopeGuard guard(*this, pfn);
            llvm::Value* result = lower_expr(ast);
            if (result != nullptr && !builder_.GetInsertBlock()->getTerminator()) {
                emit_return(0, result);
            }
        }
        return pfn;
    }

    llvm::Function* resolve_direct_proto_fn(int32_t proto_id) {
        if (proto_id <= 0 || static_cast<size_t>(proto_id) >= analysis_.proto_val_by_id.size()) {
            return nullptr;
        }
        const Ast::AstValue* av = analysis_.proto_val_by_id[static_cast<size_t>(proto_id)];
        if (!av) return nullptr;
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
            return ap->ast ? get_or_emit_ast_proto_fn(ap->ast) : nullptr;
        }
        if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
            if (std::holds_alternative<Ast::AstRuntimeOp>(iv->spec)) {
                return nullptr;
            }
            return get_or_emit_intrinsic_fn(*iv);
        }
        return nullptr;
    }

    llvm::Value* emit_check_sub_break(llvm::Value* res) {
        llvm::Value* brk = builder_.CreateLoad(i8_ty_, sub_brk_slot_);
        llvm::Value* is_brk = builder_.CreateICmpNE(brk, llvm::ConstantInt::get(i8_ty_, 0), "is.brk");

        auto* brk_bb = llvm::BasicBlock::Create(ctx_, "eval.brk", current_fn_);
        auto* cont_bb = llvm::BasicBlock::Create(ctx_, "eval.cont", current_fn_);
        builder_.CreateCondBr(is_brk, brk_bb, cont_bb);

        builder_.SetInsertPoint(brk_bb);
        emit_break_current(res);

        builder_.SetInsertPoint(cont_bb);
        return res;
    }

    llvm::Value* emit_direct_proto_and_check_break(llvm::Function* fn) {
        llvm::Value* res = builder_.CreateCall(fn, {rt_ctx_arg_, sub_brk_slot_});
        return emit_check_sub_break(res);
    }

    llvm::Value* emit_eval_proto_and_check_break(llvm::Value* proto_val) {
        llvm::Value* res = builder_.CreateCall(
            rt_fn("lang_rt_eval_proto", lang_val_ty_, {ptr_ty_, lang_val_ty_, ptr_ty_}),
            {rt_ctx_arg_, proto_val, sub_brk_slot_});
        return emit_check_sub_break(res);
    }

    llvm::Value* lower_shape(const Ast::AstShape& s) {
        if (s.fields.empty()) {
            return builder_.CreateCall(
                rt_fn("lang_rt_shape_leaf", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, s.size), llvm::ConstantInt::get(i64_ty_, s.align)});
        }

        const uint64_t n = static_cast<uint64_t>(s.fields.size());
        auto* names_ty = llvm::ArrayType::get(ptr_ty_, n);
        auto* u64s_ty = llvm::ArrayType::get(i64_ty_, n);
        auto* muts_ty = llvm::ArrayType::get(i8_ty_, n);

        llvm::AllocaInst* names_arr = create_entry_alloca(names_ty, "sh.names");
        llvm::AllocaInst* lens_arr = create_entry_alloca(u64s_ty, "sh.lens");
        llvm::AllocaInst* offs_arr = create_entry_alloca(u64s_ty, "sh.offs");
        llvm::AllocaInst* muts_arr = create_entry_alloca(muts_ty, "sh.muts");
        llvm::AllocaInst* subs_arr = create_entry_alloca(u64s_ty, "sh.subs");

        llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
        for (uint64_t i = 0; i < n; ++i) {
            const auto& f = s.fields[static_cast<size_t>(i)];
            llvm::Value* idx = llvm::ConstantInt::get(i64_ty_, i);
            llvm::Value* fn_ptr = emit_bytes_global(
                reinterpret_cast<const uint8_t*>(f.name.data()), f.name.size(), ".sfname");
            llvm::Value* sub_sh = lower_shape(f.shape);

            builder_.CreateStore(fn_ptr, builder_.CreateInBoundsGEP(names_ty, names_arr, {zero, idx}));
            builder_.CreateStore(
                llvm::ConstantInt::get(i64_ty_, f.name.size()),
                builder_.CreateInBoundsGEP(u64s_ty, lens_arr, {zero, idx}));
            builder_.CreateStore(
                llvm::ConstantInt::get(i64_ty_, f.offset),
                builder_.CreateInBoundsGEP(u64s_ty, offs_arr, {zero, idx}));
            builder_.CreateStore(
                llvm::ConstantInt::get(i8_ty_, f.mutability),
                builder_.CreateInBoundsGEP(muts_ty, muts_arr, {zero, idx}));
            builder_.CreateStore(sub_sh, builder_.CreateInBoundsGEP(u64s_ty, subs_arr, {zero, idx}));
        }

        return builder_.CreateCall(
            rt_fn(
                "lang_rt_make_shape_struct",
                i64_ty_,
                {ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
            {rt_ctx_arg_,
             llvm::ConstantInt::get(i64_ty_, s.size),
             llvm::ConstantInt::get(i64_ty_, s.align),
             llvm::ConstantInt::get(i64_ty_, n),
             names_arr, lens_arr, offs_arr, muts_arr, subs_arr});
    }

    llvm::Value* emit_intrinsic_body(const Ast::IntrinsicVal& iv) {
        return std::visit(
                [&](const auto& op) -> llvm::Value* {
                    using T = std::decay_t<decltype(op)>;
                    if constexpr (std::is_same_v<T, Ast::AstIntBinOp>) {
                        using K = Ast::IntBinKind;
                        llvm::IntegerType* ity = int_ty_for_width(op.width);
                        llvm::Value* a = emit_read_slot_scalar(op.lhs, ity);
                        llvm::Value* b = emit_read_slot_scalar(op.rhs, ity);
                        llvm::Value* zero = llvm::ConstantInt::get(ity, 0);
                        llvm::Value* res = nullptr;
                        switch (op.op) {
                            case K::Add: res = builder_.CreateAdd(a, b); break;
                            case K::Sub: res = builder_.CreateSub(a, b); break;
                            case K::Mul: res = builder_.CreateMul(a, b); break;
                            case K::SDiv: {
                                emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic sdiv: division by zero");
                                llvm::Value* int_min = llvm::ConstantInt::get(
                                    ity, llvm::APInt::getSignedMinValue(op.width * 8));
                                llvm::Value* neg_one = llvm::ConstantInt::getSigned(ity, -1);
                                emit_trap_if(
                                    builder_.CreateAnd(builder_.CreateICmpEQ(a, int_min), builder_.CreateICmpEQ(b, neg_one)),
                                    "intrinsic sdiv: signed overflow");
                                res = builder_.CreateSDiv(a, b);
                                break;
                            }
                            case K::UDiv:
                                emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic udiv: division by zero");
                                res = builder_.CreateUDiv(a, b);
                                break;
                            case K::SRem: {
                                emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic srem: division by zero");
                                llvm::Value* int_min = llvm::ConstantInt::get(
                                    ity, llvm::APInt::getSignedMinValue(op.width * 8));
                                llvm::Value* neg_one = llvm::ConstantInt::getSigned(ity, -1);
                                llvm::Value* is_ovf = builder_.CreateAnd(
                                    builder_.CreateICmpEQ(a, int_min), builder_.CreateICmpEQ(b, neg_one));
                                auto* ovf_bb = llvm::BasicBlock::Create(ctx_, "srem.ovf", current_fn_);
                                auto* norm_bb = llvm::BasicBlock::Create(ctx_, "srem.norm", current_fn_);
                                auto* merge_bb = llvm::BasicBlock::Create(ctx_, "srem.merge", current_fn_);
                                builder_.CreateCondBr(is_ovf, ovf_bb, norm_bb);
                                builder_.SetInsertPoint(ovf_bb);
                                builder_.CreateBr(merge_bb);
                                builder_.SetInsertPoint(norm_bb);
                                llvm::Value* rem_v = builder_.CreateSRem(a, b);
                                builder_.CreateBr(merge_bb);
                                builder_.SetInsertPoint(merge_bb);
                                llvm::PHINode* phi = builder_.CreatePHI(ity, 2);
                                phi->addIncoming(zero, ovf_bb);
                                phi->addIncoming(rem_v, norm_bb);
                                res = phi;
                                break;
                            }
                            case K::URem:
                                emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic urem: division by zero");
                                res = builder_.CreateURem(a, b);
                                break;
                            case K::BitAnd: res = builder_.CreateAnd(a, b); break;
                            case K::BitOr:  res = builder_.CreateOr(a, b); break;
                            case K::BitXor: res = builder_.CreateXor(a, b); break;
                            case K::Shl:
                                emit_trap_if(
                                    builder_.CreateICmpUGE(b, llvm::ConstantInt::get(ity, op.width * 8)),
                                    "intrinsic shl: shift amount out of range");
                                res = builder_.CreateShl(a, b);
                                break;
                            case K::AShr:
                                emit_trap_if(
                                    builder_.CreateICmpUGE(b, llvm::ConstantInt::get(ity, op.width * 8)),
                                    "intrinsic ashr: shift amount out of range");
                                res = builder_.CreateAShr(a, b);
                                break;
                            case K::LShr:
                                emit_trap_if(
                                    builder_.CreateICmpUGE(b, llvm::ConstantInt::get(ity, op.width * 8)),
                                    "intrinsic lshr: shift amount out of range");
                                res = builder_.CreateLShr(a, b);
                                break;
                        }
                        return emit_push_scalar(emit_shape_for_raw_width(op.width), res, op.width, op.width);
                    } else if constexpr (std::is_same_v<T, Ast::AstIntUnaryOp>) {
                        llvm::IntegerType* ity = int_ty_for_width(op.width);
                        llvm::Value* a = emit_read_slot_scalar(op.src, ity);
                        return emit_push_scalar(
                            emit_shape_for_raw_width(op.width), builder_.CreateNot(a), op.width, op.width);
                    } else if constexpr (std::is_same_v<T, Ast::AstFloatBinOp>) {
                        using K = Ast::FloatBinKind;
                        llvm::Type* fty = float_ty_for_width(op.width);
                        llvm::Value* a = emit_read_slot_scalar(op.lhs, fty);
                        llvm::Value* b = emit_read_slot_scalar(op.rhs, fty);
                        llvm::Value* res = nullptr;
                        switch (op.op) {
                            case K::Add: res = builder_.CreateFAdd(a, b); break;
                            case K::Sub: res = builder_.CreateFSub(a, b); break;
                            case K::Mul: res = builder_.CreateFMul(a, b); break;
                            case K::Div: res = builder_.CreateFDiv(a, b); break;
                        }
                        return emit_push_scalar(emit_shape_for_raw_width(op.width), res, op.width, op.width);
                    } else if constexpr (std::is_same_v<T, Ast::AstCastOp>) {
                        using K = Ast::CastKind;
                        switch (op.op) {
                            case K::SExt: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                                llvm::Value* r = (op.from_width == op.to_width)
                                    ? v : builder_.CreateSExt(v, int_ty_for_width(op.to_width));
                                return emit_push_scalar(emit_shape_for_raw_width(op.to_width), r, op.to_width, op.to_width);
                            }
                            case K::ZExt: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                                llvm::Value* r = (op.from_width == op.to_width)
                                    ? v : builder_.CreateZExt(v, int_ty_for_width(op.to_width));
                                return emit_push_scalar(emit_shape_for_raw_width(op.to_width), r, op.to_width, op.to_width);
                            }
                            case K::Trunc: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                                llvm::Value* r = (op.from_width == op.to_width)
                                    ? v : builder_.CreateTrunc(v, int_ty_for_width(op.to_width));
                                return emit_push_scalar(emit_shape_for_raw_width(op.to_width), r, op.to_width, op.to_width);
                            }
                            case K::FPExt: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, f32_ty_);
                                return emit_push_scalar(emit_shape_for_raw_width(8), builder_.CreateFPExt(v, f64_ty_), 8, 8);
                            }
                            case K::FPTrunc: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, f64_ty_);
                                return emit_push_scalar(emit_shape_for_raw_width(4), builder_.CreateFPTrunc(v, f32_ty_), 4, 4);
                            }
                            case K::SIToFP: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                                return emit_push_scalar(
                                    emit_shape_for_raw_width(op.to_width),
                                    builder_.CreateSIToFP(v, float_ty_for_width(op.to_width)),
                                    op.to_width, op.to_width);
                            }
                            case K::UIToFP: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                                return emit_push_scalar(
                                    emit_shape_for_raw_width(op.to_width),
                                    builder_.CreateUIToFP(v, float_ty_for_width(op.to_width)),
                                    op.to_width, op.to_width);
                            }
                            case K::FPToSI: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, float_ty_for_width(op.from_width));
                                return emit_push_scalar(
                                    emit_shape_for_raw_width(op.to_width),
                                    builder_.CreateFPToSI(v, int_ty_for_width(op.to_width)),
                                    op.to_width, op.to_width);
                            }
                            case K::FPToUI: {
                                llvm::Value* v = emit_read_slot_scalar(op.src, float_ty_for_width(op.from_width));
                                return emit_push_scalar(
                                    emit_shape_for_raw_width(op.to_width),
                                    builder_.CreateFPToUI(v, int_ty_for_width(op.to_width)),
                                    op.to_width, op.to_width);
                            }
                        }
                        throw std::runtime_error("LlvmBackend: unknown CastKind");
                    } else if constexpr (std::is_same_v<T, Ast::AstCmpOp>) {
                        using K = Ast::CmpKind;
                        llvm::Value* cmp_i1 = nullptr;
                        if (op.op == K::EqBytes &&
                            op.width != 1 && op.width != 2 && op.width != 4 && op.width != 8) {
                            llvm::Value* lp = emit_read_slot_data_ptr(op.lhs);
                            llvm::Value* rp = emit_read_slot_data_ptr(op.rhs);
                            auto* eq_fn = mod_.getOrInsertFunction(
                                "memcmp", llvm::FunctionType::get(i32_ty_, {ptr_ty_, ptr_ty_, i64_ty_}, false)).getCallee();
                            (void)eq_fn;
                            llvm::Value* mc = builder_.CreateCall(
                                rt_fn("memcmp", i32_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                                {lp, rp, llvm::ConstantInt::get(i64_ty_, op.width)});
                            cmp_i1 = builder_.CreateICmpEQ(mc, llvm::ConstantInt::get(i32_ty_, 0));
                        } else if (op.op == K::FEq || op.op == K::FLt || op.op == K::FLe) {
                            llvm::Type* fty = float_ty_for_width(op.width);
                            llvm::Value* a = emit_read_slot_scalar(op.lhs, fty);
                            llvm::Value* b = emit_read_slot_scalar(op.rhs, fty);
                            if (op.op == K::FEq) cmp_i1 = builder_.CreateFCmpOEQ(a, b);
                            else if (op.op == K::FLt) cmp_i1 = builder_.CreateFCmpOLT(a, b);
                            else cmp_i1 = builder_.CreateFCmpOLE(a, b);
                        } else {
                            llvm::IntegerType* ity = int_ty_for_width(op.width);
                            llvm::Value* a = emit_read_slot_scalar(op.lhs, ity);
                            llvm::Value* b = emit_read_slot_scalar(op.rhs, ity);
                            switch (op.op) {
                                case K::EqBytes: cmp_i1 = builder_.CreateICmpEQ(a, b); break;
                                case K::SLt:     cmp_i1 = builder_.CreateICmpSLT(a, b); break;
                                case K::ULt:     cmp_i1 = builder_.CreateICmpULT(a, b); break;
                                case K::SLe:     cmp_i1 = builder_.CreateICmpSLE(a, b); break;
                                case K::ULe:     cmp_i1 = builder_.CreateICmpULE(a, b); break;
                                default: break;
                            }
                        }
                        return emit_push_scalar(
                            emit_shape_for_raw_width(1), builder_.CreateZExt(cmp_i1, i8_ty_), 1, 1);
                    } else {
                        throw std::runtime_error("LlvmBackend: unexpected AstRuntimeOp");
                    }
                },
                iv.spec);
    }

    llvm::Function* get_or_emit_intrinsic_fn(const Ast::IntrinsicVal& iv) {
        const std::string spec_key = intrinsic_spec_key(iv.spec);
        if (auto it = intrinsic_fn_cache_.find(spec_key); it != intrinsic_fn_cache_.end()) {
            return it->second;
        }

        std::string fn_name = "lang_intrinsic_" + std::to_string(proto_counter_++);
        llvm::Function* fn = create_proto_fn(fn_name, llvm::Function::InternalLinkage);
        intrinsic_fn_cache_.emplace(spec_key, fn);
        {
            FnScopeGuard guard(*this, fn);
            llvm::Value* out_val = emit_intrinsic_body(iv);
            emit_return(0, out_val);
        }
        return fn;
    }

    uint32_t intern_const_value(const Ast::AstValue& av) {
        const uint64_t sid = value_struct_id(av);
        if (auto it = const_id_by_struct_id_.find(sid); it != const_id_by_struct_id_.end()) {
            return it->second;
        }
        return std::visit(
            [&](const auto& v) -> uint32_t {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, Ast::RawBytes>) {
                    const size_t n = v.bytes.size();
                    llvm::Value* ro_ptr = (n > 0) ? emit_bytes_global(v.bytes.data(), n, ".raw") : nullptr;
                    return register_const_entry(sid, n, v.align, n > 0, ro_ptr, ConstRawSpec{n, v.align});
                } else if constexpr (std::is_same_v<T, Ast::SymbolVal>) {
                    return register_const_entry(sid, 4, 4, false, nullptr, ConstSymSpec{v.name});
                } else if constexpr (std::is_same_v<T, Ast::ShapeVal>) {
                    return register_const_entry(sid, 24, 8, false, nullptr, ConstShapeSpec{v.shape});
                } else if constexpr (std::is_same_v<T, Ast::AstProtoVal>) {
                    llvm::Function* pfn = get_or_emit_ast_proto_fn(v.ast);
                    return register_const_entry(sid, 8, 8, false, nullptr, ConstProtoSpec{pfn});
                } else if constexpr (std::is_same_v<T, Ast::IntrinsicVal>) {
                    if (const auto* rtop = std::get_if<Ast::AstRuntimeOp>(&v.spec)) {
                        return register_const_entry(sid, 8, 8, false, nullptr, ConstRuntimeIntrSpec{rtop->op});
                    }
                    llvm::Function* ifn = get_or_emit_intrinsic_fn(v);
                    return register_const_entry(sid, 8, 8, false, nullptr, ConstProtoSpec{ifn});
                } else if constexpr (std::is_same_v<T, Ast::FfiExternVal>) {
                    return register_const_entry(
                        sid, 8, 8, false, nullptr,
                        ConstFfiExternSpec{v.lib_name, v.symbol_name, v.cc, v.args, v.ret});
                } else if constexpr (std::is_same_v<T, Ast::FfiBindPtrVal>) {
                    return register_const_entry(
                        sid, 8, 8, false, nullptr,
                        ConstFfiBindPtrSpec{v.fn_slot, v.cc, v.args, v.ret});
                } else if constexpr (std::is_same_v<T, Ast::StructVal>) {
                    // Intern all child fields first so topological order (child_id < parent_id) holds.
                    ConstStructSpec spec;
                    spec.size = v.size;
                    spec.align = v.align;
                    spec.fields.reserve(v.fields.size());
                    for (const auto& f : v.fields) {
                        uint32_t cid = intern_const_value(f.value);
                        spec.fields.push_back(ConstStructFieldRef{f.name, f.offset, f.mutability, cid});
                    }
                    return register_const_entry(sid, v.size, v.align, false, nullptr, std::move(spec));
                }
            },
            av.data);
    }

    llvm::Value* lower_value(const Ast::AstValue& av) {
        return emit_load_const(intern_const_value(av));
    }

    void finalize_const_table_and_emit_init() {
        const size_t k = const_entries_.size();
        auto* shapes_arr_ty = llvm::ArrayType::get(i64_ty_, k > 0 ? k : 1);
        auto* final_shapes = new llvm::GlobalVariable(
            mod_, shapes_arr_ty, false, llvm::GlobalValue::InternalLinkage,
            llvm::Constant::getNullValue(shapes_arr_ty), ".lang_const_shapes");
        final_shapes->setAlignment(llvm::Align(8));
        const_shapes_gv_->replaceAllUsesWith(final_shapes);
        const_shapes_gv_->eraseFromParent();
        const_shapes_gv_ = final_shapes;

        const uint64_t data_len = const_data_size_ > 0 ? const_data_size_ : 1;
        auto* data_arr_ty = llvm::ArrayType::get(i8_ty_, data_len);
        auto* final_data = new llvm::GlobalVariable(
            mod_, data_arr_ty, false, llvm::GlobalValue::InternalLinkage,
            llvm::Constant::getNullValue(data_arr_ty), ".lang_const_data");
        final_data->setAlignment(llvm::Align(const_data_max_align_));
        const_data_gv_->replaceAllUsesWith(final_data);
        const_data_gv_->eraseFromParent();
        const_data_gv_ = final_data;

        ConstInitScopeGuard guard(*this, const_init_fn_);
        if (k == 0) {
            builder_.CreateRetVoid();
            return;
        }

        llvm::Value* cached_sym_sh = nullptr;
        llvm::Value* cached_proto_sh = nullptr;
        llvm::Value* cached_meta_sh = nullptr;
        llvm::Value* cached_ptr_sh = nullptr;
        llvm::Value* cached_unit_sh = nullptr;

        auto get_sym_sh = [&]() {
            if (!cached_sym_sh) {
                cached_sym_sh = builder_.CreateCall(rt_fn("lang_rt_shape_symbol", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            }
            return cached_sym_sh;
        };
        auto get_proto_sh = [&]() {
            if (!cached_proto_sh) {
                cached_proto_sh = builder_.CreateCall(rt_fn("lang_rt_shape_proto", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            }
            return cached_proto_sh;
        };
        auto get_meta_sh = [&]() {
            if (!cached_meta_sh) {
                cached_meta_sh = builder_.CreateCall(rt_fn("lang_rt_shape_meta", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            }
            return cached_meta_sh;
        };
        auto get_ptr_sh = [&]() {
            if (!cached_ptr_sh) {
                cached_ptr_sh = builder_.CreateCall(rt_fn("lang_rt_shape_pointer", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            }
            return cached_ptr_sh;
        };
        auto get_unit_sh = [&]() {
            if (!cached_unit_sh) {
                cached_unit_sh = builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
            }
            return cached_unit_sh;
        };

        auto store_shape = [&](uint32_t cid, llvm::Value* sh) {
            llvm::Value* p = builder_.CreateInBoundsGEP(
                i64_ty_, const_shapes_gv_, llvm::ConstantInt::get(i64_ty_, cid));
            builder_.CreateStore(sh, p);
        };
        auto data_slot_ptr = [&](uint64_t off) -> llvm::Value* {
            return builder_.CreateInBoundsGEP(
                i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, off));
        };

        for (const ConstEntry& e : const_entries_) {
            std::visit(
                [&](const auto& sp) {
                    using T = std::decay_t<decltype(sp)>;
                    if constexpr (std::is_same_v<T, ConstRawSpec>) {
                        llvm::Value* sh = nullptr;
                        if (sp.size == 0 && sp.align == 1) sh = get_unit_sh();
                        else if (sp.size == 1 && sp.align == 1) sh = emit_shape_for_raw_width(1);
                        else if (sp.size == 2 && sp.align == 2) sh = emit_shape_for_raw_width(2);
                        else if (sp.size == 4 && sp.align == 4) sh = emit_shape_for_raw_width(4);
                        else if (sp.size == 8 && sp.align == 8) sh = emit_shape_for_raw_width(8);
                        else {
                            sh = builder_.CreateCall(
                                rt_fn("lang_rt_shape_leaf", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                                {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, sp.size),
                                 llvm::ConstantInt::get(i64_ty_, sp.align)});
                        }
                        store_shape(e.id, sh);
                    } else if constexpr (std::is_same_v<T, ConstSymSpec>) {
                        llvm::Value* str_ptr = emit_bytes_global(
                            reinterpret_cast<const uint8_t*>(sp.name.data()), sp.name.size(), ".sym");
                        llvm::Value* sym_id = builder_.CreateCall(
                            rt_fn("lang_rt_intern_sym", i32_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                            {rt_ctx_arg_, str_ptr, llvm::ConstantInt::get(i64_ty_, sp.name.size())});
                        builder_.CreateStore(sym_id, data_slot_ptr(e.data_off));
                        store_shape(e.id, get_sym_sh());
                    } else if constexpr (std::is_same_v<T, ConstShapeSpec>) {
                        llvm::Value* target_sh = lower_shape(sp.shape);
                        llvm::Value* base = data_slot_ptr(e.data_off);
                        builder_.CreateStore(target_sh, base);
                        builder_.CreateStore(
                            get_meta_sh(),
                            builder_.CreateInBoundsGEP(i8_ty_, base, llvm::ConstantInt::get(i64_ty_, 8)));
                        builder_.CreateStore(
                            llvm::ConstantInt::get(i64_ty_, 0),
                            builder_.CreateInBoundsGEP(i8_ty_, base, llvm::ConstantInt::get(i64_ty_, 16)));
                        store_shape(e.id, get_ptr_sh());
                    } else if constexpr (std::is_same_v<T, ConstProtoSpec>) {
                        llvm::Value* name_ptr = emit_cstr_global(
                            std::string_view(sp.fn->getName().data(), sp.fn->getName().size()), ".pname");
                        llvm::Value* paddr = builder_.CreateCall(
                            rt_fn("lang_rt_register_aot_proto", i64_ty_, {ptr_ty_, ptr_ty_, ptr_ty_}),
                            {rt_ctx_arg_, name_ptr, sp.fn});
                        builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                        store_shape(e.id, get_proto_sh());
                    } else if constexpr (std::is_same_v<T, ConstRuntimeIntrSpec>) {
                        llvm::Value* paddr = builder_.CreateCall(
                            rt_fn("lang_rt_make_runtime_intrinsic", i64_ty_, {ptr_ty_, i8_ty_}),
                            {rt_ctx_arg_, llvm::ConstantInt::get(i8_ty_, static_cast<uint8_t>(sp.op))});
                        builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                        store_shape(e.id, get_proto_sh());
                    } else if constexpr (std::is_same_v<T, ConstFfiExternSpec>) {
                        llvm::Value* lib_ptr = emit_bytes_global(
                            reinterpret_cast<const uint8_t*>(sp.lib.data()), sp.lib.size(), ".flib");
                        llvm::Value* sym_ptr = emit_bytes_global(
                            reinterpret_cast<const uint8_t*>(sp.sym.data()), sp.sym.size(), ".fsym");
                        llvm::Value* cc_ptr = emit_bytes_global(
                            reinterpret_cast<const uint8_t*>(sp.cc.data()), sp.cc.size(), ".fcc");
                        llvm::Value* args_sh = lower_shape(sp.args);
                        llvm::Value* ret_sh = lower_shape(sp.ret);
                        llvm::Value* paddr = builder_.CreateCall(
                            rt_fn(
                                "lang_rt_make_ffi_extern",
                                i64_ty_,
                                {ptr_ty_, ptr_ty_, i64_ty_, ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, i64_ty_}),
                            {rt_ctx_arg_,
                             lib_ptr, llvm::ConstantInt::get(i64_ty_, sp.lib.size()),
                             sym_ptr, llvm::ConstantInt::get(i64_ty_, sp.sym.size()),
                             args_sh, ret_sh,
                             cc_ptr, llvm::ConstantInt::get(i64_ty_, sp.cc.size())});
                        builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                        store_shape(e.id, get_proto_sh());
                    } else if constexpr (std::is_same_v<T, ConstFfiBindPtrSpec>) {
                        llvm::Value* slot_ptr = emit_bytes_global(
                            reinterpret_cast<const uint8_t*>(sp.fn_slot.data()), sp.fn_slot.size(), ".fslot");
                        llvm::Value* cc_ptr = emit_bytes_global(
                            reinterpret_cast<const uint8_t*>(sp.cc.data()), sp.cc.size(), ".fcc");
                        llvm::Value* args_sh = lower_shape(sp.args);
                        llvm::Value* ret_sh = lower_shape(sp.ret);
                        llvm::Value* paddr = builder_.CreateCall(
                            rt_fn(
                                "lang_rt_make_ffi_bind_ptr",
                                i64_ty_,
                                {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, i64_ty_}),
                            {rt_ctx_arg_,
                             slot_ptr, llvm::ConstantInt::get(i64_ty_, sp.fn_slot.size()),
                             args_sh, ret_sh,
                             cc_ptr, llvm::ConstantInt::get(i64_ty_, sp.cc.size())});
                        builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                        store_shape(e.id, get_proto_sh());
                    } else if constexpr (std::is_same_v<T, ConstStructSpec>) {
                        const uint64_t n = static_cast<uint64_t>(sp.fields.size());
                        if (sp.size > 0) {
                            builder_.CreateMemSet(
                                data_slot_ptr(e.data_off),
                                llvm::ConstantInt::get(i8_ty_, 0),
                                llvm::ConstantInt::get(i64_ty_, sp.size),
                                llvm::MaybeAlign(static_cast<unsigned>(sp.align ? sp.align : 1)));
                        }
                        if (n == 0) {
                            llvm::Value* sh = (sp.size == 0 && sp.align == 1)
                                ? get_unit_sh()
                                : builder_.CreateCall(
                                      rt_fn("lang_rt_shape_leaf", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                                      {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, sp.size),
                                       llvm::ConstantInt::get(i64_ty_, sp.align)});
                            store_shape(e.id, sh);
                            return;
                        }

                        auto* names_ty = llvm::ArrayType::get(ptr_ty_, n);
                        auto* u64s_ty = llvm::ArrayType::get(i64_ty_, n);
                        auto* muts_ty = llvm::ArrayType::get(i8_ty_, n);

                        llvm::AllocaInst* names_arr = create_entry_alloca(names_ty, "st.names");
                        llvm::AllocaInst* lens_arr = create_entry_alloca(u64s_ty, "st.lens");
                        llvm::AllocaInst* offs_arr = create_entry_alloca(u64s_ty, "st.offs");
                        llvm::AllocaInst* muts_arr = create_entry_alloca(muts_ty, "st.muts");
                        llvm::AllocaInst* subs_arr = create_entry_alloca(u64s_ty, "st.subs");

                        llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
                        for (uint64_t i = 0; i < n; ++i) {
                            const auto& f = sp.fields[static_cast<size_t>(i)];
                            const ConstEntry& child = const_entries_[f.child_id];
                            llvm::Value* idx = llvm::ConstantInt::get(i64_ty_, i);
                            llvm::Value* fn_ptr = emit_bytes_global(
                                reinterpret_cast<const uint8_t*>(f.name.data()), f.name.size(), ".fname");
                            llvm::Value* child_sh = builder_.CreateLoad(
                                i64_ty_,
                                builder_.CreateInBoundsGEP(
                                    i64_ty_, const_shapes_gv_, llvm::ConstantInt::get(i64_ty_, f.child_id)));

                            if (child.size > 0) {
                                llvm::Value* dst_ptr = data_slot_ptr(e.data_off + f.offset);
                                llvm::Value* src_ptr = child.is_rodata
                                    ? child.rodata_ptr
                                    : data_slot_ptr(child.data_off);
                                builder_.CreateMemCpy(
                                    dst_ptr, llvm::MaybeAlign(1), src_ptr, llvm::MaybeAlign(1),
                                    llvm::ConstantInt::get(i64_ty_, child.size));
                            }

                            builder_.CreateStore(fn_ptr, builder_.CreateInBoundsGEP(names_ty, names_arr, {zero, idx}));
                            builder_.CreateStore(
                                llvm::ConstantInt::get(i64_ty_, f.name.size()),
                                builder_.CreateInBoundsGEP(u64s_ty, lens_arr, {zero, idx}));
                            builder_.CreateStore(
                                llvm::ConstantInt::get(i64_ty_, f.offset),
                                builder_.CreateInBoundsGEP(u64s_ty, offs_arr, {zero, idx}));
                            builder_.CreateStore(
                                llvm::ConstantInt::get(i8_ty_, f.mutability),
                                builder_.CreateInBoundsGEP(muts_ty, muts_arr, {zero, idx}));
                            builder_.CreateStore(child_sh, builder_.CreateInBoundsGEP(u64s_ty, subs_arr, {zero, idx}));
                        }

                        llvm::Value* st_sh = builder_.CreateCall(
                            rt_fn(
                                "lang_rt_make_shape_struct",
                                i64_ty_,
                                {ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
                            {rt_ctx_arg_,
                             llvm::ConstantInt::get(i64_ty_, sp.size),
                             llvm::ConstantInt::get(i64_ty_, sp.align),
                             llvm::ConstantInt::get(i64_ty_, n),
                             names_arr, lens_arr, offs_arr, muts_arr, subs_arr});
                        store_shape(e.id, st_sh);
                    }
                },
                e.spec);
        }

        builder_.CreateRetVoid();
    }

    const Ast::AstValue* lookup_proto_val(int32_t proto_id) const {
        if (proto_id <= 0 || static_cast<size_t>(proto_id) >= analysis_.proto_val_by_id.size()) {
            return nullptr;
        }
        return analysis_.proto_val_by_id[static_cast<size_t>(proto_id)];
    }

    int resolve_active_static_frame_idx(const Ast::Expr* e) const {
        if (active_static_frames_.empty() || !e) return -1;
        const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
        if (!b) return -1;
        if (b->kind == Ast::BuiltinKind::This) {
            return static_cast<int>(active_static_frames_.size()) - 1;
        }
        if (b->kind == Ast::BuiltinKind::Parent && !b->args.empty()) {
            int inner = resolve_active_static_frame_idx(b->args[0].get());
            if (inner > 0) return inner - 1;
            if (inner == 0) return -2; // dynamic Runtime parent of outermost static frame (= lang_rt_this)
            return -1;
        }
        return -1;
    }

    int resolve_frame_chain_idx(const Ast::Expr* e, int stack_depth) const {
        if (stack_depth <= 0 || !e) return -1;
        const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
        if (!b) return -1;
        if (b->kind == Ast::BuiltinKind::This) {
            return stack_depth - 1;
        }
        if (b->kind == Ast::BuiltinKind::Parent && !b->args.empty()) {
            int inner = resolve_frame_chain_idx(b->args[0].get(), stack_depth);
            if (inner > 0) return inner - 1;
            if (inner == 0) return -2;
            return -1;
        }
        return -1;
    }

    StaticSlotInfo* resolve_static_slot_target(const Ast::Expr* ptr_e) {
        if (active_static_frames_.empty() || !ptr_e) return nullptr;
        const auto* b = std::get_if<Ast::BuiltinExpr>(&ptr_e->node);
        if (!b || b->kind != Ast::BuiltinKind::Field || b->args.size() < 2) return nullptr;
        int fidx = resolve_active_static_frame_idx(b->args[0].get());
        if (fidx < 0) return nullptr;
        auto eit = analysis_.id_by_expr.find(b->args[1].get());
        if (eit == analysis_.id_by_expr.end()) return nullptr;
        auto sit = analysis_.expr_const_syms.find(eit->second);
        if (sit == analysis_.expr_const_syms.end()) return nullptr;
        auto& slots = active_static_frames_[static_cast<size_t>(fidx)].slots;
        auto slit = slots.find(sit->second);
        return (slit != slots.end()) ? &slit->second : nullptr;
    }

    // Resolves #field(...#field(#field(static_frame, slot), f1)..., fn) to a byte offset in slot.data_alloca.
    std::optional<StaticFieldTarget> resolve_static_field_chain(const Ast::Expr* ptr_e, const Ast::Expr* deref_expr) {
        if (active_static_frames_.empty() || !ptr_e) return std::nullopt;
        // Collect nested #field symbol names from outermost to innermost.
        std::vector<int32_t> field_syms;
        const Ast::Expr* cur = ptr_e;
        int root_fidx = -1;
        while (cur) {
            const auto* b = std::get_if<Ast::BuiltinExpr>(&cur->node);
            if (!b || b->kind != Ast::BuiltinKind::Field || b->args.size() < 2) return std::nullopt;
            auto eit = analysis_.id_by_expr.find(b->args[1].get());
            if (eit == analysis_.id_by_expr.end()) return std::nullopt;
            auto sit = analysis_.expr_const_syms.find(eit->second);
            if (sit == analysis_.expr_const_syms.end()) return std::nullopt;
            field_syms.push_back(sit->second);
            int fidx = resolve_active_static_frame_idx(b->args[0].get());
            if (fidx >= 0) {
                root_fidx = fidx;
                break;
            }
            cur = b->args[0].get();
        }
        if (root_fidx < 0 || field_syms.empty()) return std::nullopt;

        const int32_t root_sym = field_syms.back();
        auto& slots = active_static_frames_[static_cast<size_t>(root_fidx)].slots;
        auto slit = slots.find(root_sym);
        if (slit == slots.end()) return std::nullopt;

        StaticSlotInfo* root_slot = &slit->second;
        if (field_syms.size() == 1) {
            return StaticFieldTarget{root_slot, 0, root_slot->size, root_slot->align, true, root_slot->shape_id};
        }

        const Ast::AstShape* cur_sh = analysis_.shape_layout(root_slot->shape_id);
        if (!cur_sh) return std::nullopt;
        uint64_t total_off = 0;
        for (size_t i = field_syms.size() - 1; i > 0; --i) {
            std::string_view fname = analysis_.symbols.name(static_cast<uint32_t>(field_syms[i - 1]));
            const Ast::AstField* found = nullptr;
            for (const auto& f : cur_sh->fields) {
                if (f.name == fname) { found = &f; break; }
            }
            if (!found) return std::nullopt;
            total_off += found->offset;
            cur_sh = &found->shape;
        }
        int32_t leaf_sh_id = 0;
        if (deref_expr) {
            if (auto sh = analysis_.expr_static_shape(deref_expr)) {
                leaf_sh_id = *sh;
            }
        }
        return StaticFieldTarget{
            root_slot, total_off, cur_sh->size, cur_sh->align ? cur_sh->align : 1, false, leaf_sh_id};
    }

    llvm::Value* emit_load_static_field(const StaticFieldTarget& ft) {
        if (ft.is_whole_slot) {
            return emit_load_static_slot(*ft.root_slot);
        }
        if (ft.size == 0) {
            return emit_make_unit();
        }
        llvm::Value* sh_addr = emit_builtin_shape_addr(ft.leaf_shape_id);
        if (!sh_addr) {
            return nullptr;
        }
        llvm::Value* field_ptr = (ft.byte_offset == 0)
            ? static_cast<llvm::Value*>(ft.root_slot->data_alloca)
            : builder_.CreateInBoundsGEP(
                  i8_ty_, ft.root_slot->data_alloca, llvm::ConstantInt::get(i64_ty_, ft.byte_offset));
        if (llvm::Type* sty = scalar_ty_for_builtin_shape(ft.leaf_shape_id)) {
            llvm::Value* sv = builder_.CreateLoad(sty, field_ptr);
            return emit_push_scalar(sh_addr, sv, ft.size, ft.align);
        }
        return emit_push_bytes(sh_addr, field_ptr, ft.size, ft.align);
    }

    void emit_store_static_field(const StaticFieldTarget& ft, llvm::Value* lang_val) {
        if (ft.is_whole_slot) {
            emit_store_static_slot(*ft.root_slot, lang_val);
            return;
        }
        if (ft.size == 0) return;
        llvm::Value* field_ptr = (ft.byte_offset == 0)
            ? static_cast<llvm::Value*>(ft.root_slot->data_alloca)
            : builder_.CreateInBoundsGEP(
                  i8_ty_, ft.root_slot->data_alloca, llvm::ConstantInt::get(i64_ty_, ft.byte_offset));
        llvm::Value* off = builder_.CreateExtractValue(lang_val, {1});
        llvm::Value* src_ptr = scratch_data_ptr(off);
        builder_.CreateMemCpy(
            field_ptr, llvm::MaybeAlign(static_cast<unsigned>(ft.align)),
            src_ptr, llvm::MaybeAlign(1),
            llvm::ConstantInt::get(i64_ty_, ft.size));
    }

    bool always_breaks(const Ast::Expr* e, std::unordered_set<uint64_t>& visited) {
        if (!e) return false;
        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
            for (const auto& item : seq->items) {
                if (always_breaks(item.get(), visited)) return true;
            }
            return false;
        }
        const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
        if (!b) return false;
        using K = Ast::BuiltinKind;
        if (b->kind == K::Break) return true;
        if (b->kind == K::Evaluate) {
            auto pid = analysis_.monomorphic_eval_proto(e);
            if (!pid) return false;
            const Ast::AstValue* av = lookup_proto_val(*pid);
            if (!av) return false;
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
                if (!ap->ast) return false;
                uint64_t sid = expr_struct_id(ap->ast);
                if (!visited.insert(sid).second) return false;
                bool ok = always_breaks(ap->ast.get(), visited);
                visited.erase(sid);
                return ok;
            }
            return false;
        }
        if (b->kind == K::Branch) {
            if (always_breaks(b->args[0].get(), visited)) return true;
            auto t_pid = analysis_.monomorphic_branch_proto(e, 1);
            auto e_pid = analysis_.monomorphic_branch_proto(e, 2);
            if (!t_pid || !e_pid) return false;
            auto check_arm = [&](int32_t pid) -> bool {
                const Ast::AstValue* av = lookup_proto_val(pid);
                if (!av) return false;
                const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data);
                if (!ap || !ap->ast) return false;
                uint64_t sid = expr_struct_id(ap->ast);
                if (!visited.insert(sid).second) return false;
                bool ok = always_breaks(ap->ast.get(), visited);
                visited.erase(sid);
                return ok;
            };
            return check_arm(*t_pid) && check_arm(*e_pid);
        }
        return false;
    }

    bool frame_has_static_slot(int32_t frame_id, int32_t sym_id) const {
        auto it = analysis_.frame_static_slots.find(frame_id);
        if (it == analysis_.frame_static_slots.end()) return false;
        for (const auto& [s, sh] : it->second) {
            if (s == sym_id && analysis_.shape_layout(sh) != nullptr) return true;
        }
        return false;
    }

    bool frame_has_static_slot_name(int32_t frame_id, std::string_view name) const {
        auto it = analysis_.frame_static_slots.find(frame_id);
        if (it == analysis_.frame_static_slots.end()) return false;
        for (const auto& [s, sh] : it->second) {
            if (analysis_.symbols.name(static_cast<uint32_t>(s)) == name &&
                analysis_.shape_layout(sh) != nullptr) {
                return true;
            }
        }
        return false;
    }

    bool intrinsic_slots_valid_in_frame(const Ast::IntrinsicVal& iv, int32_t frame_id) const {
        return std::visit(
            [&](const auto& op) -> bool {
                using T = std::decay_t<decltype(op)>;
                if constexpr (std::is_same_v<T, Ast::AstIntBinOp> ||
                              std::is_same_v<T, Ast::AstFloatBinOp> ||
                              std::is_same_v<T, Ast::AstCmpOp>) {
                    return frame_has_static_slot_name(frame_id, op.lhs) &&
                           frame_has_static_slot_name(frame_id, op.rhs);
                } else if constexpr (std::is_same_v<T, Ast::AstIntUnaryOp> ||
                                     std::is_same_v<T, Ast::AstCastOp>) {
                    return frame_has_static_slot_name(frame_id, op.src);
                } else {
                    return false; // AstRuntimeOp cannot run in a static frame
                }
            },
            iv.spec);
    }

    bool is_static_slot_field_expr(
        const Ast::Expr* ptr_e,
        const Ast::Expr* deref_expr,
        bool allow_subfields,
        const std::vector<int32_t>& frame_stack) const {
        if (!ptr_e) return false;
        std::vector<int32_t> field_syms;
        const Ast::Expr* cur = ptr_e;
        int root_fidx = -1;
        while (cur) {
            const auto* b = std::get_if<Ast::BuiltinExpr>(&cur->node);
            if (!b || b->kind != Ast::BuiltinKind::Field || b->args.size() < 2) return false;
            auto eit = analysis_.id_by_expr.find(b->args[1].get());
            if (eit == analysis_.id_by_expr.end()) return false;
            auto sit = analysis_.expr_const_syms.find(eit->second);
            if (sit == analysis_.expr_const_syms.end()) return false;
            field_syms.push_back(sit->second);
            int fidx = resolve_frame_chain_idx(b->args[0].get(), static_cast<int>(frame_stack.size()));
            if (fidx >= 0) {
                root_fidx = fidx;
                break;
            }
            if (!allow_subfields) return false;
            cur = b->args[0].get();
        }
        if (root_fidx < 0 || field_syms.empty()) return false;
        const int32_t target_f = frame_stack[static_cast<size_t>(root_fidx)];
        const int32_t root_sym = field_syms.back();
        if (!frame_has_static_slot(target_f, root_sym)) return false;
        if (field_syms.size() == 1) return true;

        // Multi-level sub-field: verify field path exists in AstShape AND (for deref) leaf shape is builtin 1..9
        int32_t root_sh_id = 0;
        if (auto it = analysis_.frame_static_slots.find(target_f); it != analysis_.frame_static_slots.end()) {
            for (const auto& [sym, sh] : it->second) {
                if (sym == root_sym) { root_sh_id = sh; break; }
            }
        }
        const Ast::AstShape* cur_sh = analysis_.shape_layout(root_sh_id);
        if (!cur_sh) return false;
        for (size_t i = field_syms.size() - 1; i > 0; --i) {
            std::string_view fname = analysis_.symbols.name(static_cast<uint32_t>(field_syms[i - 1]));
            const Ast::AstField* found = nullptr;
            for (const auto& f : cur_sh->fields) {
                if (f.name == fname) { found = &f; break; }
            }
            if (!found) return false;
            cur_sh = &found->shape;
        }
        if (deref_expr) {
            auto leaf_sh = analysis_.expr_static_shape(deref_expr);
            if (!leaf_sh || *leaf_sh < Analysis::SH_UNIT || *leaf_sh > Analysis::SH_HANDLE) {
                return false;
            }
        }
        return true;
    }

    // Attempts to build a deterministic fall-through struct packing plan for a straight-line
    // static #block body (e.g., struct literals `{ __raw := ... }` or `{ x := ... ; y := ... }`).
    StaticFallthroughPlan build_fallthrough_plan(int32_t frame_id, const Ast::Expr* body) const {
        StaticFallthroughPlan plan;
        std::vector<const Ast::Expr*> stmts;
        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&body->node)) {
            for (const auto& it : seq->items) stmts.push_back(it.get());
        } else {
            stmts.push_back(body);
        }

        std::unordered_set<int32_t> seen_syms;
        uint64_t cur_off = 0;
        uint64_t max_align = 1;

        auto lookup_slot_shape = [&](int32_t sym_id) -> const Ast::AstShape* {
            auto it = analysis_.frame_static_slots.find(frame_id);
            if (it == analysis_.frame_static_slots.end()) return nullptr;
            for (const auto& [s, sh] : it->second) {
                if (s == sym_id) return analysis_.shape_layout(sh);
            }
            return nullptr;
        };

        for (const Ast::Expr* st : stmts) {
            const auto* b = std::get_if<Ast::BuiltinExpr>(&st->node);
            if (!b || b->kind != Ast::BuiltinKind::Bind) {
                return {}; // Only straight-line #bind sequences in 1c-B1 fall-through
            }
            auto eit = analysis_.id_by_expr.find(b->args[0].get());
            if (eit == analysis_.id_by_expr.end()) return {};
            auto sit = analysis_.expr_const_syms.find(eit->second);
            if (sit == analysis_.expr_const_syms.end()) return {};
            const int32_t sym_id = sit->second;
            if (!seen_syms.insert(sym_id).second) return {}; // duplicate bind
            const Ast::AstShape* sh = lookup_slot_shape(sym_id);
            if (!sh) return {};

            uint8_t mut = 0;
            const auto* alloc_b = std::get_if<Ast::BuiltinExpr>(&b->args[1]->node);
            if (!alloc_b || (alloc_b->kind != Ast::BuiltinKind::AllocateVal && alloc_b->kind != Ast::BuiltinKind::Allocate)) {
                return {};
            }
            if (const auto* mv = std::get_if<Ast::ValueExpr>(&alloc_b->args[1]->node)) {
                if (const auto* rb = std::get_if<Ast::RawBytes>(&mv->value.data); rb && rb->bytes.size() == 1) {
                    mut = rb->bytes[0] ? 1 : 0;
                } else {
                    return {};
                }
            } else {
                return {}; // dynamic mutability on fall-through field -> fallback
            }

            const uint64_t f_align = sh->align ? sh->align : 1;
            const uint64_t rem = cur_off % f_align;
            if (rem != 0) cur_off += (f_align - rem);

            StaticFallthroughField ff;
            ff.sym_id = sym_id;
            ff.name = std::string(analysis_.symbols.name(static_cast<uint32_t>(sym_id)));
            ff.offset = cur_off;
            ff.size = sh->size;
            ff.align = f_align;
            ff.mutability = mut;
            plan.fields.push_back(std::move(ff));

            cur_off += sh->size;
            if (f_align > max_align) max_align = f_align;
        }

        const uint64_t rem = cur_off % max_align;
        if (rem != 0) cur_off += (max_align - rem);
        plan.total_size = cur_off;
        plan.total_align = max_align;
        plan.valid = true;
        return plan;
    }

    bool can_inline_static_block(
        const Ast::Expr* block_expr,
        const Ast::ExprPtr& body,
        const std::vector<int32_t>& outer_frames,
        std::unordered_set<uint64_t>& visiting_protos) {
        if (!analysis_.available || !block_expr || !body) return false;
        if (!analysis_.is_static_frame(block_expr)) return false;
        auto bit = analysis_.id_by_expr.find(block_expr);
        if (bit == analysis_.id_by_expr.end()) return false;
        const int32_t b_id = bit->second;

        uint64_t body_sid = expr_struct_id(body);
        if (active_inline_protos_.count(body_sid) || visiting_protos.count(body_sid)) {
            return false;
        }

        std::unordered_set<uint64_t> brk_vis;
        if (!always_breaks(body.get(), brk_vis)) {
            if (!build_fallthrough_plan(b_id, body.get()).valid) {
                return false;
            }
        }

        std::vector<int32_t> next_frames = outer_frames;
        next_frames.push_back(b_id);
        visiting_protos.insert(body_sid);
        bool ok = can_inline_static_block_body(body.get(), next_frames, visiting_protos);
        visiting_protos.erase(body_sid);
        return ok;
    }

    bool can_inline_static_block_body(
        const Ast::Expr* e,
        const std::vector<int32_t>& frame_stack,
        std::unordered_set<uint64_t>& visiting_protos) {
        if (!e) return false;
        if (std::holds_alternative<Ast::ValueExpr>(e->node)) return true;
        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
            for (const auto& item : seq->items) {
                if (!can_inline_static_block_body(item.get(), frame_stack, visiting_protos)) {
                    return false;
                }
            }
            return true;
        }
        const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
        if (!b) return false;
        using K = Ast::BuiltinKind;
        const int32_t cur_f = frame_stack.back();
        const int depth = static_cast<int>(frame_stack.size());

        switch (b->kind) {
            case K::Caller:
            case K::In:
            case K::Destroy:
            case K::CoroRootFrame:
            case K::Touch:
            case K::New:
            case K::Resume:
                return false;

            case K::This:
                // Bare #this escaping outside #field/#parent is disallowed in static frame.
                return false;

            case K::Parent: {
                int idx = resolve_frame_chain_idx(e, depth);
                if (idx == -2) return true; // resolves to dynamic Runtime parent (= lang_rt_this)
                if (idx >= 0) return false; // bare static frame pointer cannot escape
                return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos);
            }

            case K::Field: {
                // Only valid as an unconsumed expression if base is dynamic (not a static frame).
                int fidx = resolve_frame_chain_idx(b->args[0].get(), depth);
                if (fidx >= 0) return false; // static-frame #field must be consumed by #deref/#write/#drop
                return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos) &&
                       can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos);
            }

            case K::Deref:
                if (is_static_slot_field_expr(b->args[0].get(), e, /*allow_subfields=*/true, frame_stack)) return true;
                return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos);

            case K::Drop:
                if (is_static_slot_field_expr(b->args[0].get(), nullptr, /*allow_subfields=*/false, frame_stack)) return true;
                return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos);

            case K::Write:
                if (is_static_slot_field_expr(b->args[0].get(), nullptr, /*allow_subfields=*/true, frame_stack)) {
                    return can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos);
                }
                return can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos) &&
                       can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos);

            case K::Bind: {
                auto eit = analysis_.id_by_expr.find(b->args[0].get());
                if (eit == analysis_.id_by_expr.end()) return false;
                auto sit = analysis_.expr_const_syms.find(eit->second);
                if (sit == analysis_.expr_const_syms.end()) return false;
                if (!frame_has_static_slot(cur_f, sit->second)) return false;
                const auto* alloc_b = std::get_if<Ast::BuiltinExpr>(&b->args[1]->node);
                if (!alloc_b) return false;
                if (alloc_b->kind == K::AllocateVal) {
                    return can_inline_static_block_body(alloc_b->args[0].get(), frame_stack, visiting_protos) &&
                           can_inline_static_block_body(alloc_b->args[1].get(), frame_stack, visiting_protos);
                }
                if (alloc_b->kind == K::Allocate) {
                    return can_inline_static_block_body(alloc_b->args[0].get(), frame_stack, visiting_protos) &&
                           can_inline_static_block_body(alloc_b->args[1].get(), frame_stack, visiting_protos);
                }
                return false;
            }

            case K::Evaluate: {
                if (!std::holds_alternative<Ast::ValueExpr>(b->args[0]->node)) {
                    if (!can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos)) {
                        return false;
                    }
                }
                auto pid = analysis_.monomorphic_eval_proto(e);
                if (!pid) return false;
                const Ast::AstValue* av = lookup_proto_val(*pid);
                if (!av) return false;
                if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
                    return intrinsic_slots_valid_in_frame(*iv, cur_f);
                }
                if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
                    if (!ap->ast) return false;
                    uint64_t sid = expr_struct_id(ap->ast);
                    if (active_inline_protos_.count(sid) || visiting_protos.count(sid)) return false;
                    visiting_protos.insert(sid);
                    bool ok = can_inline_static_block_body(ap->ast.get(), frame_stack, visiting_protos);
                    visiting_protos.erase(sid);
                    return ok;
                }
                return false;
            }

            case K::Branch: {
                if (!can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos)) return false;
                auto check_arm = [&](const Ast::ExprPtr& arm_expr, int branch_idx) -> bool {
                    if (!std::holds_alternative<Ast::ValueExpr>(arm_expr->node)) {
                        if (!can_inline_static_block_body(arm_expr.get(), frame_stack, visiting_protos)) {
                            return false;
                        }
                    }
                    auto pid = analysis_.monomorphic_branch_proto(e, branch_idx);
                    if (!pid) return false;
                    const Ast::AstValue* av = lookup_proto_val(*pid);
                    if (!av) return false;
                    if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
                        return intrinsic_slots_valid_in_frame(*iv, cur_f);
                    }
                    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
                        if (!ap->ast) return false;
                        uint64_t sid = expr_struct_id(ap->ast);
                        if (active_inline_protos_.count(sid) || visiting_protos.count(sid)) return false;
                        visiting_protos.insert(sid);
                        bool ok = can_inline_static_block_body(ap->ast.get(), frame_stack, visiting_protos);
                        visiting_protos.erase(sid);
                        return ok;
                    }
                    return false;
                };
                return check_arm(b->args[1], 1) && check_arm(b->args[2], 2);
            }

            case K::Block: {
                if (!std::holds_alternative<Ast::ValueExpr>(b->args[0]->node)) {
                    if (!can_inline_static_block_body(b->args[0].get(), frame_stack, visiting_protos)) {
                        return false;
                    }
                }
                if (!can_inline_static_block_body(b->args[1].get(), frame_stack, visiting_protos)) {
                    return false;
                }
                auto pid = analysis_.monomorphic_block_proto(e);
                if (!pid) return false;
                const Ast::AstValue* av = lookup_proto_val(*pid);
                if (!av) return false;
                const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data);
                if (!ap || !ap->ast) return false;
                return can_inline_static_block(e, ap->ast, frame_stack, visiting_protos);
            }

            default:
                for (const auto& arg : b->args) {
                    if (!can_inline_static_block_body(arg.get(), frame_stack, visiting_protos)) {
                        return false;
                    }
                }
                return true;
        }
    }

    llvm::Value* emit_inline_static_block(const Ast::Expr* block_expr, const Ast::ExprPtr& body) {
        const int32_t b_id = analysis_.id_by_expr.at(block_expr);
        ActiveStaticFrame frame;
        frame.frame_id = b_id;
        frame.exit_bb = llvm::BasicBlock::Create(ctx_, "sf.exit", current_fn_);
        frame.exit_phi = llvm::PHINode::Create(lang_val_ty_, 2, "sf.res", frame.exit_bb);

        if (auto it = analysis_.frame_static_slots.find(b_id); it != analysis_.frame_static_slots.end()) {
            for (const auto& [sym_id, shape_id] : it->second) {
                const Ast::AstShape* sh = analysis_.shape_layout(shape_id);
                if (!sh) continue;
                std::string sname(analysis_.symbols.name(static_cast<uint32_t>(sym_id)));
                StaticSlotInfo info;
                info.sym_id = sym_id;
                info.shape_id = shape_id;
                info.size = sh->size;
                info.align = sh->align ? sh->align : 1;
                info.scalar_ty = scalar_ty_for_builtin_shape(shape_id);
                if (info.scalar_ty) {
                    info.data_alloca = create_entry_alloca(info.scalar_ty, ("sf." + sname).c_str());
                    info.shape_alloca = create_entry_alloca(i64_ty_, ("sf.sh." + sname).c_str());
                } else if (info.size > 0) {
                    auto* arr_ty = llvm::ArrayType::get(i8_ty_, info.size);
                    info.data_alloca = create_entry_alloca(arr_ty, ("sf." + sname).c_str());
                    info.data_alloca->setAlignment(llvm::Align(info.align));
                    info.shape_alloca = create_entry_alloca(i64_ty_, ("sf.sh." + sname).c_str());
                }
                frame.sym_name_to_id.emplace(std::move(sname), sym_id);
                frame.slots.emplace(sym_id, info);
            }
        }

        const uint64_t body_sid = expr_struct_id(body);
        active_inline_protos_.insert(body_sid);
        active_static_frames_.push_back(std::move(frame));

        llvm::Value* fallthrough_val = lower_expr(body);
        llvm::BasicBlock* end_bb = builder_.GetInsertBlock();

        ActiveStaticFrame finished = std::move(active_static_frames_.back());
        active_static_frames_.pop_back();
        active_inline_protos_.erase(body_sid);

        if (fallthrough_val != nullptr && end_bb && !end_bb->getTerminator()) {
            StaticFallthroughPlan ft = build_fallthrough_plan(b_id, body.get());
            llvm::Value* closed_val = fallthrough_val;
            if (ft.valid) {
                const uint64_t n = static_cast<uint64_t>(ft.fields.size());
                llvm::Value* closed_sh = nullptr;
                if (n == 0) {
                    closed_sh = builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
                    closed_val = emit_make_unit();
                } else {
                    auto* names_ty = llvm::ArrayType::get(ptr_ty_, n);
                    auto* u64s_ty = llvm::ArrayType::get(i64_ty_, n);
                    auto* muts_ty = llvm::ArrayType::get(i8_ty_, n);
                    llvm::AllocaInst* names_arr = create_entry_alloca(names_ty, "sft.names");
                    llvm::AllocaInst* lens_arr = create_entry_alloca(u64s_ty, "sft.lens");
                    llvm::AllocaInst* offs_arr = create_entry_alloca(u64s_ty, "sft.offs");
                    llvm::AllocaInst* muts_arr = create_entry_alloca(muts_ty, "sft.muts");
                    llvm::AllocaInst* subs_arr = create_entry_alloca(u64s_ty, "sft.subs");
                    llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
                    for (uint64_t i = 0; i < n; ++i) {
                        const auto& ff = ft.fields[static_cast<size_t>(i)];
                        const auto& slot = finished.slots.at(ff.sym_id);
                        llvm::Value* idx = llvm::ConstantInt::get(i64_ty_, i);
                        llvm::Value* fn_ptr = emit_bytes_global(
                            reinterpret_cast<const uint8_t*>(ff.name.data()), ff.name.size(), ".sftn");
                        llvm::Value* f_sh = (slot.size > 0)
                            ? static_cast<llvm::Value*>(builder_.CreateLoad(i64_ty_, slot.shape_alloca))
                            : builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
                        builder_.CreateStore(fn_ptr, builder_.CreateInBoundsGEP(names_ty, names_arr, {zero, idx}));
                        builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, ff.name.size()), builder_.CreateInBoundsGEP(u64s_ty, lens_arr, {zero, idx}));
                        builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, ff.offset), builder_.CreateInBoundsGEP(u64s_ty, offs_arr, {zero, idx}));
                        builder_.CreateStore(llvm::ConstantInt::get(i8_ty_, ff.mutability), builder_.CreateInBoundsGEP(muts_ty, muts_arr, {zero, idx}));
                        builder_.CreateStore(f_sh, builder_.CreateInBoundsGEP(u64s_ty, subs_arr, {zero, idx}));
                    }
                    closed_sh = builder_.CreateCall(
                        rt_fn("lang_rt_make_shape_struct", i64_ty_,
                              {ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
                        {rt_ctx_arg_,
                         llvm::ConstantInt::get(i64_ty_, ft.total_size),
                         llvm::ConstantInt::get(i64_ty_, ft.total_align),
                         llvm::ConstantInt::get(i64_ty_, n),
                         names_arr, lens_arr, offs_arr, muts_arr, subs_arr});

                    llvm::Value* dst_off = builder_.CreateCall(
                        rt_fn("lang_rt_scratch_alloc", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                        {rt_ctx_arg_, llvm::ConstantInt::get(i64_ty_, ft.total_size),
                         llvm::ConstantInt::get(i64_ty_, ft.total_align)});
                    llvm::Value* dst_base = scratch_data_ptr(dst_off);
                    if (ft.total_size > 0) {
                        builder_.CreateMemSet(
                            dst_base, llvm::ConstantInt::get(i8_ty_, 0),
                            llvm::ConstantInt::get(i64_ty_, ft.total_size),
                            llvm::MaybeAlign(static_cast<unsigned>(ft.total_align)));
                    }
                    for (const auto& ff : ft.fields) {
                        if (ff.size == 0) continue;
                        const auto& slot = finished.slots.at(ff.sym_id);
                        llvm::Value* f_dst = (ff.offset == 0)
                            ? dst_base
                            : builder_.CreateInBoundsGEP(i8_ty_, dst_base, llvm::ConstantInt::get(i64_ty_, ff.offset));
                        if (slot.scalar_ty) {
                            llvm::Value* sv = builder_.CreateLoad(slot.scalar_ty, slot.data_alloca);
                            builder_.CreateStore(sv, f_dst);
                        } else {
                            builder_.CreateMemCpy(
                                f_dst, llvm::MaybeAlign(static_cast<unsigned>(ff.align)),
                                slot.data_alloca, llvm::MaybeAlign(static_cast<unsigned>(slot.align)),
                                llvm::ConstantInt::get(i64_ty_, ff.size));
                        }
                    }
                    closed_val = make_lang_val(closed_sh, dst_off);
                }
            }
            finished.exit_phi->addIncoming(closed_val, builder_.GetInsertBlock());
            builder_.CreateBr(finished.exit_bb);
        }

        builder_.SetInsertPoint(finished.exit_bb);
        if (finished.exit_phi->getNumIncomingValues() == 0) {
            finished.exit_phi->eraseFromParent();
            builder_.CreateUnreachable();
            return nullptr;
        }
        return finished.exit_phi;
    }

    llvm::Value* try_emit_inline_static_block(
        const Ast::BuiltinExpr& b,
        const Ast::Expr* expr,
        bool unwrap_deref) {
        if (auto pid = analysis_.monomorphic_block_proto(expr)) {
            if (const Ast::AstValue* av = lookup_proto_val(*pid)) {
                if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data); ap && ap->ast) {
                    std::vector<int32_t> outer_ids;
                    outer_ids.reserve(active_static_frames_.size());
                    for (const auto& f : active_static_frames_) outer_ids.push_back(f.frame_id);
                    std::unordered_set<uint64_t> visiting;
                    if (can_inline_static_block(expr, ap->ast, outer_ids, visiting)) {
                        if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                            if (!lower_expr(b.args[0])) return nullptr;
                        }
                        llvm::Value* mut_val = nullptr;
                        if (!unwrap_deref || !std::holds_alternative<Ast::ValueExpr>(b.args[1]->node)) {
                            mut_val = lower_expr(b.args[1]);
                            if (!mut_val) return nullptr;
                        }
                        llvm::Value* out = emit_inline_static_block(expr, ap->ast);
                        if (!out) return nullptr;
                        if (unwrap_deref) {
                            return out;
                        }
                        llvm::Value* is_mut = emit_read_scalar(mut_val, i8_ty_);
                        return builder_.CreateCall(
                            rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                            {rt_ctx_arg_, out, is_mut});
                    }
                }
            }
        }
        return nullptr;
    }

    llvm::Value* emit_inline_monomorphic_proto_in_static_frame(int32_t proto_id) {
        const Ast::AstValue* av = lookup_proto_val(proto_id);
        if (!av) return nullptr;
        if (const auto* iv = std::get_if<Ast::IntrinsicVal>(&av->data)) {
            return emit_intrinsic_body(*iv);
        }
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data)) {
            if (!ap->ast) return nullptr;
            const uint64_t sid = expr_struct_id(ap->ast);
            active_inline_protos_.insert(sid);
            llvm::Value* res = lower_expr(ap->ast);
            active_inline_protos_.erase(sid);
            return res;
        }
        return nullptr;
    }

    llvm::Function* try_monomorphic_target(const Ast::Expr* expr, int branch_idx = 0) {
        std::optional<int32_t> pid;
        if (branch_idx == 0) {
            if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
                if (b->kind == Ast::BuiltinKind::Evaluate) pid = analysis_.monomorphic_eval_proto(expr);
                else if (b->kind == Ast::BuiltinKind::Block) pid = analysis_.monomorphic_block_proto(expr);
            }
        } else {
            pid = analysis_.monomorphic_branch_proto(expr, branch_idx);
        }
        return pid ? resolve_direct_proto_fn(*pid) : nullptr;
    }

    llvm::Value* lower_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr) {
        using K = Ast::BuiltinKind;

        if (!active_static_frames_.empty()) {
            if (b.kind == K::Parent && resolve_active_static_frame_idx(expr) == -2) {
                return builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
            }
            if (b.kind == K::Bind) {
                auto eit = analysis_.id_by_expr.find(b.args[0].get());
                const int32_t sym_id = analysis_.expr_const_syms.at(eit->second);
                StaticSlotInfo& slot = active_static_frames_.back().slots.at(sym_id);
                const auto& alloc_b = std::get<Ast::BuiltinExpr>(b.args[1]->node);
                if (alloc_b.kind == K::AllocateVal) {
                    llvm::Value* v = lower_expr(alloc_b.args[0]);
                    if (!v) return nullptr;
                    if (!std::holds_alternative<Ast::ValueExpr>(alloc_b.args[1]->node)) {
                        if (!lower_expr(alloc_b.args[1])) return nullptr;
                    }
                    emit_store_static_slot(slot, v);
                } else {
                    // Allocate (uninitialized): zero-initialize static slot
                    llvm::Value* sh_ptr_val = lower_expr(alloc_b.args[0]);
                    if (!sh_ptr_val) return nullptr;
                    if (!std::holds_alternative<Ast::ValueExpr>(alloc_b.args[1]->node)) {
                        if (!lower_expr(alloc_b.args[1])) return nullptr;
                    }
                    if (slot.size > 0) {
                        llvm::Value* target_sh = emit_read_scalar(sh_ptr_val, i64_ty_);
                        builder_.CreateStore(target_sh, slot.shape_alloca);
                        if (slot.scalar_ty) {
                            builder_.CreateStore(llvm::Constant::getNullValue(slot.scalar_ty), slot.data_alloca);
                        } else {
                            builder_.CreateMemSet(
                                slot.data_alloca, llvm::ConstantInt::get(i8_ty_, 0),
                                llvm::ConstantInt::get(i64_ty_, slot.size),
                                llvm::MaybeAlign(static_cast<unsigned>(slot.align)));
                        }
                    }
                }
                return emit_make_raw1(1);
            }
            if (b.kind == K::Deref) {
                if (auto ft = resolve_static_field_chain(b.args[0].get(), expr)) {
                    return emit_load_static_field(*ft);
                }
            }
            if (b.kind == K::Write) {
                if (auto ft = resolve_static_field_chain(b.args[0].get(), nullptr)) {
                    llvm::Value* v = lower_expr(b.args[1]);
                    if (!v) return nullptr;
                    emit_store_static_field(*ft, v);
                    return emit_make_unit();
                }
            }
            if (b.kind == K::Drop) {
                if (resolve_static_slot_target(b.args[0].get()) != nullptr) {
                    return emit_make_unit();
                }
            }
        }

        if (b.kind == K::Deref) {
            if (const auto* inner_b = std::get_if<Ast::BuiltinExpr>(&b.args[0]->node);
                inner_b && inner_b->kind == K::Block) {
                if (llvm::Value* res = try_emit_inline_static_block(*inner_b, b.args[0].get(), /*unwrap_deref=*/true)) {
                    return res;
                }
            }
        }

        if (b.kind == K::Evaluate) {
            if (!active_static_frames_.empty()) {
                if (auto pid = analysis_.monomorphic_eval_proto(expr)) {
                    if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                        if (!lower_expr(b.args[0])) return nullptr;
                    }
                    return emit_inline_monomorphic_proto_in_static_frame(*pid);
                }
            }
            if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
                if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                    if (!lower_expr(b.args[0])) return nullptr;
                }
                return emit_direct_proto_and_check_break(direct_fn);
            }
        } else if (b.kind == K::Block) {
            if (llvm::Value* res = try_emit_inline_static_block(b, expr, /*unwrap_deref=*/false)) {
                return res;
            }
            if (llvm::Function* direct_fn = try_monomorphic_target(expr)) {
                if (!std::holds_alternative<Ast::ValueExpr>(b.args[0]->node)) {
                    if (!lower_expr(b.args[0])) return nullptr;
                }
                llvm::Value* mut_val = lower_expr(b.args[1]);
                if (!mut_val) return nullptr;
                llvm::Value* is_mut = emit_read_scalar(mut_val, i8_ty_);
                return builder_.CreateCall(
                    rt_fn("lang_rt_block_fn", lang_val_ty_, {ptr_ty_, ptr_ty_, i8_ty_}),
                    {rt_ctx_arg_, direct_fn, is_mut});
            }
        } else if (b.kind == K::Branch) {
            llvm::Value* cond_val = lower_expr(b.args[0]);
            if (!cond_val) return nullptr;
            llvm::Value* cond_i8 = emit_read_scalar(cond_val, i8_ty_);
            llvm::Value* cond_i1 = builder_.CreateICmpNE(cond_i8, llvm::ConstantInt::get(i8_ty_, 0), "br.cond");

            auto* then_bb = llvm::BasicBlock::Create(ctx_, "br.then", current_fn_);
            auto* else_bb = llvm::BasicBlock::Create(ctx_, "br.else", current_fn_);
            auto* merge_bb = llvm::BasicBlock::Create(ctx_, "br.merge", current_fn_);
            builder_.CreateCondBr(cond_i1, then_bb, else_bb);

            auto lower_branch_arm = [&](const Ast::ExprPtr& arm_expr, int branch_idx) -> llvm::Value* {
                if (!active_static_frames_.empty()) {
                    if (auto pid = analysis_.monomorphic_branch_proto(expr, branch_idx)) {
                        if (!std::holds_alternative<Ast::ValueExpr>(arm_expr->node)) {
                            if (!lower_expr(arm_expr)) return nullptr;
                        }
                        return emit_inline_monomorphic_proto_in_static_frame(*pid);
                    }
                }
                if (llvm::Function* direct_fn = try_monomorphic_target(expr, branch_idx)) {
                    if (!std::holds_alternative<Ast::ValueExpr>(arm_expr->node)) {
                        if (!lower_expr(arm_expr)) return nullptr;
                    }
                    return emit_direct_proto_and_check_break(direct_fn);
                }
                llvm::Value* pv = lower_expr(arm_expr);
                if (!pv) return nullptr;
                return emit_eval_proto_and_check_break(pv);
            };

            builder_.SetInsertPoint(then_bb);
            llvm::Value* then_val = lower_branch_arm(b.args[1], 1);
            llvm::BasicBlock* then_end = builder_.GetInsertBlock();
            bool then_falls_to_merge = false;
            if (then_val && !then_end->getTerminator()) {
                builder_.CreateBr(merge_bb);
                then_falls_to_merge = true;
            }

            builder_.SetInsertPoint(else_bb);
            llvm::Value* else_val = lower_branch_arm(b.args[2], 2);
            llvm::BasicBlock* else_end = builder_.GetInsertBlock();
            bool else_falls_to_merge = false;
            if (else_val && !else_end->getTerminator()) {
                builder_.CreateBr(merge_bb);
                else_falls_to_merge = true;
            }

            builder_.SetInsertPoint(merge_bb);
            llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "br.res");
            if (then_falls_to_merge) {
                phi->addIncoming(then_val, then_end);
            }
            if (else_falls_to_merge) {
                phi->addIncoming(else_val, else_end);
            }
            if (phi->getNumIncomingValues() == 0) {
                phi->eraseFromParent();
                builder_.CreateUnreachable();
                return nullptr;
            }
            return phi;
        }

        std::vector<llvm::Value*> args;
        args.reserve(b.args.size());
        for (const auto& arg_expr : b.args) {
            llvm::Value* av = lower_expr(arg_expr);
            if (!av) {
                return nullptr;
            }
            args.push_back(av);
        }

        switch (b.kind) {
            case K::This:
                return builder_.CreateCall(rt_fn("lang_rt_this", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case K::Caller:
                return builder_.CreateCall(rt_fn("lang_rt_caller", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});
            case K::In:
                return builder_.CreateCall(rt_fn("lang_rt_in", lang_val_ty_, {ptr_ty_}), {rt_ctx_arg_});

            case K::Parent:
                return builder_.CreateCall(
                    rt_fn("lang_rt_parent", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0]});
            case K::Field:
                return builder_.CreateCall(
                    rt_fn("lang_rt_field", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0], args[1]});
            case K::Shape:
                return builder_.CreateCall(
                    rt_fn("lang_rt_shape", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0]});

            case K::Allocate: {
                llvm::Value* is_mut = emit_read_scalar(args[1], i8_ty_);
                return builder_.CreateCall(
                    rt_fn("lang_rt_alloc", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                    {rt_ctx_arg_, args[0], is_mut});
            }
            case K::AllocateVal: {
                llvm::Value* is_mut = emit_read_scalar(args[1], i8_ty_);
                return builder_.CreateCall(
                    rt_fn("lang_rt_alloc_val", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                    {rt_ctx_arg_, args[0], is_mut});
            }
            case K::Touch:
                builder_.CreateCall(rt_fn("lang_rt_touch", void_ty_, {ptr_ty_, lang_val_ty_}), {rt_ctx_arg_, args[0]});
                return emit_make_unit();
            case K::Bind:
                return builder_.CreateCall(
                    rt_fn("lang_rt_bind", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0], args[1]});
            case K::Drop:
                builder_.CreateCall(rt_fn("lang_rt_drop", void_ty_, {ptr_ty_, lang_val_ty_}), {rt_ctx_arg_, args[0]});
                return emit_make_unit();

            case K::Deref:
                return builder_.CreateCall(
                    rt_fn("lang_rt_deref", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0]});
            case K::Write:
                builder_.CreateCall(
                    rt_fn("lang_rt_write", void_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0], args[1]});
                return emit_make_unit();

            case K::Evaluate:
                return emit_eval_proto_and_check_break(args[0]);
            case K::Block: {
                llvm::Value* is_mut = emit_read_scalar(args[1], i8_ty_);
                return builder_.CreateCall(
                    rt_fn("lang_rt_block", lang_val_ty_, {ptr_ty_, lang_val_ty_, i8_ty_}),
                    {rt_ctx_arg_, args[0], is_mut});
            }
            case K::Branch: {
                llvm::Value* cond_i8 = emit_read_scalar(args[0], i8_ty_);
                llvm::Value* cond_i1 = builder_.CreateICmpNE(cond_i8, llvm::ConstantInt::get(i8_ty_, 0), "br.cond");

                auto* then_bb = llvm::BasicBlock::Create(ctx_, "br.then", current_fn_);
                auto* else_bb = llvm::BasicBlock::Create(ctx_, "br.else", current_fn_);
                auto* merge_bb = llvm::BasicBlock::Create(ctx_, "br.merge", current_fn_);
                builder_.CreateCondBr(cond_i1, then_bb, else_bb);

                builder_.SetInsertPoint(then_bb);
                llvm::Value* then_val = emit_eval_proto_and_check_break(args[1]);
                llvm::BasicBlock* then_end = builder_.GetInsertBlock();
                builder_.CreateBr(merge_bb);

                builder_.SetInsertPoint(else_bb);
                llvm::Value* else_val = emit_eval_proto_and_check_break(args[2]);
                llvm::BasicBlock* else_end = builder_.GetInsertBlock();
                builder_.CreateBr(merge_bb);

                builder_.SetInsertPoint(merge_bb);
                llvm::PHINode* phi = builder_.CreatePHI(lang_val_ty_, 2, "br.res");
                phi->addIncoming(then_val, then_end);
                phi->addIncoming(else_val, else_end);
                return phi;
            }
            case K::Break:
                emit_break_current(args[0]);
                return nullptr;

            case K::Destroy:
                return builder_.CreateCall(
                    rt_fn("lang_rt_destroy", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0]});
            case K::CoroRootFrame:
                return builder_.CreateCall(
                    rt_fn("lang_rt_coro_root_frame", lang_val_ty_, {ptr_ty_, lang_val_ty_}),
                    {rt_ctx_arg_, args[0]});

            case K::New:
            case K::Resume:
                throw std::runtime_error(
                    "LlvmBackend (Step 0c): coroutine #new/#resume lowering lands in Slice 3");
        }
        throw std::runtime_error("LlvmBackend: unknown BuiltinKind");
    }

    llvm::Value* lower_expr(const Ast::ExprPtr& expr) {
        if (!expr) {
            throw std::runtime_error("LlvmBackend: null ExprPtr");
        }
        return std::visit(
            [&](const auto& node) -> llvm::Value* {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, Ast::ValueExpr>) {
                    return lower_value(node.value);
                } else if constexpr (std::is_same_v<T, Ast::SequenceExpr>) {
                    if (node.items.empty()) {
                        return emit_make_unit();
                    }
                    llvm::Value* last = nullptr;
                    for (size_t i = 0; i < node.items.size(); ++i) {
                        const bool is_last = (i + 1 == node.items.size());
                        llvm::Value* stmt_mark = nullptr;
                        if (!is_last) {
                            stmt_mark = builder_.CreateCall(
                                rt_fn("lang_rt_scratch_mark", i64_ty_, {ptr_ty_}), {rt_ctx_arg_});
                        }
                        llvm::Value* v = lower_expr(node.items[i]);
                        if (!v) {
                            return nullptr;
                        }
                        if (!is_last) {
                            builder_.CreateCall(
                                rt_fn("lang_rt_scratch_reset", void_ty_, {ptr_ty_, i64_ty_}),
                                {rt_ctx_arg_, stmt_mark});
                        } else {
                            last = v;
                        }
                    }
                    return last;
                } else if constexpr (std::is_same_v<T, Ast::BuiltinExpr>) {
                    return lower_builtin(node, expr.get());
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
    llvm::IntegerType* i16_ty_;
    llvm::IntegerType* i32_ty_;
    llvm::IntegerType* i64_ty_;
    llvm::Type* f32_ty_;
    llvm::Type* f64_ty_;
    llvm::StructType* lang_val_ty_;

    llvm::Function* current_fn_ = nullptr;
    llvm::Value* rt_ctx_arg_ = nullptr;
    llvm::Value* out_is_break_arg_ = nullptr;
    llvm::Value* sub_brk_slot_ = nullptr;
    llvm::Value* entry_mark_ = nullptr;
    Analysis::AnalysisResult analysis_;
    uint64_t proto_counter_ = 0;
    uint64_t next_struct_id_ = 1;
    uint64_t const_data_size_ = 0;
    uint64_t const_data_max_align_ = 8;
    llvm::GlobalVariable* const_ctx_gv_ = nullptr;
    llvm::GlobalVariable* const_shapes_gv_ = nullptr;
    llvm::GlobalVariable* const_data_gv_ = nullptr;
    llvm::Function* const_init_fn_ = nullptr;
    std::vector<ConstEntry> const_entries_;
    std::unordered_map<uint64_t, uint32_t> const_id_by_struct_id_;
    std::unordered_map<const Ast::Expr*, uint64_t> expr_ptr_id_;
    std::unordered_map<std::string, uint64_t> intern_key_id_;
    std::unordered_map<uint64_t, llvm::Function*> ast_proto_fn_cache_;
    std::unordered_map<std::string, llvm::Function*> intrinsic_fn_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> bytes_global_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> cstr_global_cache_;
    std::vector<ActiveStaticFrame> active_static_frames_;
    std::unordered_set<uint64_t> active_inline_protos_;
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

    HybridLowerer lowerer(ctx, mod);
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
