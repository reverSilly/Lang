#pragma once

#include <stdint.h>

// Freestanding, flat-ABI pure data-structure operations (ADR-0003 Decision 3).
// Compiled TWICE from a single source of truth (PureOps.cpp, reusing FieldMap.h & Shape.h):
//   1. Into `liblang_runtime` (host C++) for interpreter evaluation.
//   2. Into `embedded_ops.bc` via same-major `clang++ -O1 -emit-llvm -fno-exceptions -fno-rtti`
//      for LLVM AOT bitcode linking and -O2 inlining/constant-folding.
//
// Strict ABI invariant: EVERY exported symbol uses ONLY fixed-width scalars and raw pointers
// (out-parameters for aggregates). NEVER pass or return structs by value.

extern "C" {

uint8_t lang_bc_eq_bytes(const uint8_t* a, const uint8_t* b, uint64_t len);

void lang_bc_field_map_empty(void* out_fm);
uint8_t lang_bc_field_map_is_empty(const void* fm);
uint64_t lang_bc_field_map_count(const void* fm);
void lang_bc_field_map_get(const void* fm, uint64_t sym, void* out_ptr);
void lang_bc_field_map_at(const void* fm, uint64_t idx, void* out_entry);
void lang_bc_field_map_ptr_shape(const void* ptr, uint64_t shape_meta_addr, void* out_ptr);
uint8_t lang_bc_bytes_at(const uint8_t* data, uint64_t len, uint64_t idx);
void lang_bc_shape_field_of(const void* base_ptr, uint64_t sym, void* out_ptr);

} // extern "C"
