#include "AstPrinter.h"
#include "AstKey.h"
#include "../utility/Overloaded.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Ast {

namespace {

template <typename E, size_t N>
const char* enum_name(E v, const char* const (&tbl)[N]) {
    auto i = static_cast<size_t>(v);
    return i < N ? tbl[i] : "unknown";
}

constexpr const char* kBuiltins[] = {
    "this", "caller", "in", "evaluate", "block", "new", "destroy", "coro_root_frame",
    "allocate", "allocate_val", "touch", "bind", "drop", "deref", "write",
    "field", "shape", "branch", "break", "resume", "move", "proto",
};
constexpr const char* kIntBin[] = {
    "add", "sub", "mul", "sdiv", "udiv", "srem", "urem",
    "bit_and", "bit_or", "bit_xor", "shl", "ashr", "lshr",
};
constexpr const char* kIntUnary[] = {"bit_not"};
constexpr const char* kFloatBin[] = {"fadd", "fsub", "fmul", "fdiv"};
constexpr const char* kCast[] = {
    "sext", "zext", "trunc", "fpext", "fptrunc", "sitofp", "uitofp", "fptosi", "fptoui",
};
constexpr const char* kCmp[] = {"eq_bytes", "slt", "ult", "sle", "ule", "feq", "flt", "fle"};
constexpr const char* kRtIntr[] = {
    "field_map.empty", "field_map.is_empty", "field_map.count", "field_map.get",
    "field_map.at", "field_map.insert", "shapes.intern_shape",
    "symbols.byte_len", "symbols.byte_at", "symbols.to_bytes", "symbols.intern_bytes",
    "bytes.at", "bytes.slice", "bytes.concat",
    "cli.count", "cli.at",
};

std::string quote_str(std::string_view s) {
    std::string out = "\"";
    out.reserve(s.size() + 2);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20 && c <= 0x7e) out.push_back(static_cast<char>(c));
        else { char b[8]; std::snprintf(b, sizeof(b), "\\x%02x", c); out += b; }
    }
    return out + '"';
}

std::string fmt_ident(std::string_view s) {
    bool simple = !s.empty();
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '$')) { simple = false; break; }
    }
    return simple ? std::string(s) : quote_str(s);
}

bool is_printable(const std::vector<uint8_t>& bs) {
    if (bs.empty()) return false;
    for (uint8_t b : bs) {
        if (!((b >= 0x20 && b <= 0x7e) || b == '\n' || b == '\r' || b == '\t')) return false;
    }
    return true;
}

bool is_atomic_value(const AstValue& av) {
    if (std::holds_alternative<SymbolVal>(av.data)) return true;
    const auto* rb = std::get_if<RawBytes>(&av.data);
    if (!rb) return false;
    const size_t n = rb->bytes.size();
    return (n == 0 && rb->align == 1) ||
           ((n == 1 || n == 2 || n == 4 || n == 8) && rb->align == n) ||
           (rb->align == 1 && n <= 24 && is_printable(rb->bytes));
}

template <typename T>
T read_le(const std::vector<uint8_t>& b) { T v{}; std::memcpy(&v, b.data(), sizeof(T)); return v; }

std::string fmt_raw(const RawBytes& rb) {
    const size_t n = rb.bytes.size();
    if (n == 0 && rb.align == 1) return "unit";
    if (n == 1 && rb.align == 1) { char b[16]; std::snprintf(b, sizeof(b), "raw1(0x%02x)", rb.bytes[0]); return b; }
    if (n == 2 && rb.align == 2) return "raw2(" + std::to_string(read_le<uint16_t>(rb.bytes)) + ")";
    if (n == 4 && rb.align == 4) return "raw4(" + std::to_string(read_le<uint32_t>(rb.bytes)) + ")";
    if (n == 8 && rb.align == 8) return "raw8(" + std::to_string(read_le<uint64_t>(rb.bytes)) + ")";
    if (rb.align == 1 && n <= 128 && is_printable(rb.bytes)) {
        return "bytes(" + quote_str({reinterpret_cast<const char*>(rb.bytes.data()), n}) + ")";
    }
    std::ostringstream oss;
    oss << "bytes(len=" << n << ", align=" << rb.align;
    for (size_t i = 0; i < (n < 32 ? n : 32); ++i) {
        char b[8]; std::snprintf(b, sizeof(b), "%s%02x", i == 0 ? ", " : " ", rb.bytes[i]);
        oss << b;
    }
    if (n > 32) oss << " ... +" << (n - 32) << "B";
    return oss.str() + ")";
}

std::string fmt_shape(const AstShape& s) {
    std::ostringstream oss;
    oss << "shape(" << s.size << ", " << s.align << ')';
    if (!s.fields.empty()) {
        oss << " { ";
        for (size_t i = 0; i < s.fields.size(); ++i) {
            const auto& f = s.fields[i];
            if (i) oss << ", ";
            oss << fmt_ident(f.name) << '@' << f.offset << (f.mutability ? "[mut]" : "") << ':' << fmt_shape(f.shape);
        }
        oss << " }";
    }
    return oss.str();
}

std::string fmt_intrinsic(const AstIntrinsicSpec& spec) {
    auto fmt_bin = [](const char* nm, uint8_t w, std::string_view lhs, std::string_view rhs) {
        return std::string(nm) + "(w=" + std::to_string(w) + ", lhs=" + fmt_ident(lhs) + ", rhs=" + fmt_ident(rhs) + ")";
    };
    return "intrinsic " + std::visit(Utility::Overloaded{
        [&](const AstIntBinOp& o)   { return fmt_bin(enum_name(o.op, kIntBin), o.width, o.lhs, o.rhs); },
        [&](const AstFloatBinOp& o) { return fmt_bin(enum_name(o.op, kFloatBin), o.width, o.lhs, o.rhs); },
        [&](const AstCmpOp& o)      { return fmt_bin(enum_name(o.op, kCmp), o.width, o.lhs, o.rhs); },
        [](const AstIntUnaryOp& o) {
            return std::string(enum_name(o.op, kIntUnary)) + "(w=" + std::to_string(o.width) +
                   ", src=" + fmt_ident(o.src) + ")";
        },
        [](const AstCastOp& o) {
            return std::string(enum_name(o.op, kCast)) + "(from=" + std::to_string(o.from_width) +
                   ", to=" + std::to_string(o.to_width) + ", src=" + fmt_ident(o.src) + ")";
        },
        [](const AstRuntimeOp& o) { return std::string(enum_name(o.op, kRtIntr)); },
    }, spec);
}

class DagPrinter {
public:
    explicit DagPrinter(const AstPrintOptions& opts) : opts_(opts) {}

    std::string run(const ExprPtr& root) {
        if (!root) return "! Core AST (null)\n<null>\n";
        count_expr(root);

        for (int32_t vid : val_order_) {
            const AstValue* av = val_ptr_.at(vid);
            if (av && !is_atomic_value(*av) && val_refs_[vid] >= 2) {
                uint32_t label = opts_.value_id_fn ? static_cast<uint32_t>(vid) : static_cast<uint32_t>(pooled_.size());
                pool_id_.emplace(vid, label);
                pooled_.push_back(vid);
            }
        }

        std::ostringstream out;
        out << "! Core AST (unique_exprs=" << unique_exprs_.size()
            << ", unique_values=" << val_order_.size()
            << ", pooled_values=" << pooled_.size() << ")\n";

        if (!pooled_.empty()) {
            out << "\n! --- Values ---\n";
            for (int32_t vid : pooled_) {
                const uint32_t label = pool_id_.at(vid);
                std::ostringstream body;
                write_value_body(body, *val_ptr_.at(vid), 0);
                std::string s = body.str();
                out << "@v" << label << " = ! ref=" << val_refs_[vid] << " ! " << s;
                if (s.find('\n') != std::string::npos) out << " ! end @v" << label << " !";
                out << '\n';
            }
        }

        out << "\n! --- Root ---\n";
        write_expr(out, root, 0, false);
        return out.str() + "\n";
    }

private:
    std::optional<int32_t> lookup_val_id(const AstValue& av, bool create) {
        if (opts_.value_id_fn) return opts_.value_id_fn(av);
        std::string key = ast_value_key(
            av, fmt_shape,
            [](const ExprPtr& p) -> uintptr_t { return reinterpret_cast<uintptr_t>(p.get()); },
            [&](const AstValue& child) -> uint64_t {
                return static_cast<uint64_t>(lookup_val_id(child, create).value_or(0));
            });
        if (create) {
            auto [it, ins] = local_val_ids_.emplace(std::move(key), next_local_id_);
            if (ins) ++next_local_id_;
            return it->second;
        }
        auto it = local_val_ids_.find(key);
        return it != local_val_ids_.end() ? std::optional(it->second) : std::nullopt;
    }

    void count_value(const AstValue& av) {
        const int32_t vid = lookup_val_id(av, true).value_or(0);
        if (vid <= 0) return;
        if (++val_refs_[vid] > 1) return;
        val_ptr_.emplace(vid, &av);
        if (const auto* pv = std::get_if<AstProtoVal>(&av.data)) count_expr(pv->ast);
        else if (const auto* sv = std::get_if<StructVal>(&av.data)) {
            for (const auto& f : sv->fields) count_value(f.value);
        }
        val_order_.push_back(vid);
    }

    void count_expr(const ExprPtr& e) {
        if (!e) return;
        unique_exprs_.insert(e.get());
        std::visit(Utility::Overloaded{
            [&](const ValueExpr& n) { count_value(n.value); },
            [&](const BuiltinExpr& n) { for (const auto& a : n.args) count_expr(a); },
            [&](const SequenceExpr& n) { for (const auto& x : n.items) count_expr(x); },
        }, e->node);
    }

    static void pad(std::ostringstream& out, int n) { for (int i = 0; i < n; ++i) out.put(' '); }

    void write_value_ref(std::ostringstream& out, const AstValue& av, int indent) {
        if (auto vid = lookup_val_id(av, false)) {
            if (auto it = pool_id_.find(*vid); it != pool_id_.end()) {
                out << "@v" << it->second;
                return;
            }
        }
        write_value_body(out, av, indent);
    }

    void write_value_body(std::ostringstream& out, const AstValue& av, int indent) {
        std::visit(Utility::Overloaded{
            [&](const RawBytes& v) { out << fmt_raw(v); },
            [&](const SymbolVal& v) { out << "sym(" << fmt_ident(v.name) << ')'; },
            [&](const ShapeVal& v) { out << fmt_shape(v.shape); },
            [&](const IntrinsicVal& v) { out << fmt_intrinsic(v.spec); },
            [&](const FfiExternVal& v) {
                out << "ffi_extern(lib=" << quote_str(v.lib_name) << ", sym=" << quote_str(v.symbol_name)
                    << ", cc=" << quote_str(v.cc) << ", args=" << fmt_shape(v.args)
                    << ", ret=" << fmt_shape(v.ret) << ')';
            },
            [&](const FfiBindPtrVal& v) {
                out << "ffi_bind_ptr(slot=" << fmt_ident(v.fn_slot) << ", cc=" << quote_str(v.cc)
                    << ", args=" << fmt_shape(v.args) << ", ret=" << fmt_shape(v.ret) << ')';
            },
            [&](const AstProtoVal& v) {
                bool multi = v.ast && std::holds_alternative<SequenceExpr>(v.ast->node) &&
                             std::get<SequenceExpr>(v.ast->node).items.size() > 1;
                if (multi) {
                    out << "proto {\n";
                    write_expr(out, v.ast, indent + 2, false);
                    out << '\n'; pad(out, indent); out << '}';
                } else {
                    out << "proto { "; write_expr(out, v.ast, indent, true); out << " }";
                }
            },
            [&](const StructVal& v) {
                out << "struct(size=" << v.size << ", align=" << v.align << ')';
                if (v.fields.empty()) { out << " {}"; return; }
                bool multi = v.fields.size() > 3;
                out << (multi ? " {\n" : " { ");
                for (size_t i = 0; i < v.fields.size(); ++i) {
                    const auto& f = v.fields[i];
                    if (multi) pad(out, indent + 2);
                    else if (i) out << ", ";
                    out << fmt_ident(f.name) << '@' << f.offset << (f.mutability ? "[mut]" : "")
                        << (multi ? " = " : "=");
                    write_value_ref(out, f.value, multi ? indent + 2 : indent);
                    if (multi) out << (i + 1 < v.fields.size() ? ",\n" : "\n");
                }
                if (multi) pad(out, indent);
                out << (multi ? "}" : " }");
            },
        }, av.data);
    }

    void write_expr(std::ostringstream& out, const ExprPtr& e, int indent, bool in_arg) {
        if (!e) { if (!in_arg) pad(out, indent); out << "<null>"; return; }
        std::visit(Utility::Overloaded{
            [&](const ValueExpr& n) { if (!in_arg) pad(out, indent); write_value_ref(out, n.value, indent); },
            [&](const BuiltinExpr& n) {
                if (!in_arg) pad(out, indent);
                out << '#' << enum_name(n.kind, kBuiltins);
                if (n.args.empty()) return;
                std::vector<std::string> rendered;
                rendered.reserve(n.args.size());
                bool multi = false;
                for (const auto& a : n.args) {
                    std::ostringstream ss;
                    write_expr(ss, a, indent, true);
                    std::string s = ss.str();
                    if (s.find('\n') != std::string::npos) multi = true;
                    rendered.push_back(std::move(s));
                }
                if (!multi) {
                    out << '(';
                    for (size_t i = 0; i < rendered.size(); ++i) out << (i ? ", " : "") << rendered[i];
                    out << ')';
                } else {
                    out << "(\n";
                    for (size_t i = 0; i < rendered.size(); ++i) {
                        pad(out, indent + 2);
                        for (char c : rendered[i]) {
                            out.put(c);
                            if (c == '\n') out << "  ";
                        }
                        out << (i + 1 < rendered.size() ? ",\n" : "\n");
                    }
                    pad(out, indent); out << ')';
                }
            },
            [&](const SequenceExpr& n) {
                if (n.items.empty()) { if (!in_arg) pad(out, indent); out << "()"; return; }
                if (n.items.size() == 1) { write_expr(out, n.items[0], indent, in_arg); return; }
                int item_indent = in_arg ? indent + 2 : indent;
                if (in_arg) out << "(\n";
                for (size_t i = 0; i < n.items.size(); ++i) {
                    write_expr(out, n.items[i], item_indent, false);
                    if (i + 1 < n.items.size()) out << " ;\n";
                }
                if (in_arg) { out << '\n'; pad(out, indent); out << ')'; }
            },
        }, e->node);
        if (opts_.annotate_expr) {
            if (std::string note = opts_.annotate_expr(e.get()); !note.empty()) {
                out << " /* " << note << " */";
            }
        }
    }

    const AstPrintOptions& opts_;
    std::unordered_set<const Expr*> unique_exprs_;
    std::unordered_map<std::string, int32_t> local_val_ids_;
    int32_t next_local_id_ = 1;
    std::unordered_map<int32_t, const AstValue*> val_ptr_;
    std::unordered_map<int32_t, uint32_t> val_refs_;
    std::vector<int32_t> val_order_;
    std::unordered_map<int32_t, uint32_t> pool_id_;
    std::vector<int32_t> pooled_;
};

} // namespace

std::string to_text(const ExprPtr& root, const AstPrintOptions& opts) {
    return DagPrinter(opts).run(root);
}

} // namespace reverSilly::Lang::Ast
