#pragma once

#include "../ast/Ast.h"
#include "Runtime.h"

#include <cstdint>
#include <unordered_map>

namespace reverSilly::Lang::Runtime {

// Standalone AstShape / AstValue <-> Runtime::ShapeArena / Runtime::Value stage boundary conversion.
// reify_ast_value rejects stack/frame Pointers (allowing immutable ShapeArena Pointer(Shape)),
// Handle and NativeProto (including runtime-bound FFI pointers).
Ast::AstShape reify_shape(const Utility::SymbolPool& symbols, const ShapeLayout* sl);
uint64_t intern_ast_shape(Utility::SymbolPool& symbols, ShapeArena& shapes, const Ast::AstShape& shape);
inline uint64_t intern_ast_shape(RuntimeContext& rt, const Ast::AstShape& shape) {
    return intern_ast_shape(rt.symbols, rt.shapes, shape);
}

using FfiExternPreloadMap = std::unordered_map<const Ast::FfiExternVal*, uint64_t>;

// Load-time materialization: walk an entire Standalone AST and eagerly resolve every
// FfiExternVal (dlopen + dlsym + ffi_prep_cif) into a NativeProto before execution begins.
void preload_ffi_externs(RuntimeContext& rt, const Ast::ExprPtr& root, FfiExternPreloadMap& out);

Ast::AstValue reify_ast_value(const RuntimeContext& rt, const Value& val);
Value intern_ast_value(
    RuntimeContext& rt,
    const Ast::AstValue& av,
    const FfiExternPreloadMap* preloaded_ffi = nullptr);

} // namespace reverSilly::Lang::Runtime
