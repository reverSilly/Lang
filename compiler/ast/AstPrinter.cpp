#include "AstPrinter.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Ast {

namespace {

const char* builtin_name(BuiltinKind k) {
    switch (k) {
        case BuiltinKind::This:          return "this";
        case BuiltinKind::Caller:        return "caller";
        case BuiltinKind::In:            return "in";
        case BuiltinKind::Evaluate:      return "evaluate";
        case BuiltinKind::Block:         return "block";
        case BuiltinKind::New:           return "new";
        case BuiltinKind::Destroy:       return "destroy";
        case BuiltinKind::CoroRootFrame: return "coro_root_frame";
        case BuiltinKind::Allocate:      return "allocate";
        case BuiltinKind::AllocateVal:   return "allocate_val";
        case BuiltinKind::Touch:         return "touch";
        case BuiltinKind::Bind:          return "bind";
        case BuiltinKind::Drop:          return "drop";
        case BuiltinKind::Deref:         return "deref";
        case BuiltinKind::Write:         return "write";
        case BuiltinKind::Parent:        return "parent";
        case BuiltinKind::Field:         return "field";
        case BuiltinKind::Shape:         return "shape";
        case BuiltinKind::Branch:        return "branch";
        case BuiltinKind::Break:         return "break";
        case BuiltinKind::Resume:        return "resume";
    }
    return "unknown_builtin";
}

const char* int_bin_name(IntBinKind k) {
    switch (k) {
        case IntBinKind::Add:    return "add";
        case IntBinKind::Sub:    return "sub";
        case IntBinKind::Mul:    return "mul";
        case IntBinKind::SDiv:   return "sdiv";
        case IntBinKind::UDiv:   return "udiv";
        case IntBinKind::SRem:   return "srem";
        case IntBinKind::URem:   return "urem";
        case IntBinKind::BitAnd: return "bit_and";
        case IntBinKind::BitOr:  return "bit_or";
        case IntBinKind::BitXor: return "bit_xor";
        case IntBinKind::Shl:    return "shl";
        case IntBinKind::AShr:   return "ashr";
        case IntBinKind::LShr:   return "lshr";
    }
    return "unknown_int_bin";
}

const char* int_unary_name(IntUnaryKind k) {
    switch (k) {
        case IntUnaryKind::BitNot: return "bit_not";
    }
    return "unknown_int_unary";
}

const char* float_bin_name(FloatBinKind k) {
    switch (k) {
        case FloatBinKind::Add: return "fadd";
        case FloatBinKind::Sub: return "fsub";
        case FloatBinKind::Mul: return "fmul";
        case FloatBinKind::Div: return "fdiv";
    }
    return "unknown_float_bin";
}

const char* cast_name(CastKind k) {
    switch (k) {
        case CastKind::SExt:    return "sext";
        case CastKind::ZExt:    return "zext";
        case CastKind::Trunc:   return "trunc";
        case CastKind::FPExt:   return "fpext";
        case CastKind::FPTrunc: return "fptrunc";
        case CastKind::SIToFP:  return "sitofp";
        case CastKind::UIToFP:  return "uitofp";
        case CastKind::FPToSI:  return "fptosi";
        case CastKind::FPToUI:  return "fptoui";
    }
    return "unknown_cast";
}

const char* cmp_name(CmpKind k) {
    switch (k) {
        case CmpKind::EqBytes: return "eq_bytes";
        case CmpKind::SLt:     return "slt";
        case CmpKind::ULt:     return "ult";
        case CmpKind::SLe:     return "sle";
        case CmpKind::ULe:     return "ule";
        case CmpKind::FEq:     return "feq";
        case CmpKind::FLt:     return "flt";
        case CmpKind::FLe:     return "fle";
    }
    return "unknown_cmp";
}

const char* runtime_intrinsic_name(RuntimeIntrinsicKind k) {
    switch (k) {
        case RuntimeIntrinsicKind::FieldMapEmpty:     return "field_map.empty";
        case RuntimeIntrinsicKind::FieldMapIsEmpty:   return "field_map.is_empty";
        case RuntimeIntrinsicKind::FieldMapCount:     return "field_map.count";
        case RuntimeIntrinsicKind::FieldMapGet:       return "field_map.get";
        case RuntimeIntrinsicKind::FieldMapAt:        return "field_map.at";
        case RuntimeIntrinsicKind::FieldMapInsert:    return "field_map.insert";
        case RuntimeIntrinsicKind::FieldMapPtrShape:  return "field_map.ptr_shape";
        case RuntimeIntrinsicKind::InternShape:       return "shapes.intern_shape";
        case RuntimeIntrinsicKind::SymbolByteLen:     return "symbols.byte_len";
        case RuntimeIntrinsicKind::SymbolByteAt:      return "symbols.byte_at";
        case RuntimeIntrinsicKind::SymbolToBytes:     return "symbols.to_bytes";
        case RuntimeIntrinsicKind::SymbolInternBytes: return "symbols.intern_bytes";
        case RuntimeIntrinsicKind::BytesAt:           return "bytes.at";
        case RuntimeIntrinsicKind::BytesSlice:        return "bytes.slice";
        case RuntimeIntrinsicKind::BytesConcat:       return "bytes.concat";
    }
    return "unknown_runtime_intrinsic";
}

bool is_simple_ident(std::string_view s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '$') continue;
        return false;
    }
    return true;
}

std::string quote_string(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20 && c <= 0x7e) {
                    out.push_back(static_cast<char>(c));
                } else {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\x%02x", c);
                    out += buf;
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string format_ident(std::string_view s) {
    return is_simple_ident(s) ? std::string(s) : quote_string(s);
}

bool is_printable_text(const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return false;
    for (uint8_t b : bytes) {
        if ((b >= 0x20 && b <= 0x7e) || b == '\n' || b == '\r' || b == '\t') continue;
        return false;
    }
    return true;
}

bool is_atomic_raw_bytes(const RawBytes& rb) {
    const size_t n = rb.bytes.size();
    if (n == 0 && rb.align == 1) return true;
    if ((n == 1 && rb.align == 1) || (n == 2 && rb.align == 2) ||
        (n == 4 && rb.align == 4) || (n == 8 && rb.align == 8)) {
        return true;
    }
    return rb.align == 1 && n <= 24 && is_printable_text(rb.bytes);
}

bool is_atomic_value(const AstValue& av) {
    if (std::holds_alternative<SymbolVal>(av.data)) return true;
    if (const auto* rb = std::get_if<RawBytes>(&av.data)) {
        return is_atomic_raw_bytes(*rb);
    }
    return false;
}

std::string format_raw_bytes(const RawBytes& rb) {
    const size_t n = rb.bytes.size();
    if (n == 0 && rb.align == 1) {
        return "unit";
    }
    if (n == 1 && rb.align == 1) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "raw1(0x%02x)", rb.bytes[0]);
        return buf;
    }
    if (n == 2 && rb.align == 2) {
        uint16_t v = 0;
        std::memcpy(&v, rb.bytes.data(), 2);
        return "raw2(" + std::to_string(v) + ")";
    }
    if (n == 4 && rb.align == 4) {
        uint32_t v = 0;
        std::memcpy(&v, rb.bytes.data(), 4);
        return "raw4(" + std::to_string(v) + ")";
    }
    if (n == 8 && rb.align == 8) {
        uint64_t v = 0;
        std::memcpy(&v, rb.bytes.data(), 8);
        return "raw8(" + std::to_string(v) + ")";
    }
    if (rb.align == 1 && n <= 128 && is_printable_text(rb.bytes)) {
        std::string_view sv(reinterpret_cast<const char*>(rb.bytes.data()), n);
        return "bytes(" + quote_string(sv) + ")";
    }
    std::ostringstream oss;
    oss << "bytes(len=" << n << ", align=" << rb.align;
    if (n > 0) {
        oss << ", ";
        const size_t limit = n < 32 ? n : 32;
        for (size_t i = 0; i < limit; ++i) {
            if (i > 0) oss << ' ';
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%02x", rb.bytes[i]);
            oss << buf;
        }
        if (n > limit) {
            oss << " ... +" << (n - limit) << "B";
        }
    }
    oss << ')';
    return oss.str();
}

std::string format_shape(const AstShape& s) {
    std::ostringstream oss;
    oss << "shape(" << s.size << ", " << s.align << ')';
    if (!s.fields.empty()) {
        oss << " { ";
        for (size_t i = 0; i < s.fields.size(); ++i) {
            if (i > 0) oss << ", ";
            const auto& f = s.fields[i];
            oss << format_ident(f.name) << '@' << f.offset;
            if (f.mutability) oss << "[mut]";
            oss << ':' << format_shape(f.shape);
        }
        oss << " }";
    }
    return oss.str();
}

std::string format_intrinsic(const AstIntrinsicSpec& spec) {
    return std::visit(
        [](const auto& op) -> std::string {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, AstIntBinOp>) {
                return std::string("intrinsic ") + int_bin_name(op.op) +
                       "(w=" + std::to_string(op.width) +
                       ", lhs=" + format_ident(op.lhs) +
                       ", rhs=" + format_ident(op.rhs) + ")";
            } else if constexpr (std::is_same_v<T, AstIntUnaryOp>) {
                return std::string("intrinsic ") + int_unary_name(op.op) +
                       "(w=" + std::to_string(op.width) +
                       ", src=" + format_ident(op.src) + ")";
            } else if constexpr (std::is_same_v<T, AstFloatBinOp>) {
                return std::string("intrinsic ") + float_bin_name(op.op) +
                       "(w=" + std::to_string(op.width) +
                       ", lhs=" + format_ident(op.lhs) +
                       ", rhs=" + format_ident(op.rhs) + ")";
            } else if constexpr (std::is_same_v<T, AstCastOp>) {
                return std::string("intrinsic ") + cast_name(op.op) +
                       "(from=" + std::to_string(op.from_width) +
                       ", to=" + std::to_string(op.to_width) +
                       ", src=" + format_ident(op.src) + ")";
            } else if constexpr (std::is_same_v<T, AstCmpOp>) {
                return std::string("intrinsic ") + cmp_name(op.op) +
                       "(w=" + std::to_string(op.width) +
                       ", lhs=" + format_ident(op.lhs) +
                       ", rhs=" + format_ident(op.rhs) + ")";
            } else if constexpr (std::is_same_v<T, AstRuntimeOp>) {
                return std::string("intrinsic ") + runtime_intrinsic_name(op.op);
            }
        },
        spec);
}

class DagPrinter {
public:
    explicit DagPrinter(const AstPrintOptions& opts) : opts_(opts) {}

    std::string run(const ExprPtr& root) {
        if (!root) {
            return "! Core AST (null)\n<null>\n";
        }

        // Phase 1: symmetric DAG pass over all AstValues — count references and record
        // topological (post-order) discovery order. Any unique AstValue traverses its
        // own children once so ref_count reflects actual printed occurrences.
        count_expr(root);

        // Phase 2: assign dense @vN IDs to every non-atomic AstValue with ref_count >= 2.
        for (uint64_t vid : value_post_order_) {
            const AstValue* av = value_by_id_.at(vid);
            if (!is_atomic_value(*av) && value_ref_count_.at(vid) >= 2) {
                uint32_t pid = static_cast<uint32_t>(pooled_values_.size());
                pool_id_by_vid_.emplace(vid, pid);
                pooled_values_.push_back(vid);
            }
        }

        // Phase 3: render header, unified ! --- Values --- pool, and root expression.
        std::ostringstream out;
        out << "! Core AST (unique_exprs=" << unique_expr_ids_.size()
            << ", unique_values=" << value_by_id_.size()
            << ", pooled_values=" << pooled_values_.size() << ")\n";

        if (!pooled_values_.empty()) {
            out << "\n! --- Values ---\n";
            for (size_t i = 0; i < pooled_values_.size(); ++i) {
                uint64_t vid = pooled_values_[i];
                const AstValue* av = value_by_id_.at(vid);
                std::ostringstream body_ss;
                write_value_body(body_ss, *av, /*indent=*/0);
                std::string body_str = body_ss.str();
                out << "@v" << i << " = ! ref=" << value_ref_count_.at(vid) << " ! " << body_str;
                if (body_str.find('\n') != std::string::npos) {
                    out << " ! end @v" << i << " !";
                }
                out << '\n';
            }
        }

        out << "\n! --- Root ---\n";
        write_expr(out, root, /*indent=*/0, /*in_arg=*/false);
        out << '\n';
        return out.str();
    }

private:
    static void append_len_str(std::string& out, std::string_view s) {
        out += std::to_string(s.size());
        out.push_back(':');
        out.append(s.data(), s.size());
        out.push_back(';');
    }

    uint64_t intern_key(const std::string& key) {
        auto [it, inserted] = intern_key_id_.emplace(key, next_struct_id_);
        if (inserted) ++next_struct_id_;
        return it->second;
    }

    uint64_t shape_id(const AstShape& s) {
        std::string key = "SH:" + std::to_string(s.size) + ":" + std::to_string(s.align) + ":" +
                          std::to_string(s.fields.size()) + ":";
        for (const auto& f : s.fields) {
            append_len_str(key, f.name);
            key += std::to_string(f.offset) + ":" + std::to_string(f.mutability) + ":" +
                   std::to_string(shape_id(f.shape)) + ",";
        }
        return intern_key(key);
    }

    static std::string intrinsic_key(const AstIntrinsicSpec& spec) {
        return std::visit(
            [](const auto& op) -> std::string {
                using T = std::decay_t<decltype(op)>;
                std::string k;
                if constexpr (std::is_same_v<T, AstIntBinOp>) {
                    k = "IB:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.lhs);
                    append_len_str(k, op.rhs);
                } else if constexpr (std::is_same_v<T, AstIntUnaryOp>) {
                    k = "IU:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.src);
                } else if constexpr (std::is_same_v<T, AstFloatBinOp>) {
                    k = "FB:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.lhs);
                    append_len_str(k, op.rhs);
                } else if constexpr (std::is_same_v<T, AstCastOp>) {
                    k = "CA:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" +
                        std::to_string(op.from_width) + ":" + std::to_string(op.to_width) + ":";
                    append_len_str(k, op.src);
                } else if constexpr (std::is_same_v<T, AstCmpOp>) {
                    k = "CM:" + std::to_string(static_cast<uint8_t>(op.op)) + ":" + std::to_string(op.width) + ":";
                    append_len_str(k, op.lhs);
                    append_len_str(k, op.rhs);
                } else if constexpr (std::is_same_v<T, AstRuntimeOp>) {
                    k = "RT:" + std::to_string(static_cast<uint8_t>(op.op));
                }
                return k;
            },
            spec);
    }

    uint64_t value_id(const AstValue& av) {
        std::string key = std::visit(
            [&](const auto& v) -> std::string {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, RawBytes>) {
                    std::string k = "RV:" + std::to_string(v.align) + ":" + std::to_string(v.bytes.size()) + ":";
                    k.append(reinterpret_cast<const char*>(v.bytes.data()), v.bytes.size());
                    return k;
                } else if constexpr (std::is_same_v<T, SymbolVal>) {
                    std::string k = "SV:";
                    append_len_str(k, v.name);
                    return k;
                } else if constexpr (std::is_same_v<T, ShapeVal>) {
                    return "SHV:" + std::to_string(shape_id(v.shape));
                } else if constexpr (std::is_same_v<T, AstProtoVal>) {
                    return "PV:" + std::to_string(expr_id(v.ast));
                } else if constexpr (std::is_same_v<T, IntrinsicVal>) {
                    return "IV:" + intrinsic_key(v.spec);
                } else if constexpr (std::is_same_v<T, FfiExternVal>) {
                    std::string k = "FE:";
                    append_len_str(k, v.lib_name);
                    append_len_str(k, v.symbol_name);
                    k += std::to_string(shape_id(v.args)) + ":" + std::to_string(shape_id(v.ret)) + ":";
                    append_len_str(k, v.cc);
                    return k;
                } else if constexpr (std::is_same_v<T, FfiBindPtrVal>) {
                    std::string k = "FB:";
                    append_len_str(k, v.fn_slot);
                    k += std::to_string(shape_id(v.args)) + ":" + std::to_string(shape_id(v.ret)) + ":";
                    append_len_str(k, v.cc);
                    return k;
                } else if constexpr (std::is_same_v<T, StructVal>) {
                    std::string k = "ST:" + std::to_string(v.size) + ":" + std::to_string(v.align) + ":" +
                                    std::to_string(v.fields.size()) + ":";
                    for (const auto& f : v.fields) {
                        append_len_str(k, f.name);
                        k += std::to_string(f.offset) + ":" + std::to_string(f.mutability) + ":" +
                             std::to_string(value_id(f.value)) + ",";
                    }
                    return k;
                }
            },
            av.data);
        return intern_key(key);
    }

    uint64_t expr_id(const ExprPtr& expr) {
        if (!expr) return 0;
        if (auto it = expr_ptr_id_.find(expr.get()); it != expr_ptr_id_.end()) {
            return it->second;
        }
        std::string key = std::visit(
            [&](const auto& node) -> std::string {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, ValueExpr>) {
                    return "EV:" + std::to_string(value_id(node.value));
                } else if constexpr (std::is_same_v<T, BuiltinExpr>) {
                    std::string k = "EB:" + std::to_string(static_cast<uint8_t>(node.kind)) + ":" +
                                    std::to_string(node.args.size()) + ":";
                    for (const auto& a : node.args) {
                        k += std::to_string(expr_id(a));
                        k.push_back(',');
                    }
                    return k;
                } else if constexpr (std::is_same_v<T, SequenceExpr>) {
                    std::string k = "ES:" + std::to_string(node.items.size()) + ":";
                    for (const auto& it : node.items) {
                        k += std::to_string(expr_id(it));
                        k.push_back(',');
                    }
                    return k;
                }
            },
            expr->node);
        uint64_t id = intern_key(key);
        expr_ptr_id_.emplace(expr.get(), id);
        return id;
    }

    void count_value(const AstValue& av) {
        const uint64_t vid = value_id(av);
        uint32_t& cnt = value_ref_count_[vid];
        ++cnt;
        if (cnt > 1) return;

        value_by_id_.emplace(vid, &av);
        if (const auto* pv = std::get_if<AstProtoVal>(&av.data)) {
            count_expr(pv->ast);
        } else if (const auto* sv = std::get_if<StructVal>(&av.data)) {
            for (const auto& f : sv->fields) {
                count_value(f.value);
            }
        }
        value_post_order_.push_back(vid);
    }

    void count_expr(const ExprPtr& expr) {
        if (!expr) return;
        unique_expr_ids_.emplace(expr_id(expr), true);
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, ValueExpr>) {
                    count_value(node.value);
                } else if constexpr (std::is_same_v<T, BuiltinExpr>) {
                    for (const auto& a : node.args) count_expr(a);
                } else if constexpr (std::is_same_v<T, SequenceExpr>) {
                    for (const auto& it : node.items) count_expr(it);
                }
            },
            expr->node);
    }

    static void write_indent(std::ostringstream& out, int indent) {
        for (int i = 0; i < indent; ++i) out.put(' ');
    }

    void write_annotation(std::ostringstream& out, const Expr* expr) const {
        if (!opts_.annotate_expr || !expr) return;
        std::string note = opts_.annotate_expr(expr);
        if (!note.empty()) {
            out << " /* " << note << " */";
        }
    }

    void write_value_ref(std::ostringstream& out, const AstValue& av, int indent) {
        const uint64_t vid = value_id(av);
        if (auto it = pool_id_by_vid_.find(vid); it != pool_id_by_vid_.end()) {
            out << "@v" << it->second;
            return;
        }
        write_value_body(out, av, indent);
    }

    void write_value_body(std::ostringstream& out, const AstValue& av, int indent) {
        std::visit(
            [&](const auto& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, RawBytes>) {
                    out << format_raw_bytes(v);
                } else if constexpr (std::is_same_v<T, SymbolVal>) {
                    out << "sym(" << format_ident(v.name) << ')';
                } else if constexpr (std::is_same_v<T, ShapeVal>) {
                    out << format_shape(v.shape);
                } else if constexpr (std::is_same_v<T, AstProtoVal>) {
                    if (v.ast && std::holds_alternative<SequenceExpr>(v.ast->node) &&
                        std::get<SequenceExpr>(v.ast->node).items.size() > 1) {
                        out << "proto {\n";
                        write_expr(out, v.ast, indent + 2, /*in_arg=*/false);
                        out << '\n';
                        write_indent(out, indent);
                        out << '}';
                    } else {
                        out << "proto { ";
                        write_expr(out, v.ast, indent, /*in_arg=*/true);
                        out << " }";
                    }
                } else if constexpr (std::is_same_v<T, IntrinsicVal>) {
                    out << format_intrinsic(v.spec);
                } else if constexpr (std::is_same_v<T, FfiExternVal>) {
                    out << "ffi_extern(lib=" << quote_string(v.lib_name)
                        << ", sym=" << quote_string(v.symbol_name)
                        << ", cc=" << quote_string(v.cc)
                        << ", args=" << format_shape(v.args)
                        << ", ret=" << format_shape(v.ret) << ')';
                } else if constexpr (std::is_same_v<T, FfiBindPtrVal>) {
                    out << "ffi_bind_ptr(slot=" << format_ident(v.fn_slot)
                        << ", cc=" << quote_string(v.cc)
                        << ", args=" << format_shape(v.args)
                        << ", ret=" << format_shape(v.ret) << ')';
                } else if constexpr (std::is_same_v<T, StructVal>) {
                    out << "struct(size=" << v.size << ", align=" << v.align << ')';
                    if (v.fields.empty()) {
                        out << " {}";
                    } else if (v.fields.size() <= 3) {
                        out << " { ";
                        for (size_t i = 0; i < v.fields.size(); ++i) {
                            if (i > 0) out << ", ";
                            const auto& f = v.fields[i];
                            out << format_ident(f.name) << '@' << f.offset;
                            if (f.mutability) out << "[mut]";
                            out << '=';
                            write_value_ref(out, f.value, indent);
                        }
                        out << " }";
                    } else {
                        out << " {\n";
                        for (size_t i = 0; i < v.fields.size(); ++i) {
                            const auto& f = v.fields[i];
                            write_indent(out, indent + 2);
                            out << format_ident(f.name) << '@' << f.offset;
                            if (f.mutability) out << "[mut]";
                            out << " = ";
                            write_value_ref(out, f.value, indent + 2);
                            if (i + 1 < v.fields.size()) out << ',';
                            out << '\n';
                        }
                        write_indent(out, indent);
                        out << '}';
                    }
                }
            },
            av.data);
    }

    void write_expr(std::ostringstream& out, const ExprPtr& expr, int indent, bool in_arg) {
        if (!expr) {
            if (!in_arg) write_indent(out, indent);
            out << "<null>";
            return;
        }
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, ValueExpr>) {
                    if (!in_arg) write_indent(out, indent);
                    write_value_ref(out, node.value, indent);
                    write_annotation(out, expr.get());
                } else if constexpr (std::is_same_v<T, BuiltinExpr>) {
                    if (!in_arg) write_indent(out, indent);
                    out << '#' << builtin_name(node.kind);
                    if (!node.args.empty()) {
                        std::vector<std::string> rendered;
                        rendered.reserve(node.args.size());
                        bool any_multiline = false;
                        for (const auto& a : node.args) {
                            std::ostringstream arg_ss;
                            write_expr(arg_ss, a, indent, /*in_arg=*/true);
                            std::string arg_str = arg_ss.str();
                            if (arg_str.find('\n') != std::string::npos) {
                                any_multiline = true;
                            }
                            rendered.push_back(std::move(arg_str));
                        }
                        if (!any_multiline) {
                            out << '(';
                            for (size_t i = 0; i < rendered.size(); ++i) {
                                if (i > 0) out << ", ";
                                out << rendered[i];
                            }
                            out << ')';
                        } else {
                            out << "(\n";
                            for (size_t i = 0; i < node.args.size(); ++i) {
                                write_indent(out, indent + 2);
                                write_expr(out, node.args[i], indent + 2, /*in_arg=*/true);
                                if (i + 1 < node.args.size()) out << ',';
                                out << '\n';
                            }
                            write_indent(out, indent);
                            out << ')';
                        }
                    }
                    write_annotation(out, expr.get());
                } else if constexpr (std::is_same_v<T, SequenceExpr>) {
                    if (node.items.empty()) {
                        if (!in_arg) write_indent(out, indent);
                        out << "()";
                        return;
                    }
                    if (node.items.size() == 1) {
                        write_expr(out, node.items[0], indent, in_arg);
                        return;
                    }
                    if (in_arg) {
                        out << "(\n";
                        for (size_t i = 0; i < node.items.size(); ++i) {
                            write_expr(out, node.items[i], indent + 2, /*in_arg=*/false);
                            if (i + 1 < node.items.size()) out << " ;\n";
                        }
                        out << '\n';
                        write_indent(out, indent);
                        out << ')';
                    } else {
                        for (size_t i = 0; i < node.items.size(); ++i) {
                            write_expr(out, node.items[i], indent, /*in_arg=*/false);
                            if (i + 1 < node.items.size()) out << " ;\n";
                        }
                    }
                    write_annotation(out, expr.get());
                }
            },
            expr->node);
    }

    const AstPrintOptions& opts_;
    uint64_t next_struct_id_ = 1;
    std::unordered_map<std::string, uint64_t> intern_key_id_;
    std::unordered_map<const Expr*, uint64_t> expr_ptr_id_;
    std::unordered_map<uint64_t, bool> unique_expr_ids_;
    std::unordered_map<uint64_t, uint32_t> value_ref_count_;
    std::unordered_map<uint64_t, const AstValue*> value_by_id_;
    std::vector<uint64_t> value_post_order_;
    std::unordered_map<uint64_t, uint32_t> pool_id_by_vid_;
    std::vector<uint64_t> pooled_values_;
};

} // namespace

std::string to_text(const ExprPtr& root, const AstPrintOptions& opts) {
    DagPrinter printer(opts);
    return printer.run(root);
}

} // namespace reverSilly::Lang::Ast
