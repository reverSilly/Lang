#include "Prototype.h"

#include <stdexcept>
#include <utility>

namespace reverSilly::Lang::Runtime {

uint64_t PrototypeArena::create_ast(Ast::ExprPtr expr) { return emplace(AstProto{std::move(expr)}); }
uint64_t PrototypeArena::create_native(std::string extern_name, NativeFn fn) {
    return emplace(NativeProto{std::move(extern_name), std::move(fn)});
}
uint64_t PrototypeArena::create_ffi_extern(FfiBinding binding) { return emplace(FfiProto{std::move(binding)}); }
uint64_t PrototypeArena::create_ffi_bind_ptr(FfiBindPtrSpec spec) { return emplace(FfiBindPtrProto{spec}); }
uint64_t PrototypeArena::create_bound_ffi(BoundFfiSpec spec) { return emplace(BoundFfiProto{spec}); }
uint64_t PrototypeArena::create_intrinsic(IntrinsicSpec spec) { return emplace(IntrinsicProto{spec}); }

const PrototypeObject* PrototypeArena::get(uint64_t addr) const {
    if (addr == 0) {
        throw std::runtime_error("PrototypeArena::get: null prototype handle");
    }
    return reinterpret_cast<const PrototypeObject*>(addr);
}

} // namespace reverSilly::Lang::Runtime
