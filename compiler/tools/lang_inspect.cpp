#include "../analysis/StaticAnalysis.h"
#include "../ast/AstPrinter.h"
#include "../opt/AstConstProp.h"
#include "../caps/Capabilities.h"
#include "../runtime/CliArgs.h"
#include "../eval/Evaluator.h"
#include "../parser/Layer0.h"
#include "../runtime/Runtime.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
using namespace reverSilly::Lang;

namespace {

struct Options {
    std::string input_path;
    std::string start_path = "lib/std/start.lang";
    std::string entry_sym;
    std::string dump_facts_dir;
    std::vector<int32_t> print_protos;
    bool show_summary = false;
    bool run_pe = false;
    Opt::PeOptions pe_opts{};
    size_t top_n = 15;
};

void print_usage(const char* argv0) {
    std::cerr << "Usage: " << argv0
              << " <file.lang> [--entry <sym>] [--start <start.lang>]"
              << " [--pe] [--pe-max-nodes <N>]"
              << " [--summary] [--top <N>] [--proto <id>] [--dump-facts <dir>]\n";
}

bool parse_args(int argc, char** argv, Options& opts) {
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return false;
        } else if (arg == "--entry" && i + 1 < argc) {
            opts.entry_sym = argv[++i];
        } else if (arg == "--start" && i + 1 < argc) {
            opts.start_path = argv[++i];
        } else if (arg == "--dump-facts" && i + 1 < argc) {
            opts.dump_facts_dir = argv[++i];
        } else if (arg == "--proto" && i + 1 < argc) {
            opts.print_protos.push_back(std::stoi(argv[++i]));
        } else if (arg == "--top" && i + 1 < argc) {
            opts.top_n = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (arg == "--summary") {
            opts.show_summary = true;
        } else if (arg == "--pe") {
            opts.run_pe = true;
        } else if (arg == "--pe-max-nodes" && i + 1 < argc) {
            opts.run_pe = true;
            opts.pe_opts.max_residual_nodes = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (!arg.empty() && arg[0] != '-' && opts.input_path.empty()) {
            opts.input_path = std::string(arg);
        } else {
            std::cerr << "Unknown or incomplete option: " << arg << "\n";
            print_usage(argv[0]);
            return false;
        }
    }
    if (opts.input_path.empty()) {
        print_usage(argv[0]);
        return false;
    }
    if (!opts.show_summary && opts.dump_facts_dir.empty() && opts.print_protos.empty()) {
        opts.show_summary = true;
    }
    return true;
}

std::string read_file_text(const std::string& path) {
    std::ifstream f(path);
    if (!f) {
        throw std::runtime_error("Cannot open file: " + path);
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

Ast::ExprPtr load_root_ast(const Options& opts) {
    if (opts.entry_sym.empty()) {
        Parser::Frontend fe;
        return fe.parse(read_file_text(opts.input_path));
    }
    Runtime::RuntimeContext rt;
    Caps::install_all_capabilities(rt);
    Runtime::install_cli_args(rt, {opts.input_path});
    Eval::Evaluator ev(rt);
    Parser::Frontend fe;
    ev.run(fe.parse(read_file_text(opts.start_path)));

    auto ptr = rt.current_frame()->field(rt.symbols.intern(opts.entry_sym));
    auto val = rt.deref(ptr);
    uint64_t pid = rt.as<uint64_t>(val);
    const auto* proto = rt.prototypes.get(pid);
    if (!proto) {
        throw std::runtime_error("Entry symbol does not hold a valid prototype: " + opts.entry_sym);
    }
    auto* ast_p = std::get_if<Runtime::AstProto>(&proto->payload);
    if (!ast_p || !ast_p->ast) {
        throw std::runtime_error("Entry prototype is not an AstProto: " + opts.entry_sym);
    }
    return ast_p->ast;
}

struct ProtoMeta {
    int32_t proto_id = 0;
    int refs = 0;
    int eval_refs = 0;
    int block_refs = 0;
    int shallow_exprs = 0;
    int transitive_exprs = 0;
    std::string snippet;
};

std::string make_snippet(const Ast::ExprPtr& ast, const Analysis::AstIndex* idx = nullptr, size_t max_len = 110) {
    if (!ast) return "<null>";
    Ast::AstPrintOptions po;
    if (idx) po.value_id_fn = [idx](const Ast::AstValue& av) { return idx->value_id(av); };
    std::string s = Ast::to_text(ast, po);
    const std::string marker = "! --- Root ---";
    if (auto pos = s.find(marker); pos != std::string::npos) {
        s = s.substr(pos + marker.size());
    }
    std::string out;
    out.reserve(std::min(s.size(), max_len + 4));
    bool prev_space = true;
    for (char c : s) {
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(c);
            prev_space = false;
        }
        if (out.size() >= max_len) {
            out += "...";
            break;
        }
    }
    return out;
}

std::map<int32_t, ProtoMeta> compute_proto_meta(const Analysis::ExtractedFacts& facts) {
    std::map<int32_t, int> shallow;
    std::unordered_map<int32_t, int32_t> e2p;
    for (auto [e, p] : facts.in_proto) {
        e2p[e] = p;
        shallow[p]++;
    }
    std::unordered_set<int32_t> ast_protos(facts.is_ast_proto.begin(), facts.is_ast_proto.end());
    std::unordered_map<int32_t, std::unordered_set<int32_t>> proto_deps;
    std::map<int32_t, int> refs, eval_refs, block_refs;
    for (auto [ev, p] : facts.cp_eval_target) {
        if (ast_protos.count(p)) { eval_refs[p]++; refs[p]++; proto_deps[e2p[ev]].insert(p); }
    }
    for (auto [blk, p] : facts.cp_block_target) {
        if (ast_protos.count(p)) { block_refs[p]++; refs[p]++; proto_deps[e2p[blk]].insert(p); }
    }
    for (auto [br, idx, p] : facts.cp_branch_target) {
        (void)idx;
        if (ast_protos.count(p)) { refs[p]++; proto_deps[e2p[br]].insert(p); }
    }

    std::map<int32_t, ProtoMeta> meta;
    for (int32_t p : ast_protos) {
        // BFS reachable protos from p for transitive expr count.
        std::unordered_set<int32_t> seen;
        std::vector<int32_t> stack{p};
        int trans = 0;
        while (!stack.empty()) {
            int32_t cur = stack.back();
            stack.pop_back();
            if (!seen.insert(cur).second) continue;
            trans += shallow[cur];
            if (auto it = proto_deps.find(cur); it != proto_deps.end()) {
                for (int32_t dep : it->second) stack.push_back(dep);
            }
        }
        ProtoMeta m;
        m.proto_id = p;
        m.refs = refs[p];
        m.eval_refs = eval_refs[p];
        m.block_refs = block_refs[p];
        m.shallow_exprs = shallow[p];
        m.transitive_exprs = trans;
        if (const Ast::AstValue* av = facts.index->value(p)) {
            if (auto* pv = std::get_if<Ast::AstProtoVal>(&av->data)) {
                m.snippet = make_snippet(pv->ast, facts.index.get());
            }
        }
        meta[p] = std::move(m);
    }
    return meta;
}

template <typename Vec>
void write_facts_1(const fs::path& dir, const char* name, const Vec& v) {
    std::ofstream f(dir / (std::string(name) + ".facts"));
    for (const auto& a : v) f << a << "\n";
}

template <typename Vec>
void write_facts_2(const fs::path& dir, const char* name, const Vec& v) {
    std::ofstream f(dir / (std::string(name) + ".facts"));
    for (const auto& [a, b] : v) f << a << "\t" << b << "\n";
}

template <typename Vec>
void write_facts_3(const fs::path& dir, const char* name, const Vec& v) {
    std::ofstream f(dir / (std::string(name) + ".facts"));
    for (const auto& [a, b, c] : v) f << a << "\t" << b << "\t" << c << "\n";
}

void dump_facts(const fs::path& dir,
                const Analysis::ExtractedFacts& facts,
                const std::map<int32_t, ProtoMeta>& meta) {
    fs::create_directories(dir);
    write_facts_2(dir, "in_proto", facts.in_proto);
    write_facts_2(dir, "proto_root", facts.proto_root);
    write_facts_2(dir, "expr_builtin", facts.expr_builtin);
    write_facts_3(dir, "expr_arg", facts.expr_arg);
    write_facts_3(dir, "proto_call_site", facts.proto_call_site);
    write_facts_1(dir, "expr_always_ft", facts.expr_always_ft);
    write_facts_2(dir, "expr_cf_1", facts.expr_cf_1);
    write_facts_2(dir, "expr_cf_len", facts.expr_cf_len);
    write_facts_3(dir, "expr_cf_child", facts.expr_cf_child);
    write_facts_1(dir, "is_ast_proto", facts.is_ast_proto);
    write_facts_1(dir, "is_non_ast_proto", facts.is_non_ast_proto);
    write_facts_1(dir, "proto_may_escape_this", facts.proto_may_escape_this);
    write_facts_2(dir, "cp_eval_target", facts.cp_eval_target);
    write_facts_1(dir, "cp_eval_unknown", facts.cp_eval_unknown);
    write_facts_2(dir, "cp_block_target", facts.cp_block_target);
    write_facts_1(dir, "cp_block_unknown", facts.cp_block_unknown);
    write_facts_3(dir, "cp_branch_target", facts.cp_branch_target);
    write_facts_2(dir, "cp_branch_unknown", facts.cp_branch_unknown);
    write_facts_2(dir, "cp_branch_dead", facts.cp_branch_dead);
    write_facts_1(dir, "cp_frame_layout_ok", facts.cp_frame_layout_ok);
    write_facts_1(dir, "cp_frame_has_closed_shape", facts.cp_frame_has_closed_shape);
    write_facts_3(dir, "cp_frame_ptr_frame", facts.cp_frame_ptr_frame);
    write_facts_3(dir, "cp_frame_ptr_slot", facts.cp_frame_ptr_slot);
    write_facts_2(dir, "cp_frame_ptr_unknown", facts.cp_frame_ptr_unknown);

    {
        std::ofstream f(dir / "sym_table.tsv");
        f << "sym_id\tname\n";
        for (size_t sid = 1; sid <= facts.index->sym_count(); ++sid) {
            f << sid << "\t" << facts.index->sym_name(static_cast<int32_t>(sid)) << "\n";
        }
    }
    {
        std::ofstream f(dir / "proto_meta.tsv");
        f << "proto_id\trefs\teval_refs\tblock_refs\tshallow_exprs\ttransitive_exprs\tsnippet\n";
        for (const auto& [p, m] : meta) {
            f << m.proto_id << "\t" << m.refs << "\t" << m.eval_refs << "\t" << m.block_refs
              << "\t" << m.shallow_exprs << "\t" << m.transitive_exprs << "\t" << m.snippet << "\n";
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    Options opts;
    if (!parse_args(argc, argv, opts)) {
        return 1;
    }

    try {
        Ast::ExprPtr root_ast = load_root_ast(opts);
        Opt::ConstPropOptions cp_opts;
        cp_opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
        Opt::ConstPropStats pe_stats{};
        if (opts.run_pe) {
            auto pe = Opt::partial_eval(root_ast, cp_opts, opts.pe_opts);
            root_ast = std::move(pe.root);
            pe_stats = pe.stats;
        }
        auto cp = Opt::analyze_ast(root_ast, cp_opts);
        auto facts = Analysis::extract_facts(root_ast, cp);
        auto res = Analysis::analyze_ast(root_ast, cp);
        auto meta = compute_proto_meta(facts);

        if (!opts.dump_facts_dir.empty()) {
            dump_facts(opts.dump_facts_dir, facts, meta);
            std::cout << "Dumped 20 Souffle EDB .facts files + sym_table.tsv + proto_meta.tsv to "
                      << opts.dump_facts_dir << "\n";
        }

        if (opts.show_summary) {
            std::cout << "=== Lang Static Analysis Summary ===\n";
            std::cout << "souffle_available: " << (res.available ? "yes" : "no") << "\n";
            if (opts.run_pe) {
                std::cout << "pe: inlined_calls=" << pe_stats.inlined_calls
                          << " specialized_blocks=" << pe_stats.specialized_blocks
                          << " cloned_nodes=" << pe_stats.cloned_nodes
                          << " budget_rejections=" << pe_stats.budget_rejections
                          << " eval_budget_exhausted=" << (pe_stats.eval_budget_exhausted ? "yes" : "no")
                          << " folded_constants=" << pe_stats.folded_constants
                          << " folded_branches=" << pe_stats.folded_branches
                          << "\n";
            }
            std::cout << "unique_exprs=" << res.stats.unique_exprs
                      << " unique_values=" << res.stats.unique_values
                      << " unique_shapes=" << res.stats.unique_shapes
                      << " ast_protos=" << facts.is_ast_proto.size() << "\n";
            std::cout << "blocks=" << res.stats.total_block_sites
                      << " static_frames=" << res.stats.static_frames
                      << " monomorphic_blocks=" << res.stats.monomorphic_blocks
                      << " always_breaks=" << res.frame_always_breaks.size()
                      << " cp_exprs=" << cp.exprs.size() << "\n";
            std::cout << "evals=" << res.stats.total_eval_sites
                      << " monomorphic_evals=" << res.stats.monomorphic_evals << "\n";

            std::vector<const ProtoMeta*> shared;
            for (const auto& [p, m] : meta) {
                if (m.refs > 1) shared.push_back(&m);
            }
            std::sort(shared.begin(), shared.end(), [](const ProtoMeta* a, const ProtoMeta* b) {
                if (a->refs != b->refs) return a->refs > b->refs;
                return a->transitive_exprs > b->transitive_exprs;
            });

            std::cout << "\nShared AST Prototypes (refs > 1: " << shared.size() << " total, showing top "
                      << std::min(opts.top_n, shared.size()) << "):\n";
            for (size_t i = 0; i < std::min(opts.top_n, shared.size()); ++i) {
                const auto* m = shared[i];
                std::cout << "  p" << m->proto_id
                          << " | refs=" << m->refs
                          << " (eval=" << m->eval_refs << ", block=" << m->block_refs << ")"
                          << " | shallow=" << m->shallow_exprs
                          << " | transitive=" << m->transitive_exprs
                          << " | " << m->snippet << "\n";
            }
        }

        for (int32_t pid : opts.print_protos) {
            std::cout << "\n=== Prototype p" << pid << " ===\n";
            if (pid == 0) {
                Ast::AstPrintOptions po;
                po.annotate_expr = [&](const Ast::Expr* e) { return res.describe_expr(e); };
                po.value_id_fn = [&](const Ast::AstValue& av) { return facts.index->value_id(av); };
                std::cout << Ast::to_text(root_ast, po) << "\n";
            } else if (const Ast::AstValue* av = facts.index->value(pid)) {
                if (auto* pv = std::get_if<Ast::AstProtoVal>(&av->data)) {
                    if (auto mit = meta.find(pid); mit != meta.end()) {
                        std::cout << "refs=" << mit->second.refs
                                  << " shallow=" << mit->second.shallow_exprs
                                  << " transitive=" << mit->second.transitive_exprs << "\n";
                    }
                    Ast::AstPrintOptions po;
                    po.annotate_expr = [&](const Ast::Expr* e) { return res.describe_expr(e); };
                    po.value_id_fn = [&](const Ast::AstValue& av) { return facts.index->value_id(av); };
                    std::cout << Ast::to_text(pv->ast, po) << "\n";
                } else {
                    std::cout << "(non-AST prototype)\n";
                }
            } else {
                std::cout << "(not found)\n";
            }
        }
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
