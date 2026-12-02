#include "StaticAnalysis.h"

#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#if defined(LANG_HAS_SOUFFLE)
#include <memory>
#include <souffle/SouffleInterface.h>
#endif

namespace reverSilly::Lang::Analysis {

namespace {

template <class... Ts>
struct Overloaded : Ts... { using Ts::operator()...; };

int32_t raw_width_shape(uint8_t width) {
    switch (width) {
        case 1: return SH_RAW1;
        case 2: return SH_RAW2;
        case 4: return SH_RAW4;
        case 8: return SH_RAW8;
        default: return 0;
    }
}

class FactExtractor {
public:
    ExtractedFacts run(const Ast::ExprPtr& root) {
        out_.proto_val_by_id.push_back(nullptr); // proto 0 = root entry
        out_.expr_by_id.push_back(nullptr);      // expr 0 unused (0 reserved for root FrameId)
        if (!root) return std::move(out_);

        out_.is_ast_proto.push_back(0);
        int32_t root_e = visit_expr(root, 0);
        out_.proto_root.emplace_back(0, root_e);
        // Emit shape_field(sh, field_sym, field_sh) for every interned shape (including built-ins SH_POINTER, etc.).
        for (size_t sid = 1; sid < out_.shapes.all().size(); ++sid) {
            const auto fields = out_.shapes.all()[sid].fields;
            for (const auto& f : fields) {
                int32_t fsh = out_.shapes.intern(f.shape);
                out_.shape_field.emplace_back(static_cast<int32_t>(sid), intern_sym(f.name), fsh);
            }
        }
        return std::move(out_);
    }

private:
    int32_t intern_sym(std::string_view name) {
        return static_cast<int32_t>(out_.symbols.intern(name));
    }

    int32_t intern_shape(const Ast::AstShape& s) {
        return out_.shapes.intern(s);
    }

    int32_t intern_struct_shape(const Ast::StructVal& st,
                                const std::vector<int32_t>& child_vids) {
        Ast::AstShape shape;
        shape.size = st.size;
        shape.align = st.align;
        shape.fields.reserve(st.fields.size());
        for (size_t i = 0; i < st.fields.size(); ++i) {
            const auto& f = st.fields[i];
            const Ast::AstShape* child_layout = out_.shapes.layout(val_shape_by_vid_.at(child_vids[i]));
            shape.fields.push_back(Ast::AstField{
                f.name,
                f.offset,
                child_layout ? *child_layout : Ast::AstShape{},
                f.mutability,
            });
        }
        return out_.shapes.intern(shape);
    }

    int32_t intern_value(const Ast::AstValue& av) {
        std::string key = value_key(av);
        if (auto it = val_ids_.find(key); it != val_ids_.end()) {
            return it->second;
        }
        const int32_t vid = next_val_id_++;
        val_ids_.emplace(std::move(key), vid);

        int32_t tshape = std::visit(Overloaded{
            [&](const Ast::RawBytes& rb) -> int32_t {
                if (rb.bytes.size() == 1) {
                    out_.val_raw1.emplace_back(vid, rb.bytes[0] ? 1 : 0);
                }
                return intern_shape(Ast::AstShape{rb.bytes.size(), rb.align, {}});
            },
            [&](const Ast::SymbolVal& sv) -> int32_t {
                out_.val_sym.emplace_back(vid, intern_sym(sv.name));
                return SH_SYMBOL;
            },
            [&](const Ast::ShapeVal& sv) -> int32_t {
                out_.val_shape.emplace_back(vid, intern_shape(sv.shape));
                return SH_POINTER;
            },
            [&](const Ast::AstProtoVal& pv) -> int32_t {
                int32_t pid = static_cast<int32_t>(out_.proto_val_by_id.size());
                out_.proto_val_by_id.push_back(&av);
                out_.val_proto.emplace_back(vid, pid);
                out_.is_ast_proto.push_back(pid);
                if (pv.ast) {
                    int32_t r = visit_expr(pv.ast, pid);
                    out_.proto_root.emplace_back(pid, r);
                }
                return SH_PROTOTYPE;
            },
            [&](const Ast::IntrinsicVal& iv) -> int32_t {
                int32_t pid = static_cast<int32_t>(out_.proto_val_by_id.size());
                out_.proto_val_by_id.push_back(&av);
                out_.val_proto.emplace_back(vid, pid);
                emit_intrinsic_meta(pid, iv.spec);
                return SH_PROTOTYPE;
            },
            [&](const Ast::FfiExternVal& fv) -> int32_t {
                int32_t pid = static_cast<int32_t>(out_.proto_val_by_id.size());
                out_.proto_val_by_id.push_back(&av);
                out_.val_proto.emplace_back(vid, pid);
                out_.proto_return_shape.emplace_back(pid, intern_shape(fv.ret));
                out_.proto_may_escape_this.push_back(pid);
                return SH_PROTOTYPE;
            },
            [&](const Ast::FfiBindPtrVal&) -> int32_t {
                int32_t pid = static_cast<int32_t>(out_.proto_val_by_id.size());
                out_.proto_val_by_id.push_back(&av);
                out_.val_proto.emplace_back(vid, pid);
                out_.proto_return_shape.emplace_back(pid, SH_PROTOTYPE);
                out_.proto_may_escape_this.push_back(pid);
                return SH_PROTOTYPE;
            },
            [&](const Ast::StructVal& st) -> int32_t {
                std::vector<int32_t> child_vids;
                child_vids.reserve(st.fields.size());
                for (const auto& f : st.fields) {
                    int32_t child_v = intern_value(f.value);
                    child_vids.push_back(child_v);
                    out_.struct_field.emplace_back(vid, intern_sym(f.name), child_v);
                }
                return intern_struct_shape(st, child_vids);
            },
        }, av.data);

        val_shape_by_vid_.emplace(vid, tshape);
        out_.val_type_shape.emplace_back(vid, tshape);
        return vid;
    }

    void emit_intrinsic_meta(int32_t pid, const Ast::AstIntrinsicSpec& spec) {
        std::visit(Overloaded{
            [&](const Ast::AstIntBinOp& o) {
                if (int32_t sh = raw_width_shape(o.width)) out_.proto_return_shape.emplace_back(pid, sh);
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.lhs));
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.rhs));
            },
            [&](const Ast::AstIntUnaryOp& o) {
                if (int32_t sh = raw_width_shape(o.width)) out_.proto_return_shape.emplace_back(pid, sh);
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.src));
            },
            [&](const Ast::AstFloatBinOp& o) {
                if (int32_t sh = raw_width_shape(o.width)) out_.proto_return_shape.emplace_back(pid, sh);
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.lhs));
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.rhs));
            },
            [&](const Ast::AstCastOp& o) {
                if (int32_t sh = raw_width_shape(o.to_width)) out_.proto_return_shape.emplace_back(pid, sh);
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.src));
            },
            [&](const Ast::AstCmpOp& o) {
                out_.proto_return_shape.emplace_back(pid, SH_RAW1);
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.lhs));
                out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(o.rhs));
            },
            [&](const Ast::AstRuntimeOp& o) {
                using K = Ast::RuntimeIntrinsicKind;
                switch (o.op) {
                    case K::FieldMapIsEmpty: out_.proto_return_shape.emplace_back(pid, SH_RAW1); break;
                    case K::FieldMapCount:
                    case K::SymbolByteLen:   out_.proto_return_shape.emplace_back(pid, SH_RAW8); break;
                    case K::SymbolByteAt:
                    case K::BytesAt:         out_.proto_return_shape.emplace_back(pid, SH_RAW1); break;
                    case K::FieldMapGet:
                    case K::FieldMapPtrShape:
                    case K::InternShape:     out_.proto_return_shape.emplace_back(pid, SH_POINTER); break;
                    case K::SymbolInternBytes: out_.proto_return_shape.emplace_back(pid, SH_SYMBOL); break;
                    default: break;
                }
                out_.proto_may_escape_this.push_back(pid);
            },
        }, spec);
    }

    std::string value_key(const Ast::AstValue& av) {
        return Ast::ast_value_key(
            av,
            out_.symbols,
            out_.shapes,
            [](const Ast::ExprPtr& ast) -> uint64_t {
                return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ast.get()));
            },
            [this](const Ast::AstValue& child) -> uint64_t {
                return static_cast<uint64_t>(intern_value(child));
            });
    }

    int32_t visit_expr(const Ast::ExprPtr& expr, int32_t owner_proto) {
        if (!expr) return -1;
        auto [it, is_new] = out_.id_by_expr.emplace(expr.get(), static_cast<int32_t>(out_.expr_by_id.size()));
        const int32_t eid = it->second;
        if (is_new) {
            out_.expr_by_id.push_back(expr.get());
        }
        uint64_t own_key = (static_cast<uint64_t>(static_cast<uint32_t>(eid)) << 32) |
                           static_cast<uint32_t>(owner_proto);
        if (!seen_in_proto_.insert(own_key).second) {
            return eid;
        }
        out_.in_proto.emplace_back(eid, owner_proto);

        if (!is_new) {
            // Structural children already emitted, only propagate ownership into owner_proto.
            std::visit(Overloaded{
                [](const Ast::ValueExpr&) {},
                [&](const Ast::BuiltinExpr& b) {
                    for (const auto& a : b.args) visit_expr(a, owner_proto);
                },
                [&](const Ast::SequenceExpr& s) {
                    for (const auto& x : s.items) visit_expr(x, owner_proto);
                },
            }, expr->node);
            return eid;
        }

        std::visit(Overloaded{
            [&](const Ast::ValueExpr& v) {
                int32_t vid = intern_value(v.value);
                out_.expr_const_val.emplace_back(eid, vid);
            },
            [&](const Ast::BuiltinExpr& b) {
                out_.expr_builtin.emplace_back(eid, static_cast<int32_t>(b.kind));
                out_.expr_arg_count.emplace_back(eid, static_cast<int32_t>(b.args.size()));
                if (b.kind == Ast::BuiltinKind::Block) ++out_.total_block_sites;
                if (b.kind == Ast::BuiltinKind::Evaluate) ++out_.total_eval_sites;
                for (size_t i = 0; i < b.args.size(); ++i) {
                    int32_t aid = visit_expr(b.args[i], owner_proto);
                    out_.expr_arg.emplace_back(eid, static_cast<int32_t>(i), aid);
                }
            },
            [&](const Ast::SequenceExpr& s) {
                out_.expr_seq_len.emplace_back(eid, static_cast<int32_t>(s.items.size()));
                int32_t last_id = -1;
                for (size_t i = 0; i < s.items.size(); ++i) {
                    last_id = visit_expr(s.items[i], owner_proto);
                    out_.expr_seq_item.emplace_back(eid, static_cast<int32_t>(i), last_id);
                }
                if (last_id >= 0) {
                    out_.expr_seq_last.emplace_back(eid, last_id);
                }
            },
        }, expr->node);
        return eid;
    }

    ExtractedFacts out_;
    int32_t next_val_id_ = 1;
    std::unordered_map<std::string, int32_t> val_ids_;
    std::unordered_map<int32_t, int32_t> val_shape_by_vid_;
    std::unordered_set<uint64_t> seen_in_proto_;
};

} // namespace

bool static_analysis_available() noexcept {
#if defined(LANG_HAS_SOUFFLE)
    return true;
#else
    return false;
#endif
}

ExtractedFacts extract_facts(const Ast::ExprPtr& root) {
    return FactExtractor().run(root);
}

bool AnalysisResult::is_static_frame(const Ast::Expr* block_expr) const {
    auto it = id_by_expr.find(block_expr);
    return it != id_by_expr.end() && static_frames.contains(it->second);
}

bool AnalysisResult::frame_always_breaks_by_id(int32_t frame_id) const {
    return frame_always_breaks.contains(frame_id);
}

const AnalysisResult::StaticFallthroughPlan* AnalysisResult::frame_fallthrough_plan(int32_t frame_id) const {
    auto it = frame_fallthrough_plans.find(frame_id);
    return (it != frame_fallthrough_plans.end() && it->second.valid) ? &it->second : nullptr;
}

std::optional<int32_t> AnalysisResult::monomorphic_eval_proto(const Ast::Expr* eval_expr) const {
    auto it = id_by_expr.find(eval_expr);
    if (it == id_by_expr.end()) return std::nullopt;
    auto mit = monomorphic_evals.find(it->second);
    return (mit != monomorphic_evals.end()) ? std::optional<int32_t>(mit->second) : std::nullopt;
}

std::optional<int32_t> AnalysisResult::monomorphic_block_proto(const Ast::Expr* block_expr) const {
    auto it = id_by_expr.find(block_expr);
    if (it == id_by_expr.end()) return std::nullopt;
    auto mit = monomorphic_blocks.find(it->second);
    return (mit != monomorphic_blocks.end()) ? std::optional<int32_t>(mit->second) : std::nullopt;
}

std::optional<int32_t> AnalysisResult::monomorphic_branch_proto(const Ast::Expr* branch_expr, int32_t branch_idx) const {
    auto it = id_by_expr.find(branch_expr);
    if (it == id_by_expr.end()) return std::nullopt;
    const auto& tbl = (branch_idx == 1) ? monomorphic_branch_then : monomorphic_branch_else;
    if (branch_idx != 1 && branch_idx != 2) return std::nullopt;
    auto mit = tbl.find(it->second);
    return (mit != tbl.end()) ? std::optional<int32_t>(mit->second) : std::nullopt;
}

std::optional<std::string_view> AnalysisResult::expr_const_symbol(const Ast::Expr* expr) const {
    auto it = id_by_expr.find(expr);
    if (it == id_by_expr.end()) return std::nullopt;
    auto sit = expr_const_syms.find(it->second);
    if (sit == expr_const_syms.end()) return std::nullopt;
    const int32_t sid = sit->second;
    if (sid <= 0 || static_cast<size_t>(sid) > symbols.size()) return std::nullopt;
    return symbols.name(static_cast<Utility::SymbolId>(sid));
}

std::optional<int32_t> AnalysisResult::expr_static_shape(const Ast::Expr* expr) const {
    auto it = id_by_expr.find(expr);
    if (it == id_by_expr.end()) return std::nullopt;
    auto sit = expr_static_shapes.find(it->second);
    return (sit != expr_static_shapes.end()) ? std::optional<int32_t>(sit->second) : std::nullopt;
}

std::optional<int32_t> AnalysisResult::expr_const_shape_val(const Ast::Expr* expr) const {
    auto it = id_by_expr.find(expr);
    if (it == id_by_expr.end()) return std::nullopt;
    auto sit = expr_const_shape_vals.find(it->second);
    return (sit != expr_const_shape_vals.end()) ? std::optional<int32_t>(sit->second) : std::nullopt;
}

std::optional<int32_t> AnalysisResult::expr_static_frame(const Ast::Expr* expr) const {
    auto it = id_by_expr.find(expr);
    if (it == id_by_expr.end()) return std::nullopt;
    auto fit = expr_static_frames.find(it->second);
    return (fit != expr_static_frames.end()) ? std::optional<int32_t>(fit->second) : std::nullopt;
}

std::optional<std::pair<int32_t, int32_t>> AnalysisResult::expr_static_slot(const Ast::Expr* expr) const {
    auto it = id_by_expr.find(expr);
    if (it == id_by_expr.end()) return std::nullopt;
    auto sit = expr_static_slots.find(it->second);
    return (sit != expr_static_slots.end()) ? std::optional<std::pair<int32_t, int32_t>>(sit->second) : std::nullopt;
}

const Ast::AstShape* AnalysisResult::shape_layout(int32_t shape_id) const noexcept {
    return shapes.layout(shape_id);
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

AnalysisResult analyze_ast(const Ast::ExprPtr& root) {
    AnalysisResult res;
    if (!root) return res;

    ExtractedFacts facts = extract_facts(root);
    res.stats.unique_exprs = facts.expr_by_id.size() > 0 ? facts.expr_by_id.size() - 1 : 0;
    res.stats.unique_values = facts.val_type_shape.size();
    res.stats.unique_shapes = facts.shapes.size();
    res.stats.total_block_sites = facts.total_block_sites;
    res.stats.total_eval_sites = facts.total_eval_sites;
    res.id_by_expr = std::move(facts.id_by_expr);
    res.symbols = std::move(facts.symbols);
    res.shapes = std::move(facts.shapes);
    res.proto_val_by_id = std::move(facts.proto_val_by_id);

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

    auto insert1 = [&](const char* name, const std::vector<int32_t>& rows) {
        auto* r = rel(name);
        for (int32_t a : rows) {
            souffle::tuple t(r);
            t << souffle::RamSigned(a);
            r->insert(t);
        }
    };
    auto insert2 = [&](const char* name, const std::vector<std::pair<int32_t, int32_t>>& rows) {
        auto* r = rel(name);
        for (auto [a, b] : rows) {
            souffle::tuple t(r);
            t << souffle::RamSigned(a) << souffle::RamSigned(b);
            r->insert(t);
        }
    };
    auto insert3 = [&](const char* name, const std::vector<std::tuple<int32_t, int32_t, int32_t>>& rows) {
        auto* r = rel(name);
        for (auto [a, b, c] : rows) {
            souffle::tuple t(r);
            t << souffle::RamSigned(a) << souffle::RamSigned(b) << souffle::RamSigned(c);
            r->insert(t);
        }
    };

    insert2("in_proto", facts.in_proto);
    insert2("proto_root", facts.proto_root);
    insert2("expr_builtin", facts.expr_builtin);
    insert3("expr_arg", facts.expr_arg);
    insert2("expr_seq_last", facts.expr_seq_last);
    insert3("expr_seq_item", facts.expr_seq_item);
    insert2("expr_seq_len", facts.expr_seq_len);
    insert2("expr_arg_count", facts.expr_arg_count);
    insert2("expr_const_val", facts.expr_const_val);
    insert2("val_type_shape", facts.val_type_shape);
    insert2("val_sym", facts.val_sym);
    insert2("val_proto", facts.val_proto);
    insert2("val_shape", facts.val_shape);
    insert2("val_raw1", facts.val_raw1);
    insert3("struct_field", facts.struct_field);
    insert3("shape_field", facts.shape_field);
    insert1("is_ast_proto", facts.is_ast_proto);
    insert2("proto_return_shape", facts.proto_return_shape);
    insert1("proto_may_escape_this", facts.proto_may_escape_this);
    insert2("intrinsic_reads_slot", facts.intrinsic_reads_slot);

    prog->run();

    for (auto& t : *rel("static_frame")) {
        souffle::RamSigned f = 0;
        t >> f;
        res.static_frames.insert(static_cast<int32_t>(f));
    }
    for (auto& t : *rel("monomorphic_eval")) {
        souffle::RamSigned ev = 0, p = 0;
        t >> ev >> p;
        res.monomorphic_evals.emplace(static_cast<int32_t>(ev), static_cast<int32_t>(p));
    }
    for (auto& t : *rel("monomorphic_block")) {
        souffle::RamSigned b = 0, p = 0;
        t >> b >> p;
        res.monomorphic_blocks.emplace(static_cast<int32_t>(b), static_cast<int32_t>(p));
    }
    for (auto& t : *rel("expr_const_sym")) {
        souffle::RamSigned e = 0, s = 0;
        t >> e >> s;
        res.expr_const_syms.emplace(static_cast<int32_t>(e), static_cast<int32_t>(s));
    }
    for (auto& t : *rel("expr_static_shape")) {
        souffle::RamSigned e = 0, sh = 0;
        t >> e >> sh;
        res.expr_static_shapes.emplace(static_cast<int32_t>(e), static_cast<int32_t>(sh));
    }
    for (auto& t : *rel("expr_const_shape_val")) {
        souffle::RamSigned e = 0, sh = 0;
        t >> e >> sh;
        res.expr_const_shape_vals.emplace(static_cast<int32_t>(e), static_cast<int32_t>(sh));
    }
    for (auto& t : *rel("monomorphic_branch")) {
        souffle::RamSigned br = 0, idx = 0, p = 0;
        t >> br >> idx >> p;
        if (idx == 1) {
            res.monomorphic_branch_then.emplace(static_cast<int32_t>(br), static_cast<int32_t>(p));
        } else if (idx == 2) {
            res.monomorphic_branch_else.emplace(static_cast<int32_t>(br), static_cast<int32_t>(p));
        }
    }
    for (auto& t : *rel("expr_static_frame")) {
        souffle::RamSigned e = 0, tf = 0;
        t >> e >> tf;
        res.expr_static_frames.emplace(static_cast<int32_t>(e), static_cast<int32_t>(tf));
    }
    for (auto& t : *rel("expr_static_slot")) {
        souffle::RamSigned e = 0, tf = 0, sym = 0;
        t >> e >> tf >> sym;
        res.expr_static_slots.emplace(
            static_cast<int32_t>(e), std::make_pair(static_cast<int32_t>(tf), static_cast<int32_t>(sym)));
    }
    for (auto& t : *rel("frame_static_slot")) {
        souffle::RamSigned f = 0, s = 0, sh = 0;
        t >> f >> s >> sh;
        res.frame_static_slots[static_cast<int32_t>(f)].emplace_back(
            static_cast<int32_t>(s), static_cast<int32_t>(sh));
    }
    for (auto& t : *rel("frame_always_breaks")) {
        souffle::RamSigned f = 0;
        t >> f;
        res.frame_always_breaks.insert(static_cast<int32_t>(f));
    }
    for (auto& t : *rel("frame_static_parent")) {
        souffle::RamSigned cf = 0, pf = 0;
        t >> cf >> pf;
        res.frame_static_parents.emplace(static_cast<int32_t>(cf), static_cast<int32_t>(pf));
    }
    for (auto& t : *rel("expr_const_raw1")) {
        souffle::RamSigned e = 0, b = 0;
        t >> e >> b;
        res.expr_const_raw1s.emplace(static_cast<int32_t>(e), static_cast<uint8_t>(b ? 1 : 0));
    }

    // Build deterministic fallthrough closure plans for static frames that may fall through.
    // Souffle already proved no #bind/#drop executes conditionally inside #branch and all
    // bind symbols, shapes, and mutabilities are statically determined.
    std::vector<int32_t> invalid_ft_frames;
    for (int32_t fid : res.static_frames) {
        if (res.frame_always_breaks.contains(fid)) continue;
        auto mbit = res.monomorphic_blocks.find(fid);
        if (mbit == res.monomorphic_blocks.end()) {
            invalid_ft_frames.push_back(fid);
            continue;
        }
        const int32_t pid = mbit->second;
        if (pid <= 0 || static_cast<size_t>(pid) >= res.proto_val_by_id.size() || !res.proto_val_by_id[pid]) {
            invalid_ft_frames.push_back(fid);
            continue;
        }
        const auto* ap = std::get_if<Ast::AstProtoVal>(&res.proto_val_by_id[pid]->data);
        if (!ap || !ap->ast) {
            invalid_ft_frames.push_back(fid);
            continue;
        }

        std::unordered_map<int32_t, int32_t> slot_shapes;
        if (auto sit = res.frame_static_slots.find(fid); sit != res.frame_static_slots.end()) {
            for (auto [s, sh] : sit->second) slot_shapes.emplace(s, sh);
        }

        struct LiveBind { int32_t sym_id; int32_t shape_id; uint8_t mut; };
        std::vector<LiveBind> live_binds;
        bool ok = true;
        std::unordered_set<int32_t> visiting_evals;

        auto walk = [&](auto& self, const Ast::Expr* e) -> void {
            if (!e || !ok) return;
            if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
                for (const auto& item : seq->items) self(self, item.get());
                return;
            }
            const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
            if (!b) return;
            using K = Ast::BuiltinKind;
            if (b->kind == K::Block) return; // nested #block manages its own frame
            if (b->kind == K::Branch) {
                // Only cond executes unconditionally; Souffle proved no #bind/#drop inside arms.
                self(self, b->args[0].get());
                return;
            }
            if (b->kind == K::Bind) {
                self(self, b->args[0].get());
                self(self, b->args[1].get());
                auto eit = res.id_by_expr.find(b->args[0].get());
                auto sit = (eit != res.id_by_expr.end()) ? res.expr_const_syms.find(eit->second) : res.expr_const_syms.end();
                if (sit == res.expr_const_syms.end()) { ok = false; return; }
                int32_t sym_id = sit->second;
                auto shit = slot_shapes.find(sym_id);
                if (shit == slot_shapes.end()) { ok = false; return; }
                const auto* alloc_b = std::get_if<Ast::BuiltinExpr>(&b->args[1]->node);
                if (!alloc_b || (alloc_b->kind != K::AllocateVal && alloc_b->kind != K::Allocate)) { ok = false; return; }
                auto meit = res.id_by_expr.find(alloc_b->args[1].get());
                auto mit = (meit != res.id_by_expr.end()) ? res.expr_const_raw1s.find(meit->second) : res.expr_const_raw1s.end();
                if (mit == res.expr_const_raw1s.end()) { ok = false; return; }
                for (const auto& lb : live_binds) {
                    if (lb.sym_id == sym_id) { ok = false; return; } // duplicate bind without drop
                }
                live_binds.push_back(LiveBind{sym_id, shit->second, mit->second});
                return;
            }
            if (b->kind == K::Drop) {
                self(self, b->args[0].get());
                if (auto slot = res.expr_static_slot(b->args[0].get()); slot && slot->first == fid) {
                    std::erase_if(live_binds, [&](const LiveBind& lb) { return lb.sym_id == slot->second; });
                }
                return;
            }
            if (b->kind == K::Evaluate) {
                self(self, b->args[0].get());
                if (auto epid = res.monomorphic_eval_proto(e)) {
                    if (*epid > 0 && static_cast<size_t>(*epid) < res.proto_val_by_id.size() && res.proto_val_by_id[*epid]) {
                        if (const auto* eap = std::get_if<Ast::AstProtoVal>(&res.proto_val_by_id[*epid]->data); eap && eap->ast) {
                            if (visiting_evals.insert(*epid).second) {
                                self(self, eap->ast.get());
                                visiting_evals.erase(*epid);
                            }
                        }
                    }
                }
                return;
            }
            for (const auto& arg : b->args) self(self, arg.get());
        };

        walk(walk, ap->ast.get());
        if (!ok) {
            invalid_ft_frames.push_back(fid);
            continue;
        }

        AnalysisResult::StaticFallthroughPlan plan;
        uint64_t cur_off = 0;
        uint64_t max_align = 1;
        for (const auto& lb : live_binds) {
            const Ast::AstShape* sh = res.shape_layout(lb.shape_id);
            if (!sh) { ok = false; break; }
            const uint64_t f_align = sh->align ? sh->align : 1;
            const uint64_t rem = cur_off % f_align;
            if (rem != 0) cur_off += (f_align - rem);
            plan.fields.push_back(AnalysisResult::StaticFallthroughField{
                lb.sym_id,
                lb.shape_id,
                std::string(res.symbols.name(static_cast<uint32_t>(lb.sym_id))),
                cur_off,
                sh->size,
                f_align,
                lb.mut,
            });
            cur_off += sh->size;
            if (f_align > max_align) max_align = f_align;
        }
        if (!ok) {
            invalid_ft_frames.push_back(fid);
            continue;
        }
        const uint64_t rem = cur_off % max_align;
        if (rem != 0) cur_off += (max_align - rem);
        plan.total_size = cur_off;
        plan.total_align = max_align;
        plan.valid = true;
        res.frame_fallthrough_plans.emplace(fid, std::move(plan));
    }

    // Disqualify any frame with invalid fallthrough plan (and its static ancestors).
    while (!invalid_ft_frames.empty()) {
        int32_t bad = invalid_ft_frames.back();
        invalid_ft_frames.pop_back();
        if (res.static_frames.erase(bad) > 0) {
            if (auto pit = res.frame_static_parents.find(bad); pit != res.frame_static_parents.end()) {
                invalid_ft_frames.push_back(pit->second);
            }
        }
    }

    res.stats.static_frames = res.static_frames.size();
    res.stats.monomorphic_blocks = res.monomorphic_blocks.size();
    res.stats.monomorphic_evals = res.monomorphic_evals.size();
    res.stats.const_sym_exprs = res.expr_const_syms.size();
    res.stats.static_shape_exprs = res.expr_static_shapes.size();
    return res;
#endif
}

} // namespace reverSilly::Lang::Analysis
