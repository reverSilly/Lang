#pragma once

#include "Prototype.h"

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>

namespace reverSilly::Lang::Runtime {

struct AstProtoDesc {
    Ast::ExprPtr ast;
    uint64_t origin_id = 0;
};

struct IntrinsicDesc {
    IntrinsicSpec spec;
};

struct FfiExternDesc {
    FfiBinding binding;
};

struct FfiBindPtrDesc {
    FfiBindPtrSpec spec;
};

struct AotFnDesc {
    std::string name;
    void* fn_ptr = nullptr;
};

struct ProtoDescObject {
    std::variant<
        AstProtoDesc,
        IntrinsicDesc,
        FfiExternDesc,
        FfiBindPtrDesc,
        AotFnDesc> payload;
};

// Address-stable interned arena for portable immutable ProtoDesc handles (proto_desc_shape).
// Also maintains the idempotent desc_addr <-> proto_addr cache used by `#proto(desc)`.
class ProtoDescArena {
private:
    std::deque<ProtoDescObject> objects_;
    std::unordered_map<const Ast::Expr*, uint64_t> ast_intern_;
    std::unordered_map<std::string, uint64_t> intrinsic_intern_;
    std::unordered_map<std::string, uint64_t> ffi_extern_intern_;
    std::unordered_map<std::string, uint64_t> ffi_bind_ptr_intern_;
    std::unordered_map<const void*, uint64_t> aot_fn_intern_;
    std::unordered_map<uint64_t, uint64_t> desc_to_proto_;
    std::unordered_map<uint64_t, uint64_t> proto_to_desc_;

    template <typename Payload>
    uint64_t emplace(Payload&& p) {
        objects_.push_back(ProtoDescObject{std::forward<Payload>(p)});
        return reinterpret_cast<uint64_t>(&objects_.back());
    }

public:
    uint64_t intern_ast(Ast::ExprPtr expr, uint64_t origin_id = 0);
    uint64_t intern_intrinsic(IntrinsicSpec spec);
    uint64_t intern_ffi_extern(FfiBinding binding);
    uint64_t intern_ffi_bind_ptr(FfiBindPtrSpec spec);
    uint64_t intern_aot_fn(std::string name, void* fn_ptr);

    const ProtoDescObject* get(uint64_t desc_addr) const noexcept;

    std::optional<uint64_t> cached_proto(uint64_t desc_addr) const noexcept;
    void cache_proto(uint64_t desc_addr, uint64_t proto_addr);
    std::optional<uint64_t> origin_desc(uint64_t proto_addr) const noexcept;
};

} // namespace reverSilly::Lang::Runtime
