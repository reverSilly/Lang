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
        out_.index = Ast::AstIndex::build(root);
        if (!root) return std::move(out_);

        Ast::AstIndex& idx = *out_.index;
        out_.is_ast_proto = idx.ast_proto_ids();

        for (size_t vid_sz = 1; vid_sz <= idx.value_count(); ++vid_sz) {
            const int32_t vid = static_cast<int32_t>(vid_sz);
            const Ast::AstValue* av = idx.value(vid);
            if (!av) continue;
            out_.val_type_shape.emplace_back(vid, idx.value_shape(vid));

            std::visit(Overloaded{
                [&](const Ast::RawBytes& rb) {
                    if (rb.bytes.size() == 1) out_.val_raw1.emplace_back(vid, rb.bytes[0] ? 1 : 0);
                },
                [&](const Ast::SymbolVal& sv) {
                    out_.val_sym.emplace_back(vid, intern_sym(sv.name));
                },
                [&](const Ast::ShapeVal& sv) {
                    out_.val_shape.emplace_back(vid, intern_shape(sv.shape));
                },
                [&](const Ast::AstProtoVal&) {
                    out_.val_proto.emplace_back(vid, vid);
                },
                [&](const Ast::IntrinsicVal& iv) {
                    out_.val_proto.emplace_back(vid, vid);
                    emit_intrinsic_meta(vid, iv.spec);
                },
                [&](const Ast::FfiExternVal& fv) {
                    out_.val_proto.emplace_back(vid, vid);
                    out_.proto_return_shape.emplace_back(vid, intern_shape(fv.ret));
                    out_.proto_may_escape_this.push_back(vid);
                },
                [&](const Ast::FfiBindPtrVal&) {
                    out_.val_proto.emplace_back(vid, vid);
                    out_.proto_return_shape.emplace_back(vid, SH_PROTOTYPE);
                    out_.proto_may_escape_this.push_back(vid);
                },
                [&](const Ast::StructVal& st) {
                    for (const auto& f : st.fields) {
                        out_.struct_field.emplace_back(vid, intern_sym(f.name), idx.value_id(f.value).value_or(0));
                    }
                },
            }, av->data);
        }

        for (int32_t pid : idx.ast_proto_ids()) {
            const Ast::Expr* proot = idx.proto_root(pid);
            if (!proot) continue;
            out_.proto_root.emplace_back(pid, visit_expr(proot, pid));
        }

        for (size_t sid = 1; sid < idx.shapes().all().size(); ++sid) {
            const auto fields = idx.shapes().all()[sid].fields;
            for (const auto& f : fields) {
                out_.shape_field.emplace_back(static_cast<int32_t>(sid), intern_sym(f.name), intern_shape(f.shape));
            }
        }
        return std::move(out_);
    }

private:
    int32_t intern_sym(std::string_view name) {
        return out_.index->intern_sym_index(name);
    }

    int32_t intern_shape(const Ast::AstShape& s) {
        return out_.index->shapes_mut().intern(s);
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
                auto reads = [&](std::string_view slot) {
                    out_.intrinsic_reads_slot.emplace_back(pid, intern_sym(slot));
                };
                switch (o.op) {
                    case K::FieldMapEmpty:
                        break;
                    case K::FieldMapIsEmpty:
                        out_.proto_return_shape.emplace_back(pid, SH_RAW1);
                        reads("map");
                        break;
                    case K::FieldMapCount:
                        out_.proto_return_shape.emplace_back(pid, SH_RAW8);
                        reads("map");
                        break;
                    case K::FieldMapGet:
                        out_.proto_return_shape.emplace_back(pid, SH_POINTER);
                        reads("map"); reads("sym");
                        break;
                    case K::FieldMapAt:
                        reads("map"); reads("index");
                        break;
                    case K::FieldMapInsert:
                        reads("map"); reads("sym"); reads("ptr");
                        break;
                    case K::FieldMapPtrShape:
                        out_.proto_return_shape.emplace_back(pid, SH_POINTER);
                        reads("ptr");
                        break;
                    case K::InternShape:
                        out_.proto_return_shape.emplace_back(pid, SH_POINTER);
                        reads("shape");
                        break;
                    case K::SymbolByteLen:
                        out_.proto_return_shape.emplace_back(pid, SH_RAW8);
                        reads("sym");
                        break;
                    case K::SymbolByteAt:
                        out_.proto_return_shape.emplace_back(pid, SH_RAW1);
                        reads("sym"); reads("index");
                        break;
                    case K::SymbolToBytes:
                        reads("sym");
                        break;
                    case K::SymbolInternBytes:
                        out_.proto_return_shape.emplace_back(pid, SH_SYMBOL);
                        reads("bytes");
                        break;
                    case K::BytesAt:
                        out_.proto_return_shape.emplace_back(pid, SH_RAW1);
                        reads("bytes"); reads("index");
                        break;
                    case K::BytesSlice:
                        reads("bytes"); reads("start"); reads("len");
                        break;
                    case K::BytesConcat:
                        reads("lhs"); reads("rhs");
                        break;
                }
            },
        }, spec);
    }

    int32_t visit_expr(const Ast::Expr* expr, int32_t owner_proto) {
        if (!expr) return -1;
        const int32_t eid = out_.index->expr_id(expr).value_or(-1);
        if (eid <= 0) return -1;

        uint64_t own_key = (static_cast<uint64_t>(static_cast<uint32_t>(eid)) << 32) |
                           static_cast<uint32_t>(owner_proto);
        if (!seen_in_proto_.insert(own_key).second) return eid;
        out_.in_proto.emplace_back(eid, owner_proto);

        if (!emitted_exprs_.insert(eid).second) {
            std::visit(Overloaded{
                [](const Ast::ValueExpr&) {},
                [&](const Ast::BuiltinExpr& b) { for (const auto& a : b.args) visit_expr(a.get(), owner_proto); },
                [&](const Ast::SequenceExpr& s) { for (const auto& x : s.items) visit_expr(x.get(), owner_proto); },
            }, expr->node);
            return eid;
        }

        std::visit(Overloaded{
            [&](const Ast::ValueExpr& v) {
                out_.expr_const_val.emplace_back(eid, out_.index->value_id(v.value).value_or(0));
            },
            [&](const Ast::BuiltinExpr& b) {
                out_.expr_builtin.emplace_back(eid, static_cast<int32_t>(b.kind));
                out_.expr_arg_count.emplace_back(eid, static_cast<int32_t>(b.args.size()));
                if (b.kind == Ast::BuiltinKind::Block) ++out_.total_block_sites;
                if (b.kind == Ast::BuiltinKind::Evaluate) ++out_.total_eval_sites;
                for (size_t i = 0; i < b.args.size(); ++i) {
                    out_.expr_arg.emplace_back(eid, static_cast<int32_t>(i), visit_expr(b.args[i].get(), owner_proto));
                }
            },
            [&](const Ast::SequenceExpr& s) {
                out_.expr_seq_len.emplace_back(eid, static_cast<int32_t>(s.items.size()));
                int32_t last_id = -1;
                for (size_t i = 0; i < s.items.size(); ++i) {
                    last_id = visit_expr(s.items[i].get(), owner_proto);
                    out_.expr_seq_item.emplace_back(eid, static_cast<int32_t>(i), last_id);
                }
                if (last_id >= 0) out_.expr_seq_last.emplace_back(eid, last_id);
            },
        }, expr->node);
        return eid;
    }

    ExtractedFacts out_;
    std::unordered_set<uint64_t> seen_in_proto_;
    std::unordered_set<int32_t> emitted_exprs_;
};

template <typename Map>
std::optional<typename Map::mapped_type> lookup_by_expr(
    const std::shared_ptr<Ast::AstIndex>& index, const Map& tbl, const Ast::Expr* e) {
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

ExtractedFacts extract_facts(const Ast::ExprPtr& root) {
    return FactExtractor().run(root);
}

int32_t AnalysisResult::proto_sret_shape(int32_t frame_id, int32_t proto_id) const noexcept {
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(frame_id)) << 32) |
                         static_cast<uint32_t>(proto_id);
    auto it = proto_sret_shapes.find(key);
    return (it != proto_sret_shapes.end()) ? it->second : 0;
}

int32_t AnalysisResult::frame_break_sret_shape(int32_t frame_id) const noexcept {
    auto it = frame_break_sret_shapes.find(frame_id);
    return (it != frame_break_sret_shapes.end()) ? it->second : 0;
}

bool AnalysisResult::is_static_frame(const Ast::Expr* block_expr) const {
    auto eid = index ? index->expr_id(block_expr) : std::nullopt;
    return eid && static_frames.contains(*eid);
}

bool AnalysisResult::frame_always_breaks_by_id(int32_t frame_id) const {
    return frame_always_breaks.contains(frame_id);
}

const AnalysisResult::StaticFallthroughPlan* AnalysisResult::frame_fallthrough_plan(int32_t frame_id) const {
    auto it = frame_fallthrough_plans.find(frame_id);
    return (it != frame_fallthrough_plans.end() && it->second.valid) ? &it->second : nullptr;
}

std::optional<int32_t> AnalysisResult::frame_eval_shape(int32_t block_expr_id) const {
    auto it = frame_eval_shapes.find(block_expr_id);
    return (it != frame_eval_shapes.end()) ? std::optional<int32_t>(it->second) : std::nullopt;
}

std::span<const AnalysisResult::StaticAnonSlot> AnalysisResult::frame_anon_slots(int32_t frame_id) const {
    auto it = frame_anon_slots_map.find(frame_id);
    if (it == frame_anon_slots_map.end()) return {};
    return it->second;
}

std::optional<int32_t> AnalysisResult::monomorphic_eval_proto(const Ast::Expr* eval_expr) const {
    return lookup_by_expr(index, monomorphic_evals, eval_expr);
}

std::optional<int32_t> AnalysisResult::monomorphic_block_proto(const Ast::Expr* block_expr) const {
    return lookup_by_expr(index, monomorphic_blocks, block_expr);
}

std::optional<int32_t> AnalysisResult::monomorphic_branch_proto(const Ast::Expr* branch_expr, int32_t branch_idx) const {
    if (branch_idx != 1 && branch_idx != 2) return std::nullopt;
    return lookup_by_expr(index, branch_idx == 1 ? monomorphic_branch_then : monomorphic_branch_else, branch_expr);
}

std::optional<std::string_view> AnalysisResult::expr_const_symbol(const Ast::Expr* expr) const {
    auto sid = lookup_by_expr(index, expr_const_syms, expr);
    if (!sid || *sid <= 0 || static_cast<size_t>(*sid) > index->sym_count()) return std::nullopt;
    return index->sym_name(*sid);
}

std::optional<int32_t> AnalysisResult::expr_static_shape(const Ast::Expr* expr) const {
    return lookup_by_expr(index, expr_static_shapes, expr);
}

std::optional<int32_t> AnalysisResult::expr_const_shape_val(const Ast::Expr* expr) const {
    return lookup_by_expr(index, expr_const_shape_vals, expr);
}

std::optional<int32_t> AnalysisResult::expr_static_frame(const Ast::Expr* expr) const {
    return lookup_by_expr(index, expr_static_frames, expr);
}

std::optional<std::pair<int32_t, int32_t>> AnalysisResult::expr_static_slot(const Ast::Expr* expr) const {
    return lookup_by_expr(index, expr_static_slots, expr);
}

const Ast::AstShape* AnalysisResult::shape_layout(int32_t shape_id) const noexcept {
    return index ? index->shapes().layout(shape_id) : nullptr;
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
    res.index = facts.index;
    res.stats.unique_exprs = res.index->expr_count();
    res.stats.unique_values = res.index->value_count();
    res.stats.unique_shapes = res.index->shapes().size();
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
        souffle::RamSigned f = 0; t >> f;
        res.static_frames.insert(static_cast<int32_t>(f));
    }
    for (auto& t : *rel("monomorphic_eval")) {
        souffle::RamSigned ev = 0, p = 0; t >> ev >> p;
        res.monomorphic_evals.emplace(static_cast<int32_t>(ev), static_cast<int32_t>(p));
    }
    for (auto& t : *rel("monomorphic_block")) {
        souffle::RamSigned b = 0, p = 0; t >> b >> p;
        res.monomorphic_blocks.emplace(static_cast<int32_t>(b), static_cast<int32_t>(p));
    }
    for (auto& t : *rel("expr_const_sym")) {
        souffle::RamSigned e = 0, s = 0; t >> e >> s;
        res.expr_const_syms.emplace(static_cast<int32_t>(e), static_cast<int32_t>(s));
    }
    for (auto& t : *rel("expr_static_shape")) {
        souffle::RamSigned e = 0, sh = 0; t >> e >> sh;
        res.expr_static_shapes.emplace(static_cast<int32_t>(e), static_cast<int32_t>(sh));
    }
    for (auto& t : *rel("expr_const_shape_val")) {
        souffle::RamSigned e = 0, sh = 0; t >> e >> sh;
        res.expr_const_shape_vals.emplace(static_cast<int32_t>(e), static_cast<int32_t>(sh));
    }
    for (auto& t : *rel("monomorphic_branch")) {
        souffle::RamSigned br = 0, idx = 0, p = 0; t >> br >> idx >> p;
        if (idx == 1) res.monomorphic_branch_then.emplace(static_cast<int32_t>(br), static_cast<int32_t>(p));
        else if (idx == 2) res.monomorphic_branch_else.emplace(static_cast<int32_t>(br), static_cast<int32_t>(p));
    }
    for (auto& t : *rel("expr_static_frame")) {
        souffle::RamSigned e = 0, tf = 0; t >> e >> tf;
        res.expr_static_frames.emplace(static_cast<int32_t>(e), static_cast<int32_t>(tf));
    }
    for (auto& t : *rel("expr_static_slot")) {
        souffle::RamSigned e = 0, tf = 0, sym = 0; t >> e >> tf >> sym;
        res.expr_static_slots.emplace(
            static_cast<int32_t>(e), std::make_pair(static_cast<int32_t>(tf), static_cast<int32_t>(sym)));
    }
    for (auto& t : *rel("frame_static_slot")) {
        souffle::RamSigned f = 0, s = 0, sh = 0; t >> f >> s >> sh;
        res.frame_static_slots[static_cast<int32_t>(f)].emplace_back(
            static_cast<int32_t>(s), static_cast<int32_t>(sh));
    }
    for (auto& t : *rel("frame_always_breaks")) {
        souffle::RamSigned f = 0; t >> f;
        res.frame_always_breaks.insert(static_cast<int32_t>(f));
    }
    for (auto& t : *rel("frame_static_parent")) {
        souffle::RamSigned cf = 0, pf = 0; t >> cf >> pf;
        res.frame_static_parents.emplace(static_cast<int32_t>(cf), static_cast<int32_t>(pf));
    }
    for (auto& t : *rel("expr_const_raw1")) {
        souffle::RamSigned e = 0, b = 0; t >> e >> b;
        res.expr_const_raw1s.emplace(static_cast<int32_t>(e), static_cast<uint8_t>(b ? 1 : 0));
    }
    for (auto& t : *rel("proto_sret_shape")) {
        souffle::RamSigned f = 0, p = 0, sh = 0; t >> f >> p >> sh;
        const int32_t sh_id = static_cast<int32_t>(sh);
        if (res.shape_layout(sh_id) != nullptr) {
            const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(f)) << 32) |
                                 static_cast<uint32_t>(p);
            res.proto_sret_shapes.emplace(key, sh_id);
        }
    }
    for (auto& t : *rel("frame_break_sret_shape")) {
        souffle::RamSigned f = 0, sh = 0; t >> f >> sh;
        const int32_t sh_id = static_cast<int32_t>(sh);
        if (res.shape_layout(sh_id) != nullptr) {
            res.frame_break_sret_shapes.emplace(static_cast<int32_t>(f), sh_id);
        }
    }

    std::vector<int32_t> all_block_frames;
    for (auto& t : *rel("is_block_frame")) {
        souffle::RamSigned f = 0; t >> f;
        all_block_frames.push_back(static_cast<int32_t>(f));
    }
    std::unordered_map<int32_t, std::unordered_map<int32_t, int32_t>> all_frame_slot_shapes;
    for (auto& t : *rel("frame_slot_unique_shape")) {
        souffle::RamSigned f = 0, s = 0, sh = 0; t >> f >> s >> sh;
        all_frame_slot_shapes[static_cast<int32_t>(f)].emplace(static_cast<int32_t>(s), static_cast<int32_t>(sh));
    }
    std::unordered_set<int32_t> frames_with_break;
    for (auto& t : *rel("frame_has_break")) {
        souffle::RamSigned f = 0; t >> f;
        frames_with_break.insert(static_cast<int32_t>(f));
    }
    std::unordered_map<int32_t, int32_t> frame_break_unique_shapes;
    for (auto& t : *rel("frame_break_unique_shape")) {
        souffle::RamSigned f = 0, sh = 0; t >> f >> sh;
        frame_break_unique_shapes.emplace(static_cast<int32_t>(f), static_cast<int32_t>(sh));
    }
    std::unordered_map<int32_t, std::vector<std::pair<int32_t, int32_t>>> raw_anon_slot_exprs;
    for (auto& t : *rel("frame_anon_slot_expr")) {
        souffle::RamSigned f = 0, e = 0, k = 0; t >> f >> e >> k;
        raw_anon_slot_exprs[static_cast<int32_t>(f)].emplace_back(static_cast<int32_t>(e), static_cast<int32_t>(k));
    }

    // Build deterministic fallthrough closure plans & frame_eval_shapes for ALL block frames (static and dynamic).
    for (int32_t fid : all_block_frames) {
        if (res.frame_always_breaks.contains(fid)) {
            if (auto bit = frame_break_unique_shapes.find(fid); bit != frame_break_unique_shapes.end()) {
                res.frame_eval_shapes.emplace(fid, bit->second);
            }
            continue;
        }
        auto mbit = res.monomorphic_blocks.find(fid);
        const Ast::Expr* body_root = (mbit != res.monomorphic_blocks.end())
            ? res.index->proto_root(mbit->second)
            : nullptr;
        if (!body_root) continue;

        const auto* slot_shapes_ptr = all_frame_slot_shapes.contains(fid)
            ? &all_frame_slot_shapes.at(fid)
            : nullptr;

        struct LiveBind { int32_t sym_id; int32_t shape_id; uint8_t mut; };
        std::vector<LiveBind> live_binds;
        bool ok = true;
        std::unordered_set<int32_t> visiting_evals;

        // Pre-populate live_binds with #block(proto, is_mut, [sym, val, mut]...) initial seeds in order.
        if (const Ast::Expr* blk_expr = res.index->expr(fid)) {
            if (const auto* blk_b = std::get_if<Ast::BuiltinExpr>(&blk_expr->node);
                blk_b && blk_b->kind == Ast::BuiltinKind::Block) {
                for (size_t i = 2; i + 2 < blk_b->args.size(); i += 3) {
                    auto sym_id = lookup_by_expr(res.index, res.expr_const_syms, blk_b->args[i].get());
                    auto mut = lookup_by_expr(res.index, res.expr_const_raw1s, blk_b->args[i + 2].get());
                    if (!sym_id || !mut || !slot_shapes_ptr) { ok = false; break; }
                    auto shit = slot_shapes_ptr->find(*sym_id);
                    if (shit == slot_shapes_ptr->end()) { ok = false; break; }
                    for (const auto& lb : live_binds) {
                        if (lb.sym_id == *sym_id) { ok = false; break; }
                    }
                    if (!ok) break;
                    live_binds.push_back(LiveBind{*sym_id, shit->second, *mut});
                }
            }
        }

        auto walk = [&](auto& self, const Ast::Expr* e) -> void {
            if (!e || !ok) return;
            if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
                for (const auto& item : seq->items) self(self, item.get());
                return;
            }
            const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node);
            if (!b) return;
            using K = Ast::BuiltinKind;
            if (b->kind == K::Block) return;
            if (b->kind == K::Branch) { self(self, b->args[0].get()); return; }
            if (b->kind == K::Bind) {
                self(self, b->args[0].get());
                self(self, b->args[1].get());
                auto sym_id = lookup_by_expr(res.index, res.expr_const_syms, b->args[0].get());
                if (!sym_id || !slot_shapes_ptr) { ok = false; return; }
                auto shit = slot_shapes_ptr->find(*sym_id);
                if (shit == slot_shapes_ptr->end()) { ok = false; return; }
                const auto* rhs_b = std::get_if<Ast::BuiltinExpr>(&b->args[1]->node);
                if (!rhs_b || (rhs_b->kind != K::AllocateVal && rhs_b->kind != K::Allocate && rhs_b->kind != K::Block)) {
                    ok = false;
                    return;
                }
                auto mut = lookup_by_expr(res.index, res.expr_const_raw1s, rhs_b->args[1].get());
                if (!mut) { ok = false; return; }
                for (const auto& lb : live_binds) {
                    if (lb.sym_id == *sym_id) { ok = false; return; }
                }
                live_binds.push_back(LiveBind{*sym_id, shit->second, *mut});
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
                    if (const Ast::Expr* eroot = res.index->proto_root(*epid)) {
                        if (visiting_evals.insert(*epid).second) {
                            self(self, eroot);
                            visiting_evals.erase(*epid);
                        }
                    }
                } else {
                    ok = false;
                }
                return;
            }
            for (const auto& arg : b->args) self(self, arg.get());
        };

        walk(walk, body_root);
        if (!ok) continue;

        AnalysisResult::StaticFallthroughPlan plan;
        Ast::AstShape closed_sh;
        uint64_t cur_off = 0;
        uint64_t max_align = 1;
        for (const auto& lb : live_binds) {
            const Ast::AstShape* sh = res.shape_layout(lb.shape_id);
            if (!sh) { ok = false; break; }
            const uint64_t f_align = sh->align ? sh->align : 1;
            const uint64_t rem = cur_off % f_align;
            if (rem != 0) cur_off += (f_align - rem);
            std::string fname(res.index->sym_name(lb.sym_id));
            plan.fields.push_back(AnalysisResult::StaticFallthroughField{
                lb.sym_id,
                lb.shape_id,
                fname,
                cur_off,
                sh->size,
                f_align,
                lb.mut,
            });
            closed_sh.fields.push_back(Ast::AstField{std::move(fname), cur_off, *sh, lb.mut});
            cur_off += sh->size;
            if (f_align > max_align) max_align = f_align;
        }
        if (!ok) continue;
        const uint64_t rem = cur_off % max_align;
        if (rem != 0) cur_off += (max_align - rem);
        plan.total_size = cur_off;
        plan.total_align = max_align;
        closed_sh.size = cur_off;
        closed_sh.align = max_align;
        plan.closed_shape_id = res.index->shapes_mut().intern(closed_sh);
        plan.valid = true;

        if (!frames_with_break.contains(fid)) {
            res.frame_eval_shapes.emplace(fid, plan.closed_shape_id);
        } else if (auto bit = frame_break_unique_shapes.find(fid);
                   bit != frame_break_unique_shapes.end() && bit->second == plan.closed_shape_id) {
            res.frame_eval_shapes.emplace(fid, plan.closed_shape_id);
        }
        res.frame_fallthrough_plans.emplace(fid, std::move(plan));
    }

    // Validate open-static frames independently (no transitive parent disqualification!):
    // 1. Fallthrough-capable static frames must have a valid StaticFallthroughPlan.
    // 2. Every anonymous slot-producing expr (#block / #allocate / #allocate_val) in a static frame
    //    must have a statically known ShapeId.
    std::vector<int32_t> bad_static_frames;
    for (int32_t fid : res.static_frames) {
        if (!res.frame_always_breaks.contains(fid) && !res.frame_fallthrough_plan(fid)) {
            bad_static_frames.push_back(fid);
            continue;
        }
        auto ait = raw_anon_slot_exprs.find(fid);
        if (ait == raw_anon_slot_exprs.end()) continue;
        std::vector<AnalysisResult::StaticAnonSlot> anon_slots;
        anon_slots.reserve(ait->second.size());
        bool anon_ok = true;
        for (auto [eid, kind_i] : ait->second) {
            const auto kind = static_cast<Ast::BuiltinKind>(kind_i);
            std::optional<int32_t> sh_id;
            if (kind == Ast::BuiltinKind::Block) {
                sh_id = res.frame_eval_shape(eid);
            } else if (const Ast::Expr* ex = res.index->expr(eid)) {
                if (const auto* b = std::get_if<Ast::BuiltinExpr>(&ex->node)) {
                    if (kind == Ast::BuiltinKind::Allocate && !b->args.empty()) {
                        sh_id = res.expr_const_shape_val(b->args[0].get());
                    } else if (kind == Ast::BuiltinKind::AllocateVal && !b->args.empty()) {
                        sh_id = res.expr_static_shape(b->args[0].get());
                    }
                }
            }
            if (!sh_id) {
                anon_ok = false;
                break;
            }
            anon_slots.push_back(AnalysisResult::StaticAnonSlot{eid, *sh_id});
        }
        if (!anon_ok) {
            bad_static_frames.push_back(fid);
            continue;
        }
        std::sort(anon_slots.begin(), anon_slots.end(), [](const auto& a, const auto& b) {
            return a.expr_id < b.expr_id;
        });
        res.frame_anon_slots_map.emplace(fid, std::move(anon_slots));
    }
    for (int32_t bad : bad_static_frames) {
        res.static_frames.erase(bad);
        res.frame_anon_slots_map.erase(bad);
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
