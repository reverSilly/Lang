#include "Capabilities.h"

#include <stdexcept>
#include <string>

namespace reverSilly::Lang::Caps::CapabilitiesDetail {

namespace {

struct ParsedAbi {
    uint64_t args_addr = 0;
    uint64_t ret_addr = 0;
    Runtime::SymbolId cc = 0;
};

ParsedAbi read_and_validate_abi(const StructView& args) {
    StructView abi = args.require_struct("abi");
    uint64_t args_addr = abi.shape_addr("args");
    uint64_t ret_addr = abi.shape_addr("ret");
    Runtime::SymbolId cc_sym = abi.symbol("cc");
    args.rt.ffi_cache.validate_abi(args.rt, args_addr, ret_addr, cc_sym);
    return ParsedAbi{args_addr, ret_addr, cc_sym};
}

} // namespace

Runtime::Value build_ffi_module(Runtime::RuntimeContext& rt) {
    return build_struct(rt, {
        // Pure-data declarative external C symbol factory (stageable into Standalone Ast).
        {"extern_symbol", native_proto(rt, "capabilities.ffi.extern_symbol", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.ffi.extern_symbol");
            std::string lib_name = args.string_bytes("lib");
            std::string sym_name = args.string_bytes("name");
            if (sym_name.empty()) {
                throw std::runtime_error("capabilities.ffi.extern_symbol: symbol name cannot be empty");
            }
            ParsedAbi abi = read_and_validate_abi(args);
            Runtime::FfiBinding binding{
                std::move(lib_name), std::move(sym_name), abi.args_addr, abi.ret_addr, abi.cc};
            return r.make_proto_desc(r.proto_descs.intern_ffi_extern(std::move(binding)));
        })},

        // Three-stage indirect C function pointer binder factory (stageable into Standalone Ast).
        // Stage 1: bind_ptr({ fn: Symbol, abi }) -> ProtoDesc (FfiBindPtrDesc)
        // Stage 2: #evaluate(binder) reads #this.<fn> (8B c_ptr) -> NativeProto
        // Stage 3: #evaluate(bound) reads abi.args from #this and invokes fn_ptr
        {"bind_ptr", native_proto(rt, "capabilities.ffi.bind_ptr", [](Runtime::RuntimeContext& r) {
            auto args = frame_view(r, "capabilities.ffi.bind_ptr");
            Runtime::SymbolId fn_slot = args.symbol("fn");
            ParsedAbi abi = read_and_validate_abi(args);
            Runtime::FfiBindPtrSpec spec{fn_slot, abi.args_addr, abi.ret_addr, abi.cc};
            return r.make_proto_desc(r.proto_descs.intern_ffi_bind_ptr(spec));
        })},
    });
}

} // namespace reverSilly::Lang::Caps::CapabilitiesDetail
