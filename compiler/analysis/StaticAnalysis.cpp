#include "StaticAnalysis.h"
#include "../runtime/AstValueBridge.h"
#include "../runtime/Prototype.h"
#include "../utility/Overloaded.h"

#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>

#if defined(LANG_HAS_SOUFFLE)
#include <memory>
#include <souffle/SouffleInterface.h>
#endif

namespace reverSilly::Lang::Analysis {

namespace {

uint64_t pack_u64(int32_t hi, int32_t lo) noexcept {
    return (static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32) | static_cast<uint32_t>(lo);
}

class FactExtractor {
public:
    ExtractedFacts run(const Ast::ExprPtr& root, const Opt::ConstPropAnalysis& cp) {
        out_.index = AstIndex::build(root);
        if (!root) return std::move(out_);

        AstIndex& idx = *out_.index;
        out_.is_ast_proto = idx.ast_proto_ids();

        for (size_t vid_sz = 1; vid_sz <= idx.value_count(); ++vid_sz) {
            const int32_t vid = static_cast<int32_t>(vid_sz);
            const Ast::AstValue* av = idx.value(vid);
            if (!av) continue;
            if (std::holds_alternative<Ast::IntrinsicVal>(av->data)) {
                out_.is_non_ast_proto.push_back(vid);
            } else if (std::holds_alternative<Ast::FfiExternVal>(av->data) ||
                       std::holds_alternative<Ast::FfiBindPtrVal>(av->data)) {
                out_.is_non_ast_proto.push_back(vid);
                out_.proto_may_escape_this.push_back(vid);
            }
        }

        for (int32_t pid : idx.ast_proto_ids()) {
            const Ast::Expr* proot = idx.proto_root(pid);
            if (!proot) continue;
            out_.proto_root.emplace_back(pid, visit_expr(proot, pid).first);
        }

        emit_constprop_facts(idx, cp);
        return std::move(out_);
    }

private:
    std::optional<int32_t> resolve_cp_proto(
        const AstIndex& idx, const Opt::ConstPropAnalysis& cp, const Ast::Expr* arg_e) const {
        if (!cp.rt) return std::nullopt;
        if (auto it = cp.exprs.find(arg_e); it != cp.exprs.end()) {
            if (const auto* sp = std::get_if<Opt::SymbolicProto>(&it->second.value.data); sp && sp->desc) {
                if (const auto* ap = std::get_if<Runtime::AstProtoDesc>(&sp->desc->payload)) {
                    return ap->ast ? idx.ast_proto_id(ap->ast.get()) : std::nullopt;
                }
                try {
                    const uint64_t desc_addr = reinterpret_cast<uint64_t>(sp->desc);
                    return idx.value_id(Runtime::reify_ast_value(*cp.rt, cp.rt->make_proto_desc(desc_addr)));
                } catch (const std::runtime_error&) {
                    return std::nullopt;
                }
            }
        }
        return std::nullopt;
    }

    void emit_constprop_facts(const AstIndex& idx, const Opt::ConstPropAnalysis& cp) {
        std::unordered_map<uint32_t, int32_t> cp_fid_to_eid;
        cp_fid_to_eid.emplace(0u, 0);
        for (const auto& [expr, ei] : cp.exprs) {
            if (!ei.frame) continue;
            auto eid = idx.expr_id(expr);
            if (!eid) continue;
            cp_fid_to_eid.emplace(ei.frame->frame_id, *eid);
            if (ei.frame->is_static_layout) out_.cp_frame_layout_ok.push_back(*eid);
            if (ei.frame->closed_shape) out_.cp_frame_has_closed_shape.push_back(*eid);
        }

        const auto* ptr_sl = cp.rt
            ? reinterpret_cast<const Runtime::ShapeLayout*>(cp.rt->shapes.pointer_shape)
            : nullptr;

        for (const auto& [key, val] : cp.frame_exprs) {
            auto owner_it = cp_fid_to_eid.find(key.frame_id);
            if (owner_it == cp_fid_to_eid.end()) continue;
            auto eid_opt = idx.expr_id(key.expr);
            if (!eid_opt) continue;
            const int32_t owner_eid = owner_it->second;
            const int32_t eid = *eid_opt;

            if (const auto* sf = std::get_if<Opt::SymbolicFrame>(&val.data)) {
                if (auto fit = cp_fid_to_eid.find(sf->frame_id); fit != cp_fid_to_eid.end()) {
                    out_.cp_frame_ptr_frame.emplace_back(owner_eid, eid, fit->second);
                    const auto* b = std::get_if<Ast::BuiltinExpr>(&key.expr->node);
                    if (b && b->kind == Ast::BuiltinKind::This && sf->frame_id == key.frame_id &&
                        sf->shape && sf->shape->is_complete()) {
                        out_.cp_complete_this.emplace_back(owner_eid, eid);
                    }
                } else {
                    out_.cp_frame_ptr_unknown.emplace_back(owner_eid, eid);
                }
            } else if (const auto* ss = std::get_if<Opt::SymbolicSlot>(&val.data)) {
                if (ss->alloc_id != 0) {
                    if (auto fit = cp_fid_to_eid.find(ss->frame_id); fit != cp_fid_to_eid.end()) {
                        out_.cp_frame_ptr_slot.emplace_back(owner_eid, eid, fit->second);
                    } else {
                        out_.cp_frame_ptr_unknown.emplace_back(owner_eid, eid);
                    }
                } else {
                    out_.cp_frame_ptr_unknown.emplace_back(owner_eid, eid);
                }
            } else if (val.is_top() || (cp.rt && val.shape_layout(cp.rt->shapes) == ptr_sl)) {
                out_.cp_frame_ptr_unknown.emplace_back(owner_eid, eid);
            }
        }

        for (const auto& [expr, _] : cp.exprs) {
            auto eid_opt = idx.expr_id(expr);
            if (!eid_opt) continue;
            const int32_t eid = *eid_opt;

            const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node);
            if (!b) continue;
            using K = Ast::BuiltinKind;
            if (b->kind == K::Evaluate && !b->args.empty()) {
                if (auto pid = resolve_cp_proto(idx, cp, b->args[0].get())) {
                    out_.cp_eval_target.emplace_back(eid, *pid);
                } else {
                    out_.cp_eval_unknown.push_back(eid);
                }
            } else if (b->kind == K::Block && !b->args.empty()) {
                if (auto pid = resolve_cp_proto(idx, cp, b->args[0].get())) {
                    out_.cp_block_target.emplace_back(eid, *pid);
                } else {
                    out_.cp_block_unknown.push_back(eid);
                }
            } else if (b->kind == K::Branch && b->args.size() == 3) {
                int32_t dead_arm = 0;
                if (cp.rt) {
                    if (auto cond = cp.const_as<uint8_t>(b->args[0].get(), cp.rt->shapes.raw1_shape)) {
                        dead_arm = (*cond != 0) ? 2 : 1;
                    }
                }
                for (int32_t arm = 1; arm <= 2; ++arm) {
                    if (arm == dead_arm) {
                        out_.cp_branch_dead.emplace_back(eid, arm);
                        continue;
                    }
                    if (auto pid = resolve_cp_proto(idx, cp, b->args[static_cast<size_t>(arm)].get())) {
                        out_.cp_branch_target.emplace_back(eid, arm, *pid);
                    } else {
                        out_.cp_branch_unknown.emplace_back(eid, arm);
                    }
                }
            }
        }
    }

    std::pair<int32_t, bool> visit_expr(const Ast::Expr* expr, int32_t owner_proto) {
        if (!expr) return {-1, false};
        const int32_t eid = out_.index->expr_id(expr).value_or(-1);
        if (eid <= 0) return {-1, false};

        const uint64_t own_key = pack_u64(eid, owner_proto);
        if (!seen_in_proto_.insert(own_key).second) {
            auto it = can_break_.find(eid);
            return {eid, it != can_break_.end() && it->second};
        }
        out_.in_proto.emplace_back(eid, owner_proto);

        if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
            if (b->kind == Ast::BuiltinKind::Block ||
                b->kind == Ast::BuiltinKind::Evaluate ||
                b->kind == Ast::BuiltinKind::Branch) {
                out_.proto_call_site.emplace_back(owner_proto, eid, static_cast<int32_t>(b->kind));
            }
        }

        if (!emitted_exprs_.insert(eid).second) {
            std::visit(Utility::Overloaded{
                [](const Ast::ValueExpr&) {},
                [&](const Ast::BuiltinExpr& b) { for (const auto& a : b.args) (void)visit_expr(a.get(), owner_proto); },
                [&](const Ast::SequenceExpr& s) { for (const auto& x : s.items) (void)visit_expr(x.get(), owner_proto); },
            }, expr->node);
            auto it = can_break_.find(eid);
            return {eid, it != can_break_.end() && it->second};
        }

        bool cb = false;
        std::visit(Utility::Overloaded{
            [&](const Ast::ValueExpr&) {
                out_.expr_always_ft.push_back(eid);
            },
            [&](const Ast::BuiltinExpr& b) {
                using K = Ast::BuiltinKind;
                out_.expr_builtin.emplace_back(eid, static_cast<int32_t>(b.kind));
                if (b.kind == K::Block) ++out_.total_block_sites;
                if (b.kind == K::Evaluate) ++out_.total_eval_sites;
                std::vector<int32_t> cf_kids;
                for (size_t i = 0; i < b.args.size(); ++i) {
                    auto [cid, c_cb] = visit_expr(b.args[i].get(), owner_proto);
                    out_.expr_arg.emplace_back(eid, static_cast<int32_t>(i), cid);
                    if (c_cb) cf_kids.push_back(cid);
                }
                if (b.kind == K::Break || b.kind == K::Evaluate || b.kind == K::Branch) {
                    cb = true;
                } else if (cf_kids.empty()) {
                    out_.expr_always_ft.push_back(eid);
                } else if (cf_kids.size() == 1) {
                    cb = true;
                    out_.expr_cf_1.emplace_back(eid, cf_kids[0]);
                } else {
                    cb = true;
                    out_.expr_cf_len.emplace_back(eid, static_cast<int32_t>(cf_kids.size()));
                    for (size_t i = 0; i < cf_kids.size(); ++i) {
                        out_.expr_cf_child.emplace_back(eid, static_cast<int32_t>(i), cf_kids[i]);
                    }
                }
            },
            [&](const Ast::SequenceExpr& s) {
                std::vector<int32_t> cf_kids;
                for (const auto& item : s.items) {
                    auto [cid, c_cb] = visit_expr(item.get(), owner_proto);
                    if (c_cb) cf_kids.push_back(cid);
                }
                if (cf_kids.empty()) {
                    out_.expr_always_ft.push_back(eid);
                } else if (cf_kids.size() == 1) {
                    cb = true;
                    out_.expr_cf_1.emplace_back(eid, cf_kids[0]);
                } else {
                    cb = true;
                    out_.expr_cf_len.emplace_back(eid, static_cast<int32_t>(cf_kids.size()));
                    for (size_t i = 0; i < cf_kids.size(); ++i) {
                        out_.expr_cf_child.emplace_back(eid, static_cast<int32_t>(i), cf_kids[i]);
                    }
                }
            },
        }, expr->node);
        can_break_.emplace(eid, cb);
        return {eid, cb};
    }

    ExtractedFacts out_;
    std::unordered_set<uint64_t> seen_in_proto_;
    std::unordered_set<int32_t> emitted_exprs_;
    std::unordered_map<int32_t, bool> can_break_;
};

template <typename Map>
std::optional<typename Map::mapped_type> lookup_by_expr(
    const std::shared_ptr<AstIndex>& index, const Map& tbl, const Ast::Expr* e) {
    if (!index) return std::nullopt;
    auto eid = index->expr_id(e);
    if (!eid) return std::nullopt;
    auto it = tbl.find(*eid);
    return it != tbl.end() ? std::optional(it->second) : std::nullopt;
}

} // namespace

bool static_analysis_available() noexcept {
#if defined(LANG_HAS_SOUFFLE)
    return true;
#else
    return false;
#endif
}

ExtractedFacts extract_facts(const Ast::ExprPtr& root, const Opt::ConstPropAnalysis& cp) {
    return FactExtractor().run(root, cp);
}

bool AnalysisResult::is_static_frame(const Ast::Expr* block_expr) const {
    auto eid = index ? index->expr_id(block_expr) : std::nullopt;
    return eid && static_frames.contains(*eid);
}

bool AnalysisResult::is_static_frame_alloca_by_id(int32_t frame_id) const {
    return static_frame_allocas.contains(frame_id);
}

bool AnalysisResult::frame_always_breaks_by_id(int32_t frame_id) const {
    return frame_always_breaks.contains(frame_id);
}

std::optional<int32_t> AnalysisResult::monomorphic_eval_proto(const Ast::Expr* eval_expr) const {
    return lookup_by_expr(index, monomorphic_evals, eval_expr);
}

std::optional<int32_t> AnalysisResult::monomorphic_block_proto(const Ast::Expr* block_expr) const {
    return lookup_by_expr(index, monomorphic_blocks, block_expr);
}

std::optional<int32_t> AnalysisResult::monomorphic_branch_proto(
    const Ast::Expr* branch_expr, int32_t branch_idx) const {
    if (branch_idx == 1) return lookup_by_expr(index, monomorphic_branch_then, branch_expr);
    if (branch_idx == 2) return lookup_by_expr(index, monomorphic_branch_else, branch_expr);
    return std::nullopt;
}

const Ast::AstShape* AnalysisResult::shape_layout(int32_t shape_id) const noexcept {
    return index ? index->shape_layout(shape_id) : nullptr;
}

std::string AnalysisResult::describe_expr(const Ast::Expr* expr) const {
    if (!available || !expr) return {};
    std::ostringstream oss;
    auto sep = [&]() { if (oss.tellp() > 0) oss << ", "; };
    if (is_static_frame(expr)) { sep(); oss << "StaticFrame"; }
    if (auto p = monomorphic_block_proto(expr)) { sep(); oss << "MonoBlock(p" << *p << ')'; }
    if (auto p = monomorphic_eval_proto(expr)) { sep(); oss << "MonoEval(p" << *p << ')'; }
    return oss.str();
}

AnalysisResult analyze_ast(const Ast::ExprPtr& root, const Opt::ConstPropAnalysis& cp) {
    AnalysisResult res;
    if (!root) return res;

    ExtractedFacts facts = extract_facts(root, cp);
    res.index = facts.index;
    res.stats.unique_exprs = res.index->expr_count();
    res.stats.unique_values = res.index->value_count();
    res.stats.unique_shapes = res.index->shape_count();
    res.stats.total_block_sites = facts.total_block_sites;
    res.stats.total_eval_sites = facts.total_eval_sites;

#if !defined(LANG_HAS_SOUFFLE)
    res.available = false;
    return res;
#else
    res.available = true;
    std::unique_ptr<souffle::SouffleProgram> prog(
        souffle::ProgramFactory::newInstance("lang_static_analysis"));
    if (!prog) {
        throw std::runtime_error("StaticAnalysis: failed to instantiate Souffle program 'lang_static_analysis'");
    }

    auto rel = [&](const char* name) -> souffle::Relation* {
        souffle::Relation* r = prog->getRelation(name);
        if (!r) throw std::runtime_error(std::string("StaticAnalysis: missing Souffle relation '") + name + "'");
        return r;
    };
    auto insert_rel = [&](const char* name, const auto& rows) {
        auto* r = rel(name);
        for (const auto& row : rows) {
            souffle::tuple t(r);
            if constexpr (std::is_integral_v<std::decay_t<decltype(row)>>) {
                t << souffle::RamSigned(row);
            } else {
                std::apply([&](auto... xs) { ((t << souffle::RamSigned(xs)), ...); }, row);
            }
            r->insert(t);
        }
    };
    auto read_rel1 = [&](const char* name, auto&& fn) {
        for (auto& t : *rel(name)) { souffle::RamSigned a = 0; t >> a; fn(static_cast<int32_t>(a)); }
    };
    auto read_rel2 = [&](const char* name, auto&& fn) {
        for (auto& t : *rel(name)) {
            souffle::RamSigned a = 0, b = 0; t >> a >> b;
            fn(static_cast<int32_t>(a), static_cast<int32_t>(b));
        }
    };
    auto read_rel3 = [&](const char* name, auto&& fn) {
        for (auto& t : *rel(name)) {
            souffle::RamSigned a = 0, b = 0, c = 0; t >> a >> b >> c;
            fn(static_cast<int32_t>(a), static_cast<int32_t>(b), static_cast<int32_t>(c));
        }
    };

    insert_rel("in_proto", facts.in_proto);
    insert_rel("proto_root", facts.proto_root);
    insert_rel("expr_builtin", facts.expr_builtin);
    insert_rel("expr_arg", facts.expr_arg);
    insert_rel("proto_call_site", facts.proto_call_site);
    insert_rel("expr_always_ft", facts.expr_always_ft);
    insert_rel("expr_cf_1", facts.expr_cf_1);
    insert_rel("expr_cf_len", facts.expr_cf_len);
    insert_rel("expr_cf_child", facts.expr_cf_child);
    insert_rel("is_ast_proto", facts.is_ast_proto);
    insert_rel("is_non_ast_proto", facts.is_non_ast_proto);
    insert_rel("proto_may_escape_this", facts.proto_may_escape_this);
    insert_rel("cp_eval_target", facts.cp_eval_target);
    insert_rel("cp_eval_unknown", facts.cp_eval_unknown);
    insert_rel("cp_block_target", facts.cp_block_target);
    insert_rel("cp_block_unknown", facts.cp_block_unknown);
    insert_rel("cp_branch_target", facts.cp_branch_target);
    insert_rel("cp_branch_unknown", facts.cp_branch_unknown);
    insert_rel("cp_branch_dead", facts.cp_branch_dead);
    insert_rel("cp_frame_layout_ok", facts.cp_frame_layout_ok);
    insert_rel("cp_frame_has_closed_shape", facts.cp_frame_has_closed_shape);
    insert_rel("cp_frame_ptr_frame", facts.cp_frame_ptr_frame);
    insert_rel("cp_complete_this", facts.cp_complete_this);
    insert_rel("cp_frame_ptr_slot", facts.cp_frame_ptr_slot);
    insert_rel("cp_frame_ptr_unknown", facts.cp_frame_ptr_unknown);

    prog->run();

    read_rel1("static_frame", [&](int32_t f) { res.static_frames.insert(f); });
    read_rel1("static_frame_alloca", [&](int32_t f) { res.static_frame_allocas.insert(f); });
    read_rel1("frame_always_breaks", [&](int32_t f) { res.frame_always_breaks.insert(f); });
    read_rel2("monomorphic_block", [&](int32_t e, int32_t p) { res.monomorphic_blocks.emplace(e, p); });
    read_rel2("monomorphic_eval", [&](int32_t e, int32_t p) { res.monomorphic_evals.emplace(e, p); });
    read_rel3("monomorphic_branch", [&](int32_t br, int32_t idx, int32_t p) {
        if (idx == 1) res.monomorphic_branch_then.emplace(br, p);
        else if (idx == 2) res.monomorphic_branch_else.emplace(br, p);
    });

    res.stats.static_frames = res.static_frames.size();
    res.stats.monomorphic_blocks = res.monomorphic_blocks.size();
    res.stats.monomorphic_evals = res.monomorphic_evals.size();
    return res;
#endif
}

AnalysisResult analyze_ast(const Ast::ExprPtr& root) {
    Opt::ConstPropOptions opts;
    opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
    return analyze_ast(root, Opt::analyze_ast(root, opts));
}

} // namespace reverSilly::Lang::Analysis
