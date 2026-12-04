#include "Capabilities.h"
#include "../backend/LlvmBackend.h"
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

namespace reverSilly::Lang::Eval::CapabilitiesDetail {

namespace {

// Explicit AST handle arena owned by Lang via ast.new_arena / ast.destroy_arena.
// std::deque guarantees pointer stability on emplace_back.
struct AstArena {
    std::deque<Ast::ExprPtr> nodes;

    uint64_t alloc(Ast::ExprPtr expr) {
        nodes.push_back(std::move(expr));
        return reinterpret_cast<uint64_t>(&nodes.back());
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

AstArena* load_ast_arena(Evaluator& ev) {
    uint64_t raw = ev.rt.as<uint64_t>(read_field(ev, "arena"));
    if (raw == 0) {
        throw std::runtime_error("capabilities.ast: null arena handle");
    }
    return reinterpret_cast<AstArena*>(raw);
}

Ast::ExprPtr load_ast_node(uint64_t handle) {
    if (handle == 0) {
        throw std::runtime_error("capabilities.ast: null AST handle");
    }
    return *reinterpret_cast<const Ast::ExprPtr*>(handle);
}

FrontendArena* load_frontend_arena(Evaluator& ev) {
    uint64_t raw = ev.rt.as<uint64_t>(read_field(ev, "fe"));
    if (raw == 0) {
        throw std::runtime_error("capabilities.syntax: null frontend handle");
    }
    return reinterpret_cast<FrontendArena*>(raw);
}

Peg::PegExprPtr load_peg_node(uint64_t handle) {
    if (handle == 0) {
        throw std::runtime_error("capabilities.syntax: null PEG handle");
    }
    return *reinterpret_cast<const Peg::PegExprPtr*>(handle);
}

const Peg::Evaluator<Ast::ExprPtr>::Context* load_cst_ctx(Evaluator& ev) {
    uint64_t raw = ev.rt.as<uint64_t>(read_field(ev, "node"));
    if (raw == 0) {
        throw std::runtime_error("capabilities.syntax: null CST node handle");
    }
    return reinterpret_cast<const Peg::Evaluator<Ast::ExprPtr>::Context*>(raw);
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
        {"new_arena", native_proto(rt, "capabilities.ast.new_arena", [](Evaluator& ev) {
            auto* arena = new AstArena();
            return ev.rt.make_handle(reinterpret_cast<uint64_t>(arena));
        })},
        {"destroy_arena", native_proto(rt, "capabilities.ast.destroy_arena", [](Evaluator& ev) {
            uint64_t raw = ev.rt.as<uint64_t>(read_field(ev, "arena"));
            delete reinterpret_cast<AstArena*>(raw);
            return ev.rt.make_unit();
        })},
        {"word", native_proto(rt, "capabilities.ast.word", [](Evaluator& ev) {
            AstArena* arena = load_ast_arena(ev);
            auto sym = ev.rt.as<Runtime::SymbolId>(read_field(ev, "sym"));
            return ev.rt.make_handle(arena->alloc(Ast::make_symbol_expr(std::string(ev.rt.symbols.name(sym)))));
        })},
        {"builtin", native_proto(rt, "capabilities.ast.builtin", [](Evaluator& ev) {
            AstArena* arena = load_ast_arena(ev);
            auto kind_sym = ev.rt.as<Runtime::SymbolId>(read_field(ev, "kind"));
            std::string_view name = ev.rt.symbols.name(kind_sym);
            const auto& tbl = Parser::builtin_table();
            auto it = tbl.find(name);
            if (it == tbl.end()) {
                throw std::runtime_error("capabilities.ast.builtin: unknown builtin '" + std::string(name) + "'");
            }
            auto pos_vals = read_positional(ev);
            if (!it->second.accepts_arity(pos_vals.size())) {
                throw std::runtime_error("capabilities.ast.builtin: arity mismatch for '" + std::string(name) + "'");
            }
            std::vector<Ast::ExprPtr> args;
            args.reserve(pos_vals.size());
            for (const auto& v : pos_vals) args.push_back(load_ast_node(ev.rt.as<uint64_t>(v)));
            return ev.rt.make_handle(arena->alloc(Ast::make_expr<Ast::BuiltinExpr>(it->second.kind, std::move(args))));
        })},
        {"seq", native_proto(rt, "capabilities.ast.seq", [](Evaluator& ev) {
            AstArena* arena = load_ast_arena(ev);
            auto pos_vals = read_positional(ev);
            if (pos_vals.empty()) throw std::runtime_error("capabilities.ast.seq: sequence must be non-empty");
            std::vector<Ast::ExprPtr> items;
            items.reserve(pos_vals.size());
            for (const auto& v : pos_vals) items.push_back(load_ast_node(ev.rt.as<uint64_t>(v)));
            return ev.rt.make_handle(arena->alloc(Ast::make_expr<Ast::SequenceExpr>(std::move(items))));
        })},
        {"value", native_proto(rt, "capabilities.ast.value", [](Evaluator& ev) {
            AstArena* arena = load_ast_arena(ev);
            return ev.rt.make_handle(arena->alloc(Ast::make_expr<Ast::ValueExpr>(reify_ast_value(ev.rt, read_field(ev, "val")))));
        })},
        {"proto", native_proto(rt, "capabilities.ast.proto", [](Evaluator& ev) {
            AstArena* arena = load_ast_arena(ev);
            Ast::ExprPtr expr = load_ast_node(ev.rt.as<uint64_t>(read_field(ev, "ast")));
            return ev.rt.make_handle(
                arena->alloc(Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{std::move(expr)}))));
        })},
        {"to_proto", native_proto(rt, "capabilities.ast.to_proto", [](Evaluator& ev) {
            Ast::ExprPtr expr = load_ast_node(ev.rt.as<uint64_t>(read_field(ev, "ast")));
            return ev.rt.make_proto(ev.rt.prototypes.create_ast(std::move(expr)));
        })},
        {"to_text", native_proto(rt, "capabilities.ast.to_text", [](Evaluator& ev) {
            Ast::ExprPtr expr = load_ast_node(ev.rt.as<uint64_t>(read_field(ev, "ast")));
            std::string text = Ast::to_text(expr);
            return ev.rt.make_raw_bytes(text);
        })},
        {"serialize", native_proto(rt, "capabilities.ast.serialize", [](Evaluator& ev) {
            Ast::ExprPtr expr = load_ast_node(ev.rt.as<uint64_t>(read_field(ev, "ast")));
            std::vector<uint8_t> bytes = Ast::serialize(expr);
            return ev.rt.make_raw_bytes(
                std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        })},
        {"deserialize", native_proto(rt, "capabilities.ast.deserialize", [](Evaluator& ev) {
            AstArena* arena = load_ast_arena(ev);
            std::vector<uint8_t> bytes = read_raw_bytes(ev, "bytes");
            Ast::ExprPtr expr = Ast::deserialize(bytes);
            return ev.rt.make_handle(arena->alloc(std::move(expr)));
        })},
    });
}

Runtime::Value build_syntax_module(Runtime::RuntimeContext& rt) {
    return build_struct(rt, {
        {"new_layer0", native_proto(rt, "capabilities.syntax.new_layer0", [](Evaluator& ev) {
            auto* fe = new FrontendArena();
            return ev.rt.make_handle(reinterpret_cast<uint64_t>(fe));
        })},
        {"destroy_frontend", native_proto(rt, "capabilities.syntax.destroy_frontend", [](Evaluator& ev) {
            uint64_t raw = ev.rt.as<uint64_t>(read_field(ev, "fe"));
            delete reinterpret_cast<FrontendArena*>(raw);
            return ev.rt.make_unit();
        })},
        {"lit", native_proto(rt, "capabilities.syntax.lit", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto sym = ev.rt.as<Runtime::SymbolId>(read_field(ev, "sym"));
            return ev.rt.make_handle(fe->alloc_peg(Peg::lit(std::string(ev.rt.symbols.name(sym)))));
        })},
        {"range", native_proto(rt, "capabilities.syntax.range", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            return ev.rt.make_handle(
                fe->alloc_peg(Peg::range(ev.rt.as<uint8_t>(read_field(ev, "lo")), ev.rt.as<uint8_t>(read_field(ev, "hi")))));
        })},
        {"ref", native_proto(rt, "capabilities.syntax.ref", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto sym = ev.rt.as<Runtime::SymbolId>(read_field(ev, "name"));
            return ev.rt.make_handle(fe->alloc_peg(fe->frontend.grammar.ref(ev.rt.symbols.name(sym))));
        })},
        {"any", rt.make_handle(static_any_peg_handle())},
        {"eof", rt.make_handle(static_eof_peg_handle())},
        {"seq", native_proto(rt, "capabilities.syntax.seq", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto pos_vals = read_positional(ev);
            std::vector<Peg::PegExprPtr> items;
            items.reserve(pos_vals.size());
            for (const auto& v : pos_vals) items.push_back(load_peg_node(ev.rt.as<uint64_t>(v)));
            return ev.rt.make_handle(fe->alloc_peg(Peg::seq(std::move(items))));
        })},
        {"choice", native_proto(rt, "capabilities.syntax.choice", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto pos_vals = read_positional(ev);
            std::vector<Peg::PegExprPtr> alts;
            alts.reserve(pos_vals.size());
            for (const auto& v : pos_vals) alts.push_back(load_peg_node(ev.rt.as<uint64_t>(v)));
            return ev.rt.make_handle(fe->alloc_peg(Peg::choice(std::move(alts))));
        })},
        {"repeat", native_proto(rt, "capabilities.syntax.repeat", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto body = load_peg_node(ev.rt.as<uint64_t>(read_field(ev, "body")));
            auto mn = ev.rt.as<uint64_t>(read_field(ev, "min"));
            auto mx = ev.rt.as<uint64_t>(read_field(ev, "max"));
            return ev.rt.make_handle(fe->alloc_peg(std::make_shared<Peg::PegExpr>(Peg::RepeatExpr{body, mn, mx})));
        })},
        {"lookahead", native_proto(rt, "capabilities.syntax.lookahead", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto body = load_peg_node(ev.rt.as<uint64_t>(read_field(ev, "body")));
            bool positive = ev.rt.as<uint8_t>(read_field(ev, "positive")) != 0;
            return ev.rt.make_handle(fe->alloc_peg(std::make_shared<Peg::PegExpr>(Peg::LookaheadExpr{body, positive})));
        })},
        {"get_rule", native_proto(rt, "capabilities.syntax.get_rule", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto sym = ev.rt.as<Runtime::SymbolId>(read_field(ev, "name"));
            Peg::PegExprPtr expr = fe->frontend.grammar.get_expr(ev.rt.symbols.name(sym));
            return ev.rt.make_handle(expr ? fe->alloc_peg(std::move(expr)) : 0ULL);
        })},
        {"set_rule", native_proto(rt, "capabilities.syntax.set_rule", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            auto sym = ev.rt.as<Runtime::SymbolId>(read_field(ev, "name"));
            auto expr = load_peg_node(ev.rt.as<uint64_t>(read_field(ev, "expr")));
            bool hidden = ev.rt.as<uint8_t>(read_field(ev, "hidden")) != 0;
            uint64_t handler_proto = ev.rt.as<uint64_t>(read_field(ev, "handler"));

            Peg::RuleId id = fe->frontend.grammar.define(ev.rt.symbols.name(sym), std::move(expr), hidden);
            if (handler_proto != 0) {
                Evaluator* ev_ptr = &ev;
                fe->frontend.evaluator.on(id, [fe, ev_ptr, handler_proto](const auto& ctx) -> Ast::ExprPtr {
                    uint64_t cst_h = reinterpret_cast<uint64_t>(&ctx);
                    uint64_t arena_h = reinterpret_cast<uint64_t>(fe->active_parse_arena);

                    uint8_t* const m = ev_ptr->rt.mark();
                    Runtime::FrameDesc* vf = ev_ptr->rt.active_coro->push_frame();
                    Runtime::Value node_v = ev_ptr->rt.make_handle(cst_h);
                    vf->bind(ev_ptr->rt.symbols.intern("node"),
                             vf->allocate_val(node_v.shape_addr, ev_ptr->rt.bytes(node_v), false));
                    Runtime::Value arena_v = ev_ptr->rt.make_handle(arena_h);
                    vf->bind(ev_ptr->rt.symbols.intern("arena"),
                             vf->allocate_val(arena_v.shape_addr, ev_ptr->rt.bytes(arena_v), false));

                    Runtime::SymbolId caps_sym = ev_ptr->rt.symbols.intern("capabilities");
                    Runtime::PointerLayout root_caps = ev_ptr->rt.active_coro->root_frame()->field(caps_sym);
                    if (!root_caps.is_null()) {
                        Runtime::Value caps_v = ev_ptr->rt.deref(root_caps);
                        vf->bind(caps_sym, vf->allocate_val(caps_v.shape_addr, ev_ptr->rt.bytes(caps_v), false));
                    }

                    Runtime::Value res_handle_val;
                    try {
                        res_handle_val = ev_ptr->eval_proto_sync(handler_proto);
                    } catch (...) {
                        ev_ptr->rt.active_coro->pop_frame();
                        ev_ptr->rt.reset(m);
                        throw;
                    }
                    ev_ptr->rt.active_coro->pop_frame();
                    const uint64_t ast_h = ev_ptr->rt.as<uint64_t>(res_handle_val);
                    ev_ptr->rt.reset(m);
                    return load_ast_node(ast_h);
                });
            }
            return ev.rt.make_unit();
        })},
        {"parse", native_proto(rt, "capabilities.syntax.parse", [](Evaluator& ev) {
            FrontendArena* fe = load_frontend_arena(ev);
            AstArena* arena = load_ast_arena(ev);
            auto raw = read_raw_bytes(ev, "src");
            std::string_view source(reinterpret_cast<const char*>(raw.data()), raw.size());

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
            return ev.rt.make_handle(arena->alloc(std::move(root)));
        })},
        {"cst_child_count", native_proto(rt, "capabilities.syntax.cst_child_count", [](Evaluator& ev) {
            const auto* ctx = load_cst_ctx(ev);
            return ev.rt.push<uint64_t>(ev.rt.shapes.raw8_shape, ctx->size());
        })},
        {"cst_view_sym", native_proto(rt, "capabilities.syntax.cst_view_sym", [](Evaluator& ev) {
            const auto* ctx = load_cst_ctx(ev);
            return ev.rt.make_symbol(ev.rt.symbols.intern(ctx->view()));
        })},
        {"cst_view_bytes", native_proto(rt, "capabilities.syntax.cst_view_bytes", [](Evaluator& ev) {
            const auto* ctx = load_cst_ctx(ev);
            return ev.rt.make_raw_bytes(ctx->view());
        })},
        {"cst_child_view_sym", native_proto(rt, "capabilities.syntax.cst_child_view_sym", [](Evaluator& ev) {
            const auto* ctx = load_cst_ctx(ev);
            auto idx = ev.rt.as<uint64_t>(read_field(ev, "index"));
            return ev.rt.make_symbol(ev.rt.symbols.intern(ctx->child_view(idx)));
        })},
        {"cst_eval_child", native_proto(rt, "capabilities.syntax.cst_eval_child", [](Evaluator& ev) {
            const auto* ctx = load_cst_ctx(ev);
            AstArena* arena = load_ast_arena(ev);
            auto idx = ev.rt.as<uint64_t>(read_field(ev, "index"));
            return ev.rt.make_handle(arena->alloc(ctx->evaluate_child(idx)));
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
        {"run", native_proto(rt, "capabilities.backends.interpreter.run", [](Evaluator& ev) {
            const bool prof = Runtime::Profiler::enabled();
            const auto t0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const uint64_t ep0 = prof ? Runtime::Profiler::eval_proto_count() : 0;

            auto args = frame_view(ev, "capabilities.backends.interpreter.run");
            Ast::ExprPtr expr = load_ast_node(args.u64("ast"));
            uint64_t frame_bytes = Utility::VirtualStack::kDefaultReserveBytes;
            uint64_t scratch_bytes = Utility::VirtualStack::kDefaultReserveBytes;
            if (auto opts = args.try_struct("options")) {
                if (opts->try_field_ptr("frame_bytes")) {
                    frame_bytes = opts->u64("frame_bytes");
                    if (frame_bytes == 0) {
                        throw std::runtime_error("capabilities.backends.interpreter.run: options.frame_bytes must be > 0");
                    }
                }
                if (opts->try_field_ptr("scratch_bytes")) {
                    scratch_bytes = opts->u64("scratch_bytes");
                    if (scratch_bytes == 0) {
                        throw std::runtime_error("capabilities.backends.interpreter.run: options.scratch_bytes must be > 0");
                    }
                }
            }
            Runtime::RuntimeContext target_rt(static_cast<size_t>(frame_bytes), static_cast<size_t>(scratch_bytes));
            Evaluator target_ev(target_rt);
            Runtime::Value target_res = target_ev.run(expr);
            Runtime::Value lifted = intern_ast_value(ev.rt, reify_ast_value(target_rt, target_res));

            if (prof) {
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                Runtime::Profiler::log_run(ms, Runtime::Profiler::eval_proto_count() - ep0);
            }
            return lifted;
        })},
        {"emit", native_proto(rt, "capabilities.backends.interpreter.emit", [](Evaluator& ev) {
            auto args = frame_view(ev, "capabilities.backends.interpreter.emit");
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
                if (opts->try_field_ptr("frame_bytes")) {
                    frame_bytes = opts->u64("frame_bytes");
                    if (frame_bytes == 0) {
                        throw std::runtime_error("capabilities.backends.interpreter.emit: options.frame_bytes must be > 0");
                    }
                }
                if (opts->try_field_ptr("scratch_bytes")) {
                    scratch_bytes = opts->u64("scratch_bytes");
                    if (scratch_bytes == 0) {
                        throw std::runtime_error("capabilities.backends.interpreter.emit: options.scratch_bytes must be > 0");
                    }
                }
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

            uint64_t bytes_sh = ev.rt.shapes.intern_leaf(out.size(), 1);
            Runtime::Value bytes_view{bytes_sh, out.empty() ? nullptr : out.data()};
            return build_struct(ev.rt, {
                {"kind",   make_sym(ev.rt, "executable")},
                {"format", make_sym(ev.rt, "lang_pack")},
                {"target", build_struct(ev.rt, {
                    {"arch", make_sym(ev.rt, host_arch_name())},
                    {"os",   make_sym(ev.rt, host_os_name())},
                    {"abi",  make_sym(ev.rt, host_abi_name())},
                })},
                {"meta",   build_struct(ev.rt, {
                    {"entry",     make_sym(ev.rt, "main")},
                    {"link_libs", ev.rt.make_unit()},
                })},
                {"bytes",  bytes_view},
            });
        })},
    });

    std::vector<std::pair<std::string_view, Runtime::Value>> backend_fields;
    backend_fields.emplace_back("interpreter", std::move(interpreter_mod));

    if (Backend::llvm_backend_available()) {
        Runtime::Value llvm_mod = build_struct(rt, {
            {"emit", native_proto(rt, "capabilities.backends.llvm.emit", [](Evaluator& ev) {
                auto args = frame_view(ev, "capabilities.backends.llvm.emit");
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
                    if (opts->try_field_ptr("inline_small_protos")) {
                        emit_opts.inline_opts.enabled = opts->flag("inline_small_protos");
                    }
                    if (opts->try_field_ptr("inline_max_nodes")) {
                        emit_opts.inline_opts.max_body_nodes = static_cast<size_t>(opts->u64("inline_max_nodes"));
                    }
                    if (opts->try_field_ptr("frame_bytes")) {
                        emit_opts.frame_bytes = opts->u64("frame_bytes");
                        if (emit_opts.frame_bytes == 0) {
                            throw std::runtime_error("capabilities.backends.llvm.emit: options.frame_bytes must be > 0");
                        }
                    }
                    if (opts->try_field_ptr("scratch_bytes")) {
                        emit_opts.scratch_bytes = opts->u64("scratch_bytes");
                        if (emit_opts.scratch_bytes == 0) {
                            throw std::runtime_error("capabilities.backends.llvm.emit: options.scratch_bytes must be > 0");
                        }
                    }
                }

                Backend::LlvmEmitResult res = Backend::emit_llvm(expr, emit_opts);
                std::string_view kind_name = (res.kind == Backend::LlvmEmitKind::Ir) ? "ir" : "object";
                uint64_t bytes_sh = ev.rt.shapes.intern_leaf(res.bytes.size(), 1);
                Runtime::Value bytes_view{bytes_sh, res.bytes.empty() ? nullptr : res.bytes.data()};
                return build_struct(ev.rt, {
                    {"kind",   make_sym(ev.rt, kind_name)},
                    {"format", make_sym(ev.rt, res.format)},
                    {"target", build_struct(ev.rt, {
                        {"arch", make_sym(ev.rt, res.arch)},
                        {"os",   make_sym(ev.rt, res.os)},
                        {"abi",  make_sym(ev.rt, res.abi)},
                    })},
                    {"meta",   build_struct(ev.rt, {
                        {"entry",     make_sym(ev.rt, "lang_user_main")},
                        {"link_libs", ev.rt.make_unit()},
                    })},
                    {"bytes",  bytes_view},
                });
            })},
        });
        backend_fields.emplace_back("llvm", std::move(llvm_mod));
    }

    return build_struct(rt, backend_fields);
}

Runtime::Value build_io_module(Runtime::RuntimeContext& rt) {
    // Temporary Phase 1 compile-script file IO (to be superseded by capabilities.ffi).
    return build_struct(rt, {
        {"read_file", native_proto(rt, "capabilities.io.read_file", [](Evaluator& ev) {
            std::string path = frame_view(ev, "capabilities.io.read_file").string_bytes("path");
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs) {
                throw std::runtime_error("capabilities.io.read_file: failed to open '" + path + "'");
            }
            std::ostringstream oss;
            oss << ifs.rdbuf();
            return ev.rt.make_raw_bytes(oss.str());
        })},
        {"write_file", native_proto(rt, "capabilities.io.write_file", [](Evaluator& ev) {
            auto args = frame_view(ev, "capabilities.io.write_file");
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
            return ev.rt.make_unit();
        })},
    });
}

} // namespace reverSilly::Lang::Eval::CapabilitiesDetail
