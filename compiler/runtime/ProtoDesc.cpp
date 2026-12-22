#include "ProtoDesc.h"

#include "../utility/Overloaded.h"

#include <cstring>
#include <stdexcept>

namespace reverSilly::Lang::Runtime {

namespace {

template <typename T>
void append_raw(std::string& out, const T& v) {
    const auto* p = reinterpret_cast<const char*>(&v);
    out.append(p, sizeof(T));
}

void append_str(std::string& out, const std::string& s) {
    const uint64_t len = s.size();
    append_raw(out, len);
    out.append(s.data(), s.size());
}

std::string intrinsic_key(const IntrinsicSpec& spec) {
    std::string k;
    const uint8_t tag = static_cast<uint8_t>(spec.index());
    append_raw(k, tag);
    std::visit(Utility::Overloaded{
        [&](const IntBinOp& o) { append_raw(k, o.op); append_raw(k, o.width); append_raw(k, o.lhs); append_raw(k, o.rhs); },
        [&](const IntUnaryOp& o) { append_raw(k, o.op); append_raw(k, o.width); append_raw(k, o.src); },
        [&](const FloatBinOp& o) { append_raw(k, o.op); append_raw(k, o.width); append_raw(k, o.lhs); append_raw(k, o.rhs); },
        [&](const CastOp& o) { append_raw(k, o.op); append_raw(k, o.from_width); append_raw(k, o.to_width); append_raw(k, o.src); },
        [&](const CmpOp& o) { append_raw(k, o.op); append_raw(k, o.width); append_raw(k, o.lhs); append_raw(k, o.rhs); },
        [&](const RuntimeOp& o) { append_raw(k, o.op); },
    }, spec);
    return k;
}

std::string ffi_extern_key(const FfiBinding& b) {
    std::string k;
    append_str(k, b.lib_name);
    append_str(k, b.symbol_name);
    append_raw(k, b.args_shape_addr);
    append_raw(k, b.ret_shape_addr);
    append_raw(k, b.cc);
    return k;
}

std::string ffi_bind_ptr_key(const FfiBindPtrSpec& s) {
    std::string k;
    append_raw(k, s.fn_slot);
    append_raw(k, s.args_shape_addr);
    append_raw(k, s.ret_shape_addr);
    append_raw(k, s.cc);
    return k;
}

} // namespace

uint64_t ProtoDescArena::intern_ast(Ast::ExprPtr expr, uint64_t origin_id) {
    if (!expr) throw std::runtime_error("ProtoDescArena::intern_ast: null AST expression");
    const Ast::Expr* raw = expr.get();
    if (auto it = ast_intern_.find(raw); it != ast_intern_.end()) {
        if (origin_id != 0) {
            auto* obj = reinterpret_cast<ProtoDescObject*>(it->second);
            if (auto* ap = std::get_if<AstProtoDesc>(&obj->payload); ap && ap->origin_id == 0) {
                ap->origin_id = origin_id;
            }
        }
        return it->second;
    }
    const uint64_t addr = emplace(AstProtoDesc{std::move(expr), origin_id});
    ast_intern_.emplace(raw, addr);
    return addr;
}

uint64_t ProtoDescArena::intern_intrinsic(IntrinsicSpec spec) {
    std::string key = intrinsic_key(spec);
    if (auto it = intrinsic_intern_.find(key); it != intrinsic_intern_.end()) return it->second;
    const uint64_t addr = emplace(IntrinsicDesc{spec});
    intrinsic_intern_.emplace(std::move(key), addr);
    return addr;
}

uint64_t ProtoDescArena::intern_ffi_extern(FfiBinding binding) {
    std::string key = ffi_extern_key(binding);
    if (auto it = ffi_extern_intern_.find(key); it != ffi_extern_intern_.end()) return it->second;
    const uint64_t addr = emplace(FfiExternDesc{std::move(binding)});
    ffi_extern_intern_.emplace(std::move(key), addr);
    return addr;
}

uint64_t ProtoDescArena::intern_ffi_bind_ptr(FfiBindPtrSpec spec) {
    std::string key = ffi_bind_ptr_key(spec);
    if (auto it = ffi_bind_ptr_intern_.find(key); it != ffi_bind_ptr_intern_.end()) return it->second;
    const uint64_t addr = emplace(FfiBindPtrDesc{spec});
    ffi_bind_ptr_intern_.emplace(std::move(key), addr);
    return addr;
}

uint64_t ProtoDescArena::intern_aot_fn(std::string name, void* fn_ptr) {
    if (!fn_ptr) throw std::runtime_error("ProtoDescArena::intern_aot_fn: null function pointer");
    if (auto it = aot_fn_intern_.find(fn_ptr); it != aot_fn_intern_.end()) return it->second;
    const uint64_t addr = emplace(AotFnDesc{std::move(name), fn_ptr});
    aot_fn_intern_.emplace(fn_ptr, addr);
    return addr;
}

const ProtoDescObject* ProtoDescArena::get(uint64_t desc_addr) const noexcept {
    if (desc_addr == 0) return nullptr;
    return reinterpret_cast<const ProtoDescObject*>(desc_addr);
}

std::optional<uint64_t> ProtoDescArena::cached_proto(uint64_t desc_addr) const noexcept {
    if (auto it = desc_to_proto_.find(desc_addr); it != desc_to_proto_.end()) return it->second;
    return std::nullopt;
}

void ProtoDescArena::cache_proto(uint64_t desc_addr, uint64_t proto_addr) {
    desc_to_proto_[desc_addr] = proto_addr;
    proto_to_desc_[proto_addr] = desc_addr;
}

std::optional<uint64_t> ProtoDescArena::origin_desc(uint64_t proto_addr) const noexcept {
    if (auto it = proto_to_desc_.find(proto_addr); it != proto_to_desc_.end()) return it->second;
    return std::nullopt;
}

} // namespace reverSilly::Lang::Runtime
