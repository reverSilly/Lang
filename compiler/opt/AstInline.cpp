#include "AstInline.h"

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
    explicit SmallProtoInliner(const InlineOptions& opts) : opts_(opts) {}

    InlineResult run(const ExprPtr& root) {
        InlineResult res;
        if (!root || !opts_.enabled) {
            res.root = root;
            return res;
        }
        res.root = rewrite_cow(root);
        res.stats = stats_;
        return res;
    }

private:
    // Count unique Expr nodes in a prototype's own skeleton (traversing direct
    // AstProtoVal children, but NOT descending into StructVal constant environments).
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
                for (const auto& arg : b->args) {
                    if (arg) stack.push_back(arg.get());
                }
            } else if (const auto* s = std::get_if<SequenceExpr>(&cur->node)) {
                for (const auto& item : s->items) {
                    if (item) stack.push_back(item.get());
                }
            } else if (const auto* v = std::get_if<ValueExpr>(&cur->node)) {
                if (const auto* ap = std::get_if<AstProtoVal>(&v->value.data); ap && ap->ast) {
                    stack.push_back(ap->ast.get());
                }
            }
        }
        const size_t n = visited.size();
        body_size_cache_.emplace(root.get(), n);
        return n;
    }

    size_t active_occurrences(const Expr* proto_root) const noexcept {
        size_t count = 0;
        for (const Expr* p : active_stack_) {
            if (p == proto_root) ++count;
        }
        return count;
    }

    // Check if `expr` is `#evaluate(ValueExpr(AstProtoVal(body)))` and return `body`.
    static const ExprPtr* match_direct_eval_proto(const BuiltinExpr& b) noexcept {
        if (b.kind != BuiltinKind::Evaluate || b.args.size() != 1 || !b.args[0]) {
            return nullptr;
        }
        const auto* ve = std::get_if<ValueExpr>(&b.args[0]->node);
        if (!ve) return nullptr;
        const auto* ap = std::get_if<AstProtoVal>(&ve->value.data);
        if (!ap || !ap->ast) return nullptr;
        return &ap->ast;
    }

    // Rewrite StructVal fields in CoW mode (sharing unchanged AstProtoVal environments).
    bool rewrite_struct_val_cow(StructVal& sv) {
        bool changed = false;
        for (AstStructField& field : sv.fields) {
            if (rewrite_value_cow(field.value)) {
                changed = true;
            }
        }
        return changed;
    }

    bool rewrite_value_cow(AstValue& av) {
        if (auto* ap = std::get_if<AstProtoVal>(&av.data)) {
            if (!ap->ast) return false;
            ExprPtr next = rewrite_cow(ap->ast);
            if (next.get() != ap->ast.get()) {
                ap->ast = std::move(next);
                return true;
            }
            return false;
        }
        if (auto* sv = std::get_if<StructVal>(&av.data)) {
            return rewrite_struct_val_cow(*sv);
        }
        return false;
    }

    // Try to inline `#evaluate(AstProtoVal(body))` at `depth`. Returns nullptr if skipped.
    ExprPtr try_inline_eval(const ExprPtr& body, size_t depth) {
        if (depth >= opts_.max_inline_depth ||
            active_occurrences(body.get()) > opts_.max_recursive_unroll) {
            ++stats_.skipped_by_depth_or_cycle;
            return nullptr;
        }
        const size_t body_sz = body_node_count(body);
        if (body_sz > opts_.max_body_nodes) {
            ++stats_.skipped_by_size;
            return nullptr;
        }
        if (stats_.added_expr_nodes + body_sz > opts_.max_added_nodes) {
            ++stats_.skipped_by_budget;
            return nullptr;
        }

        ++stats_.inlined_eval_sites;
        stats_.added_expr_nodes += body_sz;

        active_stack_.push_back(body.get());
        std::unordered_map<const Expr*, ExprPtr> clone_map;
        ExprPtr inlined = instantiate_cloned(body, depth + 1, clone_map);
        active_stack_.pop_back();
        return inlined;
    }

    // Top-level Copy-on-Write DAG traversal (depth == 0). Preserves pointer identity
    // for untouched subtrees and avoids redundant rewrites of shared large protos.
    ExprPtr rewrite_cow(const ExprPtr& expr) {
        if (!expr) return nullptr;
        if (auto it = cow_cache_.find(expr.get()); it != cow_cache_.end()) {
            return it->second;
        }

        ExprPtr result = expr;
        if (const auto* b = std::get_if<BuiltinExpr>(&expr->node)) {
            if (const ExprPtr* body = match_direct_eval_proto(*b)) {
                if (ExprPtr inlined = try_inline_eval(*body, /*depth=*/0)) {
                    return inlined;
                }
            }
            bool changed = false;
            std::vector<ExprPtr> new_args;
            new_args.reserve(b->args.size());
            for (const auto& arg : b->args) {
                ExprPtr next = rewrite_cow(arg);
                if (next.get() != arg.get()) changed = true;
                new_args.push_back(std::move(next));
            }
            if (changed) {
                result = Ast::make_expr<BuiltinExpr>(b->kind, std::move(new_args));
            }
        } else if (const auto* s = std::get_if<SequenceExpr>(&expr->node)) {
            bool changed = false;
            std::vector<ExprPtr> new_items;
            new_items.reserve(s->items.size());
            for (const auto& item : s->items) {
                ExprPtr next = rewrite_cow(item);
                if (next.get() != item.get()) changed = true;
                new_items.push_back(std::move(next));
            }
            if (changed) {
                result = Ast::make_expr<SequenceExpr>(std::move(new_items));
            }
        } else if (const auto* v = std::get_if<ValueExpr>(&expr->node)) {
            if (std::holds_alternative<AstProtoVal>(v->value.data) ||
                std::holds_alternative<StructVal>(v->value.data)) {
                AstValue copy = v->value;
                if (rewrite_value_cow(copy)) {
                    result = Ast::make_expr<ValueExpr>(std::move(copy));
                }
            }
        }

        cow_cache_.emplace(expr.get(), result);
        return result;
    }

    // Clone every Expr node in an inlined body (allocating fresh `const Expr*` per
    // call site while preserving intra-body DAG sharing via `clone_map`) and expand
    // nested small `#evaluate(AstProtoVal)` calls up to `max_inline_depth`.
    // StructVal constant environments are NOT deep-cloned across call sites.
    ExprPtr instantiate_cloned(
        const ExprPtr& expr,
        size_t depth,
        std::unordered_map<const Expr*, ExprPtr>& clone_map) {
        if (!expr) return nullptr;
        if (auto it = clone_map.find(expr.get()); it != clone_map.end()) {
            return it->second;
        }

        ExprPtr cloned;
        if (const auto* b = std::get_if<BuiltinExpr>(&expr->node)) {
            if (const ExprPtr* body = match_direct_eval_proto(*b)) {
                if (ExprPtr inlined = try_inline_eval(*body, depth)) {
                    clone_map.emplace(expr.get(), inlined);
                    return inlined;
                }
                // Skipped by size/depth/budget/cycle: keep target proto shared via CoW
                // instead of deep-cloning it.
                std::vector<ExprPtr> new_args;
                new_args.push_back(rewrite_cow(b->args[0]));
                cloned = Ast::make_expr<BuiltinExpr>(b->kind, std::move(new_args));
                clone_map.emplace(expr.get(), cloned);
                return cloned;
            }
            std::vector<ExprPtr> new_args;
            new_args.reserve(b->args.size());
            for (const auto& arg : b->args) {
                new_args.push_back(instantiate_cloned(arg, depth, clone_map));
            }
            cloned = Ast::make_expr<BuiltinExpr>(b->kind, std::move(new_args));
        } else if (const auto* s = std::get_if<SequenceExpr>(&expr->node)) {
            std::vector<ExprPtr> new_items;
            new_items.reserve(s->items.size());
            for (const auto& item : s->items) {
                new_items.push_back(instantiate_cloned(item, depth, clone_map));
            }
            cloned = Ast::make_expr<SequenceExpr>(std::move(new_items));
        } else if (const auto* v = std::get_if<ValueExpr>(&expr->node)) {
            if (const auto* ap = std::get_if<AstProtoVal>(&v->value.data)) {
                // Clone direct AstProtoVal bodies (e.g. #block/#branch inside an inlined
                // wrapper) so each call site gets independent ProtoId / StaticFrame.
                ExprPtr inner = ap->ast ? instantiate_cloned(ap->ast, depth, clone_map) : nullptr;
                cloned = Ast::make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(inner)}));
            } else if (std::holds_alternative<StructVal>(v->value.data)) {
                // Keep captured StructVal environments shared via CoW instead of deep-cloning.
                AstValue copy = v->value;
                (void)rewrite_value_cow(copy);
                cloned = Ast::make_expr<ValueExpr>(std::move(copy));
            } else {
                cloned = Ast::make_expr<ValueExpr>(v->value);
            }
        }

        clone_map.emplace(expr.get(), cloned);
        return cloned;
    }

    InlineOptions opts_;
    InlineStats stats_;
    std::unordered_map<const Expr*, size_t> body_size_cache_;
    std::unordered_map<const Expr*, ExprPtr> cow_cache_;
    std::vector<const Expr*> active_stack_;
};

} // namespace

InlineResult inline_small_protos(const Ast::ExprPtr& root, const InlineOptions& opts) {
    SmallProtoInliner inliner(opts);
    return inliner.run(root);
}

} // namespace reverSilly::Lang::Opt
