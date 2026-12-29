#include "AstInline.h"
#include "AstConstProp.h"
#include "AstConstPropInternal.h"
#include "../runtime/Profiler.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace reverSilly::Lang::Opt {

namespace {

using Ast::AstProtoVal;
using Ast::AstStructField;
using Ast::AstValue;
using Ast::BuiltinExpr;
using Ast::BuiltinKind;
using Ast::Expr;
using Ast::ExprPtr;
using Ast::SequenceExpr;
using Ast::StructVal;
using Ast::ValueExpr;

class SmallProtoInliner {
public:
    explicit SmallProtoInliner(const InlineOptions& opts, const ConstPropAnalysis* analysis)
        : opts_(opts), analysis_(analysis) {
        if (analysis_ && analysis_->rt) {
            std::unordered_map<const Expr*, uint32_t> frame_counts;
            for (const auto& [key, _] : analysis_->frame_exprs) {
                if (key.expr) ++frame_counts[key.expr];
            }
            for (const auto& [key, val] : analysis_->frame_exprs) {
                const Expr* e = key.expr;
                if (!e || std::holds_alternative<ValueExpr>(e->node) || val.is_bottom()) continue;
                if (frame_counts[e] < 2) continue;
                const ExprInfo* ei = analysis_->info(e);
                if (!ei) continue;
                if (!Detail::abstract_values_equal(analysis_->rt->shapes, ei->value, val)) {
                    lossy_join_exprs_.insert(e);
                }
            }
        }
    }

    InlineResult run(const ExprPtr& root) {
        InlineResult res;
        if (!root || !opts_.enabled) {
            res.root = root;
            return res;
        }
        compute_scc_origins(root.get());
        if (opts_.max_block_clone_nodes > 0) {
            std::unordered_set<const Expr*> seen;
            count_block_refs(root.get(), seen);
        }
        res.root = rewrite_cow(root);
        res.stats = stats_;
        return res;
    }

private:
    size_t body_node_count(const ExprPtr& root) {
        if (!root) return 0;
        if (auto it = body_size_cache_.find(root.get()); it != body_size_cache_.end()) {
            return it->second;
        }
        std::unordered_set<const Expr*> visited;
        std::vector<const Expr*> stack{root.get()};
        while (!stack.empty()) {
            const Expr* cur = stack.back();
            stack.pop_back();
            if (!cur || !visited.insert(cur).second) continue;
            if (const auto* b = std::get_if<BuiltinExpr>(&cur->node)) {
                for (const auto& arg : b->args) if (arg) stack.push_back(arg.get());
            } else if (const auto* s = std::get_if<SequenceExpr>(&cur->node)) {
                for (const auto& item : s->items) if (item) stack.push_back(item.get());
            }
        }
        return body_size_cache_.emplace(root.get(), visited.size()).first->second;
    }

    size_t active_occurrences(const Expr* proto_root) const noexcept {
        size_t count = 0;
        for (const Expr* p : active_stack_) if (p == proto_root) ++count;
        return count;
    }

    struct DirectProto {
        const ExprPtr* ast = nullptr;
        uint64_t origin_id = 0;
    };

    static DirectProto match_direct_proto_val(const ExprPtr& arg) noexcept {
        if (!arg) return {};
        const ExprPtr* val_expr = &arg;
        if (const auto* b = std::get_if<BuiltinExpr>(&arg->node);
            b && b->kind == BuiltinKind::Proto && b->args.size() == 1 && b->args[0]) {
            val_expr = &b->args[0];
        }
        const auto* ve = std::get_if<ValueExpr>(&(*val_expr)->node);
        const auto* ap = ve ? std::get_if<AstProtoVal>(&ve->value.data) : nullptr;
        return (ap && ap->ast) ? DirectProto{&ap->ast, ap->origin_id} : DirectProto{};
    }

    static DirectProto match_direct_proto(const BuiltinExpr& b) noexcept {
        if (!((b.kind == BuiltinKind::Evaluate && b.args.size() == 1) ||
              (b.kind == BuiltinKind::Block && b.args.size() >= 2))) {
            return {};
        }
        return match_direct_proto_val(b.args[0]);
    }

    // Build direct-call origin_id graph (#evaluate/#block/#branch targets only)
    // and find non-trivial SCCs via iterative Tarjan's algorithm (RFC-011).
    void compute_scc_origins(const Expr* root) {
        std::unordered_map<uint64_t, std::unordered_set<uint64_t>> adj;
        std::unordered_set<uint64_t> nodes;
        std::unordered_map<const Expr*, std::unordered_set<uint64_t>> visited_by_expr;

        auto add_edge = [&](uint64_t from, uint64_t to) {
            if (to == 0) return;
            nodes.insert(to);
            if (from != 0) {
                nodes.insert(from);
                adj[from].insert(to);
            }
        };

        std::vector<std::pair<const Expr*, uint64_t>> work;
        if (root) work.emplace_back(root, 0);

        auto push_val = [&](auto& self_v, const AstValue& av) -> void {
            if (const auto* ap = std::get_if<AstProtoVal>(&av.data); ap && ap->ast) {
                if (ap->origin_id != 0) nodes.insert(ap->origin_id);
                work.emplace_back(ap->ast.get(), ap->origin_id);
            } else if (const auto* sv = std::get_if<StructVal>(&av.data)) {
                for (const auto& f : sv->fields) self_v(self_v, f.value);
            }
        };

        while (!work.empty()) {
            auto [e, owner] = work.back();
            work.pop_back();
            if (!e || !visited_by_expr[e].insert(owner).second) continue;
            if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
                if (DirectProto callee = match_direct_proto(*b); callee.ast) {
                    add_edge(owner, callee.origin_id);
                } else if (b->kind == BuiltinKind::Branch && b->args.size() == 3) {
                    for (size_t i = 1; i <= 2; ++i) {
                        if (DirectProto arm = match_direct_proto_val(b->args[i]); arm.ast) {
                            add_edge(owner, arm.origin_id);
                        }
                    }
                }
                for (const auto& arg : b->args) {
                    if (arg) work.emplace_back(arg.get(), owner);
                }
            } else if (const auto* s = std::get_if<SequenceExpr>(&e->node)) {
                for (const auto& item : s->items) {
                    if (item) work.emplace_back(item.get(), owner);
                }
            } else if (const auto* v = std::get_if<ValueExpr>(&e->node)) {
                push_val(push_val, v->value);
            }
        }

        // Convert deduplicated sets to vectors for deterministic iteration.
        std::unordered_map<uint64_t, std::vector<uint64_t>> adj_vec;
        adj_vec.reserve(adj.size());
        for (auto& [u, vs] : adj) {
            adj_vec.emplace(u, std::vector<uint64_t>(vs.begin(), vs.end()));
        }

        std::unordered_map<uint64_t, int> index, low;
        std::unordered_set<uint64_t> on_stack;
        std::vector<uint64_t> tarjan_stack;
        int cur_idx = 0;

        struct Frame {
            uint64_t u;
            size_t edge_i;
            bool self_loop;
        };
        std::vector<Frame> call_stack;

        for (uint64_t start : nodes) {
            if (index.contains(start)) continue;
            index[start] = low[start] = ++cur_idx;
            tarjan_stack.push_back(start);
            on_stack.insert(start);
            call_stack.push_back({start, 0, false});

            while (!call_stack.empty()) {
                Frame& fr = call_stack.back();
                auto it = adj_vec.find(fr.u);
                const size_t deg = (it != adj_vec.end()) ? it->second.size() : 0;
                if (fr.edge_i < deg) {
                    uint64_t v = it->second[fr.edge_i++];
                    if (v == fr.u) fr.self_loop = true;
                    if (!index.contains(v)) {
                        index[v] = low[v] = ++cur_idx;
                        tarjan_stack.push_back(v);
                        on_stack.insert(v);
                        call_stack.push_back({v, 0, false});
                    } else if (on_stack.contains(v)) {
                        low[fr.u] = std::min(low[fr.u], index[v]);
                    }
                    continue;
                }
                const uint64_t u = fr.u;
                const bool self_loop = fr.self_loop;
                call_stack.pop_back();
                if (!call_stack.empty()) {
                    low[call_stack.back().u] = std::min(low[call_stack.back().u], low[u]);
                }
                if (low[u] == index[u]) {
                    std::vector<uint64_t> comp;
                    while (true) {
                        uint64_t w = tarjan_stack.back();
                        tarjan_stack.pop_back();
                        on_stack.erase(w);
                        comp.push_back(w);
                        if (w == u) break;
                    }
                    if (comp.size() >= 2 || self_loop) {
                        for (uint64_t w : comp) scc_origins_.insert(w);
                    }
                }
            }
        }
    }

    void count_block_refs(const Expr* e, std::unordered_set<const Expr*>& seen) {
        if (!e || !seen.insert(e).second) return;
        if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
            if (b->kind == BuiltinKind::Block) {
                if (DirectProto body = match_direct_proto(*b); body.ast) ++block_proto_refs_[body.ast->get()];
            } else if (b->kind == BuiltinKind::Branch && b->args.size() == 3) {
                for (size_t i = 1; i <= 2; ++i) {
                    if (DirectProto arm = match_direct_proto_val(b->args[i]); arm.ast) ++block_proto_refs_[arm.ast->get()];
                }
            }
            for (const auto& arg : b->args) count_block_refs(arg.get(), seen);
        } else if (const auto* s = std::get_if<SequenceExpr>(&e->node)) {
            for (const auto& item : s->items) count_block_refs(item.get(), seen);
        } else if (const auto* v = std::get_if<ValueExpr>(&e->node)) {
            auto walk_v = [&](auto& self, const AstValue& av) -> void {
                if (const auto* ap = std::get_if<AstProtoVal>(&av.data); ap && ap->ast) count_block_refs(ap->ast.get(), seen);
                else if (const auto* sv = std::get_if<StructVal>(&av.data)) for (const auto& f : sv->fields) self(self, f.value);
            };
            walk_v(walk_v, v->value);
        }
    }

    bool rewrite_value_cow(AstValue& av) {
        if (auto* ap = std::get_if<AstProtoVal>(&av.data)) {
            if (!ap->ast) return false;
            ExprPtr next = rewrite_cow(ap->ast);
            if (next.get() != ap->ast.get()) { ap->ast = std::move(next); return true; }
            return false;
        }
        if (auto* sv = std::get_if<StructVal>(&av.data)) {
            bool changed = false;
            for (AstStructField& field : sv->fields) changed |= rewrite_value_cow(field.value);
            return changed;
        }
        return false;
    }

    std::optional<std::vector<ExprPtr>> map_exprs_cow(const std::vector<ExprPtr>& in) {
        bool changed = false;
        std::vector<ExprPtr> out;
        out.reserve(in.size());
        for (const auto& item : in) {
            ExprPtr next = rewrite_cow(item);
            if (next.get() != item.get()) changed = true;
            out.push_back(std::move(next));
        }
        return changed ? std::optional(std::move(out)) : std::nullopt;
    }

    std::vector<ExprPtr> map_exprs_clone(
        const std::vector<ExprPtr>& in, size_t depth,
        std::unordered_map<const Expr*, ExprPtr>& clone_map) {
        std::vector<ExprPtr> out;
        out.reserve(in.size());
        for (const auto& item : in) out.push_back(instantiate_cloned(item, depth, clone_map));
        return out;
    }

    ExprPtr try_clone_body(const ExprPtr& body, uint64_t origin_id, size_t depth, size_t max_nodes, size_t& site_counter) {
        if (max_nodes == 0) return nullptr;
        if (origin_id != 0 && scc_origins_.contains(origin_id)) {
            ++stats_.skipped_by_depth_or_cycle;
            return nullptr;
        }
        if (depth >= opts_.max_inline_depth || active_occurrences(body.get()) > opts_.max_recursive_unroll) {
            ++stats_.skipped_by_depth_or_cycle;
            return nullptr;
        }
        const size_t body_sz = body_node_count(body);
        if (body_sz > max_nodes) { ++stats_.skipped_by_size; return nullptr; }
        if (stats_.added_expr_nodes >= opts_.max_added_nodes || body_sz > opts_.max_added_nodes - stats_.added_expr_nodes) { ++stats_.skipped_by_budget; return nullptr; }

        ++site_counter;
        stats_.added_expr_nodes += body_sz;
        active_stack_.push_back(body.get());
        std::unordered_map<const Expr*, ExprPtr> clone_map;
        ExprPtr cloned = instantiate_cloned(body, depth + 1, clone_map);
        active_stack_.pop_back();
        return cloned;
    }

    bool needs_unshare(const Expr* expr) {
        if (!analysis_ || !expr || std::holds_alternative<ValueExpr>(expr->node)) return false;
        if (auto it = unshare_cache_.find(expr); it != unshare_cache_.end()) return it->second;
        bool unshare = lossy_join_exprs_.contains(expr);
        if (!unshare) {
            // Insert false transiently to guard against cycles.
            unshare_cache_.emplace(expr, false);
            if (const auto* b = std::get_if<BuiltinExpr>(&expr->node)) {
                for (const auto& a : b->args) {
                    if (needs_unshare(a.get())) { unshare = true; break; }
                }
            } else if (const auto* s = std::get_if<SequenceExpr>(&expr->node)) {
                for (const auto& item : s->items) {
                    if (needs_unshare(item.get())) { unshare = true; break; }
                }
            }
            unshare_cache_[expr] = unshare;
            return unshare;
        }
        unshare_cache_.emplace(expr, true);
        return true;
    }

    ExprPtr rewrite_cow(const ExprPtr& expr) {
        if (!expr) return nullptr;
        const bool unshare = analysis_ && needs_unshare(expr.get());
        if (!unshare) {
            if (auto it = cow_cache_.find(expr.get()); it != cow_cache_.end()) return it->second;
        }

        const bool clone_this = analysis_ && lossy_join_exprs_.contains(expr.get()) &&
                                !seen_unshared_.insert(expr.get()).second;
        if (!analysis_) {
            if (const auto* b = std::get_if<BuiltinExpr>(&expr->node); b && b->args.empty()) {
                if (!seen_zero_arg_.insert(expr.get()).second) {
                    return Ast::make_expr<BuiltinExpr>(b->kind, std::vector<ExprPtr>{});
                }
                return expr;
            }
        }

        ExprPtr result = expr;
        if (const auto* b = std::get_if<BuiltinExpr>(&expr->node)) {
            if (DirectProto body = match_direct_proto(*b); body.ast) {
                if (b->kind == BuiltinKind::Evaluate) {
                    if (ExprPtr inlined = try_clone_body(*body.ast, body.origin_id, 0, opts_.max_body_nodes, stats_.inlined_eval_sites)) {
                        return inlined;
                    }
                } else if (auto it = block_proto_refs_.find(body.ast->get()); it != block_proto_refs_.end() && it->second > 1) {
                    if (ExprPtr cloned = try_clone_body(*body.ast, body.origin_id, 0, opts_.max_block_clone_nodes, stats_.cloned_block_sites)) {
                        std::vector<ExprPtr> new_args;
                        new_args.reserve(b->args.size());
                        new_args.push_back(Ast::make_expr<BuiltinExpr>(
                            BuiltinKind::Proto,
                            std::vector<ExprPtr>{Ast::make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(cloned), body.origin_id}))}));
                        for (size_t i = 1; i < b->args.size(); ++i) new_args.push_back(rewrite_cow(b->args[i]));
                        return Ast::make_expr<BuiltinExpr>(b->kind, std::move(new_args));
                    }
                }
            } else if (b->kind == BuiltinKind::Branch && b->args.size() == 3) {
                std::vector<ExprPtr> new_args;
                bool branch_changed = false;
                for (size_t i = 0; i < 3; ++i) {
                    ExprPtr next_arg;
                    if (i >= 1) {
                        if (DirectProto arm = match_direct_proto_val(b->args[i]); arm.ast) {
                            if (auto it = block_proto_refs_.find(arm.ast->get()); it != block_proto_refs_.end() && it->second > 1) {
                                if (ExprPtr cloned = try_clone_body(*arm.ast, arm.origin_id, 0, opts_.max_block_clone_nodes, stats_.cloned_block_sites)) {
                                    next_arg = Ast::make_expr<BuiltinExpr>(
                                        BuiltinKind::Proto,
                                        std::vector<ExprPtr>{Ast::make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(cloned), arm.origin_id}))});
                                    branch_changed = true;
                                }
                            }
                        }
                    }
                    if (!next_arg) {
                        next_arg = rewrite_cow(b->args[i]);
                        if (next_arg.get() != b->args[i].get()) branch_changed = true;
                    }
                    if (branch_changed && new_args.empty()) {
                        new_args.reserve(3);
                        for (size_t j = 0; j < i; ++j) new_args.push_back(b->args[j]);
                    }
                    if (branch_changed) new_args.push_back(std::move(next_arg));
                }
                if (branch_changed) {
                    return Ast::make_expr<BuiltinExpr>(b->kind, std::move(new_args));
                }
                return expr;
            }
            if (auto new_args = map_exprs_cow(b->args)) {
                result = Ast::make_expr<BuiltinExpr>(b->kind, std::move(*new_args));
            } else if (clone_this) {
                ++stats_.unshared_nodes;
                result = Ast::make_expr<BuiltinExpr>(b->kind, b->args);
            }
        } else if (const auto* s = std::get_if<SequenceExpr>(&expr->node)) {
            if (auto new_items = map_exprs_cow(s->items)) {
                result = Ast::make_expr<SequenceExpr>(std::move(*new_items));
            } else if (clone_this) {
                ++stats_.unshared_nodes;
                result = Ast::make_expr<SequenceExpr>(s->items);
            }
        } else if (const auto* v = std::get_if<ValueExpr>(&expr->node)) {
            if (std::holds_alternative<AstProtoVal>(v->value.data) || std::holds_alternative<StructVal>(v->value.data)) {
                AstValue copy = v->value;
                if (rewrite_value_cow(copy)) result = Ast::make_expr<ValueExpr>(std::move(copy));
            }
        }

        if (!unshare) {
            cow_cache_.emplace(expr.get(), result);
        }
        return result;
    }

    ExprPtr instantiate_cloned(
        const ExprPtr& expr, size_t depth,
        std::unordered_map<const Expr*, ExprPtr>& clone_map) {
        if (!expr) return nullptr;
        if (auto it = clone_map.find(expr.get()); it != clone_map.end()) return it->second;

        ExprPtr cloned;
        if (const auto* b = std::get_if<BuiltinExpr>(&expr->node)) {
            if (b->args.empty()) {
                return Ast::make_expr<BuiltinExpr>(b->kind, std::vector<ExprPtr>{});
            }
            if (b->kind == BuiltinKind::Evaluate) {
                if (DirectProto body = match_direct_proto(*b); body.ast) {
                    if (ExprPtr inlined = try_clone_body(*body.ast, body.origin_id, depth, opts_.max_body_nodes, stats_.inlined_eval_sites)) {
                        return clone_map.emplace(expr.get(), std::move(inlined)).first->second;
                    }
                    cloned = Ast::make_expr<BuiltinExpr>(b->kind, std::vector<ExprPtr>{rewrite_cow(b->args[0])});
                    return clone_map.emplace(expr.get(), std::move(cloned)).first->second;
                }
            }
            cloned = Ast::make_expr<BuiltinExpr>(b->kind, map_exprs_clone(b->args, depth, clone_map));
        } else if (const auto* s = std::get_if<SequenceExpr>(&expr->node)) {
            cloned = Ast::make_expr<SequenceExpr>(map_exprs_clone(s->items, depth, clone_map));
        } else if (const auto* v = std::get_if<ValueExpr>(&expr->node)) {
            if (std::holds_alternative<AstProtoVal>(v->value.data) || std::holds_alternative<StructVal>(v->value.data)) {
                // Shallow layer-by-layer clone: keep nested AstProtoVal bodies untouched so
                // AstConstProp can prune dead branches/fold targets before the next inline pass.
                cloned = Ast::make_expr<ValueExpr>(v->value);
            } else {
                cloned = Ast::make_expr<ValueExpr>(v->value);
            }
        }
        return clone_map.emplace(expr.get(), std::move(cloned)).first->second;
    }

    InlineOptions opts_;
    const ConstPropAnalysis* analysis_ = nullptr;
    InlineStats stats_;
    std::unordered_map<const Expr*, size_t> body_size_cache_;
    std::unordered_map<const Expr*, size_t> block_proto_refs_;
    std::unordered_map<const Expr*, ExprPtr> cow_cache_;
    std::unordered_map<const Expr*, bool> unshare_cache_;
    std::unordered_set<const Expr*> lossy_join_exprs_;
    std::unordered_set<const Expr*> seen_unshared_;
    std::unordered_set<const Expr*> seen_zero_arg_;
    std::vector<const Expr*> active_stack_;
    std::unordered_set<uint64_t> scc_origins_;
};

} // namespace

InlineResult inline_small_protos(
    const Ast::ExprPtr& root, const InlineOptions& opts, const ConstPropAnalysis* analysis) {
    if (analysis && analysis->analyzed_root != root.get()) {
        throw std::runtime_error("AstInline: ConstPropAnalysis does not match AST root");
    }
    const bool profile = Runtime::Profiler::enabled();
    const double start = profile ? Runtime::Profiler::elapsed_sec() : 0;
    SmallProtoInliner inliner(opts, analysis);
    auto result = inliner.run(root);
    if (profile) {
        const auto& s = result.stats;
        std::fprintf(stderr, "[profile] opt.inline: %.3f ms eval_sites=%zu block_clones=%zu added_nodes=%zu "
                             "unshared=%zu skipped_size=%zu skipped_budget=%zu skipped_depth_or_cycle=%zu\n",
                     (Runtime::Profiler::elapsed_sec() - start) * 1000, s.inlined_eval_sites, s.cloned_block_sites,
                     s.added_expr_nodes, s.unshared_nodes, s.skipped_by_size, s.skipped_by_budget, s.skipped_by_depth_or_cycle);
    }
    return result;
}

} // namespace reverSilly::Lang::Opt
