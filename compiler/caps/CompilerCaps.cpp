#include "Capabilities.h"
#include "../backend/LlvmBackend.h"
#include "../opt/AstConstProp.h"
#include "../opt/AstInline.h"
#include "../eval/Evaluator.h"
#include "../runtime/AstValueBridge.h"
#include "../runtime/Profiler.h"
#include <chrono>

#include "../ast/Ast.h"
#include "../ast/AstCodec.h"
#include "../ast/AstPrinter.h"
#include "../ast/PackFormat.h"
#include "EmbeddedStub.h"
#include "../parser/Layer0.h"

#include <array>
#include <deque>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace reverSilly::Lang::Caps::CapabilitiesDetail {

namespace {

// Explicit AST handle arena owned by Lang via ast.new_arena / ast.destroy_arena.
// std::deque guarantees pointer stability on emplace_back.
struct AstArena {
    std::deque<Ast::ExprPtr> nodes;
    std::deque<std::shared_ptr<const Opt::ConstPropAnalysis>> analyses;

    uint64_t alloc(Ast::ExprPtr expr) {
        nodes.push_back(std::move(expr));
        return reinterpret_cast<uint64_t>(&nodes.back());
    }
    uint64_t alloc_analysis(std::shared_ptr<const Opt::ConstPropAnalysis> an) {
        analyses.push_back(std::move(an));
        return reinterpret_cast<uint64_t>(&analyses.back());
    }
};

// Explicit Frontend + PEG handle arena owned by Lang via syntax.new_layer0 / syntax.destroy_frontend.
struct FrontendArena {
    Parser::Frontend frontend;
    std::deque<Peg::PegExprPtr> peg_nodes;
    AstArena* active_parse_arena = nullptr;

    uint64_t alloc_peg(Peg::PegExprPtr expr) {
        peg_nodes.push_back(std::move(expr));
        return reinterpret_cast<uint64_t>(&peg_nodes.back());
    }
};

template <typename T>
T* load_handle_ptr(uint64_t raw, const char* err_msg) {
    if (raw == 0) throw std::runtime_error(err_msg);
    return reinterpret_cast<T*>(raw);
}

AstArena* load_ast_arena(const StructView& args) {
    return load_handle_ptr<AstArena>(args.u64("arena"), "capabilities.ast: null arena handle");
}
Ast::ExprPtr load_ast_node(uint64_t h) {
    return *load_handle_ptr<const Ast::ExprPtr>(h, "capabilities.ast: null AST handle");
}
std::shared_ptr<const Opt::ConstPropAnalysis> load_analysis_handle(uint64_t h) {
    auto* slot = load_handle_ptr<std::shared_ptr<const Opt::ConstPropAnalysis>>(
        h, "capabilities.opt: null analysis handle");
    if (!*slot) {
        throw std::runtime_error("capabilities.opt: analysis handle already released");
    }
    return *slot;
}
Opt::ConstPropOptions parse_constprop_options(const StructView& args, const char* ctx) {
    Opt::ConstPropOptions opts;
    if (auto o = args.try_struct("options")) {
        if (o->try_field_ptr("enabled"))           opts.enabled = o->flag("enabled");
        if (o->try_field_ptr("max_struct_fields")) opts.max_struct_fields = static_cast<size_t>(o->u64("max_struct_fields"));
        if (o->try_field_ptr("max_struct_depth"))  opts.max_struct_depth = static_cast<size_t>(o->u64("max_struct_depth"));
        if (auto tp = o->try_symbol_name("trap_policy")) {
            if (*tp == "preserve")    opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
            else if (*tp == "warn")   opts.trap_policy = Opt::TrapPolicy::WarnOnGuaranteedTrap;
            else if (*tp == "reject") opts.trap_policy = Opt::TrapPolicy::RejectUnconditional;
            else {
                throw std::runtime_error(
                    std::string(ctx) + ": unsupported options.trap_policy '" +
                    std::string(*tp) + "' (expected 'preserve', 'warn', or 'reject')");
            }
        }
    }
    return opts;
}
FrontendArena* load_frontend_arena(const StructView& args) {
    return load_handle_ptr<FrontendArena>(args.u64("fe"), "capabilities.syntax: null frontend handle");
}
Peg::PegExprPtr load_peg_node(uint64_t h) {
    return *load_handle_ptr<const Peg::PegExprPtr>(h, "capabilities.syntax: null PEG handle");
}
const Peg::Evaluator<Ast::ExprPtr>::Context* load_cst_ctx(const StructView& args) {
    return load_handle_ptr<const Peg::Evaluator<Ast::ExprPtr>::Context>(
        args.u64("node"), "capabilities.syntax: null CST node handle");
}

template <typename T>
std::vector<T> read_positional_handles(Runtime::RuntimeContext& r, const char* null_err) {
    auto pos = read_positional(r);
    std::vector<T> out;
    out.reserve(pos.size());
    for (const auto& v : pos) out.push_back(*load_handle_ptr<const T>(r.as<uint64_t>(v), null_err));
    return out;
}

void read_stack_options(const StructView& opts, const char* ctx, uint64_t& frame_bytes, uint64_t& scratch_bytes) {
    auto read_pos_u64 = [&](std::string_view fname, uint64_t& dst) {
        if (opts.try_field_ptr(fname)) {
            dst = opts.u64(fname);
            if (dst == 0) throw std::runtime_error(std::string(ctx) + ": options." + std::string(fname) + " must be > 0");
        }
    };
    read_pos_u64("frame_bytes", frame_bytes);
    read_pos_u64("scratch_bytes", scratch_bytes);
}

Runtime::Value build_emit_artifact(
    Runtime::RuntimeContext& rt, std::string_view kind, std::string_view format,
    std::string_view arch, std::string_view os, std::string_view abi,
    std::string_view entry, std::span<const uint8_t> bytes) {
    uint64_t bytes_sh = rt.shapes.intern_leaf(bytes.size(), 1);
    Runtime::Value bytes_view{bytes_sh, bytes.empty() ? nullptr : const_cast<uint8_t*>(bytes.data())};
    return build_struct(rt, {
        {"kind",   make_sym(rt, kind)},
        {"format", make_sym(rt, format)},
        {"target", build_struct(rt, {
            {"arch", make_sym(rt, arch)},
            {"os",   make_sym(rt, os)},
            {"abi",  make_sym(rt, abi)},
        })},
        {"meta",   build_struct(rt, {
            {"entry",     make_sym(rt, entry)},
            {"link_libs", rt.make_unit()},
        })},
        {"bytes",  bytes_view},
    });
}

uint64_t static_any_peg_handle() {
    static const Peg::PegExprPtr kAny = Peg::any_byte();
    return reinterpret_cast<uint64_t>(&kAny);
}

uint64_t static_eof_peg_handle() {
    static const Peg::PegExprPtr kEof = Peg::eof();
    return reinterpret_cast<uint64_t>(&kEof);
}

} // namespace

Runtime::Value build_ast_module(Runtime::RuntimeContext& rt) {
    return build_struct(rt, {
        {"new_arena", native_proto(rt, "capabilities.ast.new_arena", [](Runtime::RuntimeContext& r) {
            auto* arena = new AstArena();
            return r.make_handle(reinterpret_cast<uint64_t>(arena));
        })},
        {"destroy_arena", native_proto(rt, "capabilities.ast.destroy_arena", [](Runtime::RuntimeContext& r) {
            delete reinterpret_cast<AstArena*>(frame_view(r, "capabilities.ast.destroy_arena").u64("arena"));
            return r.make_unit();
        })},
        {"word", native_proto(rt, "capabilities.ast.word", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.ast.word");
            return r.make_handle(load_ast_arena(a)->alloc(Ast::make_symbol_expr(std::string(a.symbol_name("sym")))));
        })},
        {"builtin", native_proto(rt, "capabilities.ast.builtin", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.ast.builtin");
            std::string_view name = a.symbol_name("kind");
            const auto& tbl = Parser::builtin_table();
            auto it = tbl.find(name);
            if (it == tbl.end()) throw std::runtime_error("capabilities.ast.builtin: unknown builtin '" + std::string(name) + "'");
            auto args = read_positional_handles<Ast::ExprPtr>(r, "capabilities.ast: null AST handle");
            if (!it->second.accepts_arity(args.size())) {
                throw std::runtime_error("capabilities.ast.builtin: arity mismatch for '" + std::string(name) + "'");
            }
            return r.make_handle(load_ast_arena(a)->alloc(Ast::make_expr<Ast::BuiltinExpr>(it->second.kind, std::move(args))));
        })},
        {"seq", native_proto(rt, "capabilities.ast.seq", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.ast.seq");
            auto items = read_positional_handles<Ast::ExprPtr>(r, "capabilities.ast: null AST handle");
            if (items.empty()) throw std::runtime_error("capabilities.ast.seq: sequence must be non-empty");
            return r.make_handle(load_ast_arena(a)->alloc(Ast::make_expr<Ast::SequenceExpr>(std::move(items))));
        })},
        {"value", native_proto(rt, "capabilities.ast.value", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.ast.value");
            return r.make_handle(load_ast_arena(a)->alloc(Ast::make_expr<Ast::ValueExpr>(Runtime::reify_ast_value(r, a.value("val")))));
        })},
        {"proto", native_proto(rt, "capabilities.ast.proto", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.ast.proto");
            Ast::ExprPtr expr = load_ast_node(a.u64("ast"));
            return r.make_handle(load_ast_arena(a)->alloc(Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{std::move(expr)}))));
        })},
        {"proto_desc", native_proto(rt, "capabilities.ast.proto_desc", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.ast.proto_desc");
            Ast::ExprPtr expr = load_ast_node(a.u64("ast"));
            return r.make_proto_desc(r.proto_descs.intern_ast(std::move(expr)));
        })},
        {"to_text", native_proto(rt, "capabilities.ast.to_text", [](Runtime::RuntimeContext& r) {
            return r.make_raw_bytes(Ast::to_text(load_ast_node(frame_view(r, "capabilities.ast.to_text").u64("ast"))));
        })},
        {"serialize", native_proto(rt, "capabilities.ast.serialize", [](Runtime::RuntimeContext& r) {
            std::vector<uint8_t> bytes = Ast::serialize(load_ast_node(frame_view(r, "capabilities.ast.serialize").u64("ast")));
            return r.make_raw_bytes(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        })},
        {"deserialize", native_proto(rt, "capabilities.ast.deserialize", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.ast.deserialize");
            return r.make_handle(load_ast_arena(a)->alloc(Ast::deserialize(a.raw_bytes("bytes"))));
        })},
    });
}

Runtime::Value build_syntax_module(Runtime::RuntimeContext& rt) {
    return build_struct(rt, {
        {"new_layer0", native_proto(rt, "capabilities.syntax.new_layer0", [](Runtime::RuntimeContext& r) {
            auto* fe = new FrontendArena();
            return r.make_handle(reinterpret_cast<uint64_t>(fe));
        })},
        {"destroy_frontend", native_proto(rt, "capabilities.syntax.destroy_frontend", [](Runtime::RuntimeContext& r) {
            delete reinterpret_cast<FrontendArena*>(frame_view(r, "capabilities.syntax.destroy_frontend").u64("fe"));
            return r.make_unit();
        })},
        {"lit", native_proto(rt, "capabilities.syntax.lit", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.lit");
            return r.make_handle(load_frontend_arena(a)->alloc_peg(Peg::lit(std::string(a.symbol_name("sym")))));
        })},
        {"range", native_proto(rt, "capabilities.syntax.range", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.range");
            return r.make_handle(load_frontend_arena(a)->alloc_peg(Peg::range(a.u8("lo"), a.u8("hi"))));
        })},
        {"ref", native_proto(rt, "capabilities.syntax.ref", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.ref");
            FrontendArena* fe = load_frontend_arena(a);
            return r.make_handle(fe->alloc_peg(fe->frontend.grammar.ref(a.symbol_name("name"))));
        })},
        {"any", rt.make_handle(static_any_peg_handle())},
        {"eof", rt.make_handle(static_eof_peg_handle())},
        {"seq", native_proto(rt, "capabilities.syntax.seq", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.seq");
            auto items = read_positional_handles<Peg::PegExprPtr>(r, "capabilities.syntax: null PEG handle");
            return r.make_handle(load_frontend_arena(a)->alloc_peg(Peg::seq(std::move(items))));
        })},
        {"choice", native_proto(rt, "capabilities.syntax.choice", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.choice");
            auto alts = read_positional_handles<Peg::PegExprPtr>(r, "capabilities.syntax: null PEG handle");
            return r.make_handle(load_frontend_arena(a)->alloc_peg(Peg::choice(std::move(alts))));
        })},
        {"repeat", native_proto(rt, "capabilities.syntax.repeat", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.repeat");
            return r.make_handle(load_frontend_arena(a)->alloc_peg(
                std::make_shared<Peg::PegExpr>(Peg::RepeatExpr{load_peg_node(a.u64("body")), a.u64("min"), a.u64("max")})));
        })},
        {"lookahead", native_proto(rt, "capabilities.syntax.lookahead", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.lookahead");
            return r.make_handle(load_frontend_arena(a)->alloc_peg(
                std::make_shared<Peg::PegExpr>(Peg::LookaheadExpr{load_peg_node(a.u64("body")), a.flag("positive")})));
        })},
        {"get_rule", native_proto(rt, "capabilities.syntax.get_rule", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.get_rule");
            FrontendArena* fe = load_frontend_arena(a);
            Peg::PegExprPtr expr = fe->frontend.grammar.get_expr(a.symbol_name("name"));
            return r.make_handle(expr ? fe->alloc_peg(std::move(expr)) : 0ULL);
        })},
        {"set_rule", native_proto(rt, "capabilities.syntax.set_rule", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.set_rule");
            FrontendArena* fe = load_frontend_arena(a);
            uint64_t handler_proto = a.u64("handler");
            Peg::RuleId id = fe->frontend.grammar.define(a.symbol_name("name"), load_peg_node(a.u64("expr")), a.flag("hidden"));
            if (handler_proto != 0) {
                Runtime::RuntimeContext* rt_ptr = &r;
                fe->frontend.evaluator.on(id, [fe, rt_ptr, handler_proto](const auto& ctx) -> Ast::ExprPtr {
                    Runtime::BlockScope scope(*rt_ptr);
                    scope.bind_seed(rt_ptr->symbols.intern("node"), rt_ptr->make_handle(reinterpret_cast<uint64_t>(&ctx)), false);
                    scope.bind_seed(rt_ptr->symbols.intern("arena"), rt_ptr->make_handle(reinterpret_cast<uint64_t>(fe->active_parse_arena)), false);
                    Runtime::SymbolId caps_sym = rt_ptr->symbols.intern("capabilities");
                    if (Runtime::PointerLayout root_caps = rt_ptr->active_coro->root_frame()->field(caps_sym); !root_caps.is_null()) {
                        scope.bind_seed(caps_sym, rt_ptr->deref(root_caps), false);
                    }
                    Runtime::Value res_handle_val = Eval::Evaluator(*rt_ptr).eval_proto_sync(handler_proto);
                    return load_ast_node(rt_ptr->as<uint64_t>(res_handle_val));
                });
            }
            return r.make_unit();
        })},
        {"parse", native_proto(rt, "capabilities.syntax.parse", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.parse");
            FrontendArena* fe = load_frontend_arena(a);
            AstArena* arena = load_ast_arena(a);
            std::string raw = a.string_bytes("src");
            std::string_view source(raw);

            const bool prof = Runtime::Profiler::enabled();
            const auto t0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const uint64_t ep0 = prof ? Runtime::Profiler::eval_proto_count() : 0;

            AstArena* prev_arena = fe->active_parse_arena;
            fe->active_parse_arena = arena;
            Ast::ExprPtr root;
            try {
                root = fe->frontend.parse(source);
            } catch (...) {
                fe->active_parse_arena = prev_arena;
                throw;
            }
            fe->active_parse_arena = prev_arena;

            if (prof) {
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                Runtime::Profiler::log_parse(source, ms, Runtime::Profiler::eval_proto_count() - ep0);
            }
            return r.make_handle(arena->alloc(std::move(root)));
        })},
        {"cst_child_count", native_proto(rt, "capabilities.syntax.cst_child_count", [](Runtime::RuntimeContext& r) {
            return r.push<uint64_t>(r.shapes.raw8_shape, load_cst_ctx(frame_view(r, "capabilities.syntax"))->size());
        })},
        {"cst_view_sym", native_proto(rt, "capabilities.syntax.cst_view_sym", [](Runtime::RuntimeContext& r) {
            return r.make_symbol(r.symbols.intern(load_cst_ctx(frame_view(r, "capabilities.syntax"))->view()));
        })},
        {"cst_view_bytes", native_proto(rt, "capabilities.syntax.cst_view_bytes", [](Runtime::RuntimeContext& r) {
            return r.make_raw_bytes(load_cst_ctx(frame_view(r, "capabilities.syntax"))->view());
        })},
        {"cst_child_view_sym", native_proto(rt, "capabilities.syntax.cst_child_view_sym", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.cst_child_view_sym");
            return r.make_symbol(r.symbols.intern(load_cst_ctx(a)->child_view(a.u64("index"))));
        })},
        {"cst_eval_child", native_proto(rt, "capabilities.syntax.cst_eval_child", [](Runtime::RuntimeContext& r) {
            auto a = frame_view(r, "capabilities.syntax.cst_eval_child");
            return r.make_handle(load_ast_arena(a)->alloc(load_cst_ctx(a)->evaluate_child(a.u64("index"))));
        })},
    });
}

constexpr std::string_view host_arch_name() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__riscv) && (__riscv_xlen == 64)
    return "riscv64";
#else
    return "unknown";
#endif
}

constexpr std::string_view host_os_name() noexcept {
#if defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#else
    return "unknown";
#endif
}

constexpr std::string_view host_abi_name() noexcept {
#if defined(__APPLE__)
    return "apple";
#elif defined(_MSC_VER)
    return "msvc";
#elif defined(__GLIBC__)
    return "gnu";
#elif defined(__linux__)
    return "musl";
#else
    return "unknown";
#endif
}

Runtime::Value build_backends_module(Runtime::RuntimeContext& rt) {
    // Target backends consume compile-time Core IR (`Ast` handle), never host `Prototype` objects.
    Runtime::Value interpreter_mod = build_struct(rt, {
        {"run", native_proto(rt, "capabilities.backends.interpreter.run", [](Runtime::RuntimeContext& r) {
            const bool prof = Runtime::Profiler::enabled();
            const auto t0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const uint64_t ep0 = prof ? Runtime::Profiler::eval_proto_count() : 0;

            auto args = frame_view(r, "capabilities.backends.interpreter.run");
            Ast::ExprPtr expr = load_ast_node(args.u64("ast"));
            uint64_t frame_bytes = Utility::VirtualStack::kDefaultReserveBytes;
            uint64_t scratch_bytes = Utility::VirtualStack::kDefaultReserveBytes;
            if (auto opts = args.try_struct("options")) {
                read_stack_options(*opts, "capabilities.backends.interpreter.run", frame_bytes, scratch_bytes);
            }
            Runtime::RuntimeContext target_rt(static_cast<size_t>(frame_bytes), static_cast<size_t>(scratch_bytes));
            Eval::Evaluator target_ev(target_rt);
            Runtime::Value target_res = target_ev.run(expr);
            Runtime::Value lifted = Runtime::intern_ast_value(r, Runtime::reify_ast_value(target_rt, target_res));

            if (prof) {
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                Runtime::Profiler::log_run(ms, Runtime::Profiler::eval_proto_count() - ep0);
            }
            return lifted;
        })},
        {"emit", native_proto(rt, "capabilities.backends.interpreter.emit", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.backends.interpreter.emit");
            Ast::ExprPtr expr = load_ast_node(args.u64("ast"));
            uint64_t frame_bytes = Utility::VirtualStack::kDefaultReserveBytes;
            uint64_t scratch_bytes = Utility::VirtualStack::kDefaultReserveBytes;

            if (auto opts = args.try_struct("options")) {
                if (auto kind = opts->try_symbol_name("kind"); kind && *kind != "executable") {
                    throw std::runtime_error(
                        "capabilities.backends.interpreter.emit: unsupported options.kind '" +
                        std::string(*kind) + "' (only 'executable' is supported)");
                }
                if (auto target = opts->try_struct("target")) {
                    auto check_target = [&](std::string_view fname, std::string_view expected) {
                        if (auto actual = target->try_symbol_name(fname); actual && *actual != expected) {
                            throw std::runtime_error(
                                "capabilities.backends.interpreter.emit: unsupported options.target." + std::string(fname) +
                                " '" + std::string(*actual) + "' (interpreter backend only supports host '" + std::string(expected) + "')");
                        }
                    };
                    check_target("arch", host_arch_name());
                    check_target("os", host_os_name());
                    check_target("abi", host_abi_name());
                }
                read_stack_options(*opts, "capabilities.backends.interpreter.emit", frame_bytes, scratch_bytes);
            }

            std::span<const uint8_t> stub = embedded_lang_stub();
            if (stub.empty()) {
                throw std::runtime_error("capabilities.backends.interpreter.emit: embedded lang_stub is empty");
            }

            std::vector<uint8_t> payload = Ast::serialize(expr);
            std::array<uint8_t, Ast::kPackTrailerSize> trailer{};
            Ast::encode_pack_trailer(static_cast<uint64_t>(payload.size()), frame_bytes, scratch_bytes, trailer);

            std::vector<uint8_t> out;
            out.reserve(stub.size() + payload.size() + trailer.size());
            out.insert(out.end(), stub.begin(), stub.end());
            out.insert(out.end(), payload.begin(), payload.end());
            out.insert(out.end(), trailer.begin(), trailer.end());

            return build_emit_artifact(
                r, "executable", "lang_pack",
                host_arch_name(), host_os_name(), host_abi_name(), "main", out);
        })},
    });

    std::vector<std::pair<std::string_view, Runtime::Value>> backend_fields;
    backend_fields.emplace_back("interpreter", std::move(interpreter_mod));

    if (Backend::llvm_backend_available()) {
        Runtime::Value llvm_mod = build_struct(rt, {
            {"emit", native_proto(rt, "capabilities.backends.llvm.emit", [](Runtime::RuntimeContext& r) {
                auto args = frame_view(r, "capabilities.backends.llvm.emit");
                Ast::ExprPtr expr = load_ast_node(args.u64("ast"));

                Backend::LlvmEmitOptions emit_opts;
                if (auto opts = args.try_struct("options")) {
                    if (auto kind = opts->try_symbol_name("kind")) {
                        if (*kind == "ir") {
                            emit_opts.kind = Backend::LlvmEmitKind::Ir;
                        } else if (*kind == "object") {
                            emit_opts.kind = Backend::LlvmEmitKind::Object;
                        } else {
                            throw std::runtime_error(
                                "capabilities.backends.llvm.emit: unsupported options.kind '" +
                                std::string(*kind) + "' (expected 'object' or 'ir')");
                        }
                    }
                    if (auto opt_sym = opts->try_symbol_name("opt_level")) {
                        if (*opt_sym == "O0")      emit_opts.opt_level = 0;
                        else if (*opt_sym == "O1") emit_opts.opt_level = 1;
                        else if (*opt_sym == "O2") emit_opts.opt_level = 2;
                        else if (*opt_sym == "O3") emit_opts.opt_level = 3;
                        else {
                            throw std::runtime_error(
                                "capabilities.backends.llvm.emit: unsupported options.opt_level '" +
                                std::string(*opt_sym) + "' (expected O0, O1, O2, or O3)");
                        }
                    }
                    if (opts->try_field_ptr("triple")) {
                        emit_opts.target_triple = opts->string_bytes("triple");
                    }
                    read_stack_options(*opts, "capabilities.backends.llvm.emit", emit_opts.frame_bytes, emit_opts.scratch_bytes);
                }

                std::shared_ptr<const Opt::ConstPropAnalysis> an;
                if (args.try_field_ptr("analysis")) {
                    uint64_t ah = args.u64("analysis");
                    if (ah != 0) an = load_analysis_handle(ah);
                }
                Backend::LlvmEmitResult res = Backend::emit_llvm(expr, emit_opts, an.get());
                return build_emit_artifact(
                    r, (res.kind == Backend::LlvmEmitKind::Ir) ? "ir" : "object", res.format,
                    res.arch, res.os, res.abi, "lang_user_main", res.bytes);
            })},
        });
        backend_fields.emplace_back("llvm", std::move(llvm_mod));
    }

    return build_struct(rt, backend_fields);
}

Runtime::Value build_opt_module(Runtime::RuntimeContext& rt) {
    return build_struct(rt, {
        {"inline_small_protos", native_proto(rt, "capabilities.opt.inline_small_protos", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.opt.inline_small_protos");
            AstArena* arena = load_ast_arena(args);
            Ast::ExprPtr expr = load_ast_node(args.u64("ast"));

            Opt::InlineOptions opts;
            if (auto o = args.try_struct("options")) {
                if (o->try_field_ptr("enabled"))              opts.enabled = o->flag("enabled");
                if (o->try_field_ptr("max_body_nodes"))        opts.max_body_nodes = static_cast<size_t>(o->u64("max_body_nodes"));
                if (o->try_field_ptr("max_block_clone_nodes")) opts.max_block_clone_nodes = static_cast<size_t>(o->u64("max_block_clone_nodes"));
                if (o->try_field_ptr("max_inline_depth"))      opts.max_inline_depth = static_cast<size_t>(o->u64("max_inline_depth"));
                if (o->try_field_ptr("max_added_nodes"))       opts.max_added_nodes = static_cast<size_t>(o->u64("max_added_nodes"));
                if (o->try_field_ptr("max_recursive_unroll"))  opts.max_recursive_unroll = static_cast<size_t>(o->u64("max_recursive_unroll"));
            }

            std::shared_ptr<const Opt::ConstPropAnalysis> an;
            if (args.try_field_ptr("analysis")) {
                an = load_analysis_handle(args.u64("analysis"));
            }
            Opt::InlineResult res = Opt::inline_small_protos(expr, opts, an.get());
            const uint8_t changed = (res.stats.inlined_eval_sites > 0 || res.stats.cloned_block_sites > 0 || res.stats.unshared_nodes > 0) ? 1 : 0;
            return build_struct(r, {
                {"ast",     r.make_handle(arena->alloc(std::move(res.root)))},
                {"changed", r.push<uint8_t>(r.shapes.raw1_shape, changed)},
            });
        })},
        {"analyze", native_proto(rt, "capabilities.opt.analyze", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.opt.analyze");
            AstArena* arena = load_ast_arena(args);
            Ast::ExprPtr expr = load_ast_node(args.u64("ast"));
            Opt::ConstPropOptions opts = parse_constprop_options(args, "capabilities.opt.analyze");

            auto an = std::make_shared<Opt::ConstPropAnalysis>(Opt::analyze_ast(expr, opts));
            for (const auto& d : an->diagnostics) {
                if (d.severity == Opt::Diagnostic::Severity::Error) {
                    throw std::runtime_error("capabilities.opt.analyze: " + d.message);
                }
            }
            return build_struct(r, {
                {"analysis", r.make_handle(arena->alloc_analysis(std::move(an)))},
            });
        })},
        {"rewrite", native_proto(rt, "capabilities.opt.rewrite", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.opt.rewrite");
            AstArena* arena = load_ast_arena(args);
            Ast::ExprPtr expr = load_ast_node(args.u64("ast"));
            auto an = load_analysis_handle(args.u64("analysis"));

            Opt::RewriteResult res = Opt::rewrite_ast(expr, *an);
            return build_struct(r, {
                {"ast",     r.make_handle(arena->alloc(std::move(res.root)))},
                {"changed", r.push<uint8_t>(r.shapes.raw1_shape, res.changed ? 1 : 0)},
            });
        })},
        {"release_analysis", native_proto(rt, "capabilities.opt.release_analysis", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.opt.release_analysis");
            uint64_t h = args.u64("analysis");
            if (h != 0) {
                auto* slot = load_handle_ptr<std::shared_ptr<const Opt::ConstPropAnalysis>>(
                    h, "capabilities.opt.release_analysis: null analysis handle");
                slot->reset();
            }
            return r.make_unit();
        })},
        {"const_propagation", native_proto(rt, "capabilities.opt.const_propagation", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.opt.const_propagation");
            AstArena* arena = load_ast_arena(args);
            Ast::ExprPtr expr = load_ast_node(args.u64("ast"));
            Opt::ConstPropOptions opts = parse_constprop_options(args, "capabilities.opt.const_propagation");

            Opt::ConstPropResult res = Opt::const_propagation(expr, opts);
            for (const auto& d : res.diagnostics) {
                if (d.severity == Opt::Diagnostic::Severity::Error) {
                    throw std::runtime_error("capabilities.opt.const_propagation: " + d.message);
                }
            }
            return build_struct(r, {
                {"ast",     r.make_handle(arena->alloc(std::move(res.root)))},
                {"changed", r.push<uint8_t>(r.shapes.raw1_shape, res.changed ? 1 : 0)},
            });
        })},
        {"optimize_proto", native_proto(rt, "capabilities.opt.optimize_proto", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.opt.optimize_proto");
            const uint64_t desc_addr = args.u64("proto");
            const Runtime::ProtoDescObject* desc = r.proto_descs.get(desc_addr);
            if (!desc) throw std::runtime_error("capabilities.opt.optimize_proto: invalid ProtoDesc handle");
            const auto* ap = std::get_if<Runtime::AstProtoDesc>(&desc->payload);
            if (!ap || !ap->ast) {
                return r.make_proto_desc(desc_addr);
            }
            Opt::ConstPropOptions cp_opts;
            cp_opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
            cp_opts.open_root = args.try_field_ptr("open_root") ? args.flag("open_root") : true;
            if (auto pview = args.try_struct("params")) {
                if (const auto* sl = reinterpret_cast<const Runtime::ShapeLayout*>(pview->ptr.shape_ptr)) {
                    const Runtime::FieldEntry* arr = sl->fields.entries_begin();
                    for (uint32_t i = 0; i < sl->fields.count; ++i) {
                        if (arr[i].sym == 0) continue;
                        std::string name(r.symbols.name(arr[i].sym));
                        cp_opts.root_seeds.push_back(Opt::RootSeed{std::move(name), std::nullopt, true});
                    }
                }
            }
            if (args.try_field_ptr("with_parent") && args.flag("with_parent")) {
                cp_opts.root_seeds.push_back(Opt::RootSeed{"__parent", std::nullopt, false});
            }
            const size_t max_rounds = args.try_field_ptr("rounds") ? static_cast<size_t>(args.u64("rounds")) : 3;
            Opt::InlineOptions inl_opts;
            inl_opts.max_body_nodes = 128;
            inl_opts.max_block_clone_nodes = 128;
            inl_opts.max_inline_depth = 1;
            inl_opts.max_added_nodes = 4096;

            Ast::ExprPtr cur = ap->ast;
            for (size_t i = 0; i < max_rounds; ++i) {
                Opt::ConstPropAnalysis an = Opt::analyze_ast(cur, cp_opts);
                Opt::RewriteResult rw = Opt::rewrite_ast(cur, an);
                if (rw.changed) {
                    cur = std::move(rw.root);
                    continue;
                }
                Opt::InlineResult ir = Opt::inline_small_protos(cur, inl_opts, &an);
                const bool inl_changed = (ir.stats.inlined_eval_sites > 0 || ir.stats.cloned_block_sites > 0 || ir.stats.unshared_nodes > 0);
                if (!inl_changed) break;
                cur = std::move(ir.root);
            }
            const uint64_t origin = ap->origin_id ? ap->origin_id : Ast::alloc_proto_origin_id();
            return r.make_proto_desc(r.proto_descs.intern_ast(std::move(cur), origin));
        })},
    });
}

Runtime::Value build_io_module(Runtime::RuntimeContext& rt) {
    // Temporary Phase 1 compile-script file IO (to be superseded by capabilities.ffi).
    return build_struct(rt, {
        {"read_file", native_proto(rt, "capabilities.io.read_file", [](Runtime::RuntimeContext& r) {
            std::string path = frame_view(r, "capabilities.io.read_file").string_bytes("path");
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs) {
                throw std::runtime_error("capabilities.io.read_file: failed to open '" + path + "'");
            }
            std::ostringstream oss;
            oss << ifs.rdbuf();
            return r.make_raw_bytes(oss.str());
        })},
        {"write_file", native_proto(rt, "capabilities.io.write_file", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.io.write_file");
            std::string path = args.string_bytes("path");
            auto data_raw = args.raw_bytes("bytes");
            std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                throw std::runtime_error("capabilities.io.write_file: failed to open '" + path + "'");
            }
            if (!data_raw.empty()) {
                ofs.write(reinterpret_cast<const char*>(data_raw.data()), static_cast<std::streamsize>(data_raw.size()));
            }
            if (!ofs) {
                throw std::runtime_error("capabilities.io.write_file: write failed for '" + path + "'");
            }
            return r.make_unit();
        })},
    });
}

} // namespace reverSilly::Lang::Caps::CapabilitiesDetail
