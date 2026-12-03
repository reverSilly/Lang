# AGENTS.md

Lang is a self-hosted minimal language built on a standalone Core AST, a Soufflé 2.5 Datalog static analyzer, and an LLVM AOT backend. Read the authoritative specs before changing semantics or ABI—do not duplicate spec prose here.

## Authoritative Specs & Design Records (SSOT)

- Core semantics & memory model: [std/design/CORE_SPEC.md](std/design/CORE_SPEC.md)
- Static analysis (0-CFA & stratification): [std/design/STATIC_ANALYSIS.md](std/design/STATIC_ANALYSIS.md)
- Architecture Decision Records: [std/design/adr/](std/design/adr/) (`0001-phase2-llvm-aot.md`, `0002-aot-value-abi-and-scratch-stack.md`)
- Active RFCs: [std/design/rfcs/](std/design/rfcs/)

## Repository Map

```
compiler/
  utility/    Header-only shared primitives (SymbolPool, Overloaded, etc.) — leaf module
  ast/        Core AST nodes, AstIndex (canonical ExprId/ValueId/ShapeId), AstCodec, AstPrinter
  parser/     PEG parser & Layer 0 frontend
  opt/        Pure Core AST optimization passes (e.g. AstInline)
  analysis/   Soufflé 0-CFA rules (static_analysis.dl) & StaticAnalysis C++ bridge
  backend/    LLVM AOT lowering (LlvmBackend, LlvmConstTable, LlvmIntrinsics, LlvmStaticFrame)
  runtime/    FrameStack, ShapeArena, FieldMap, AotBridge, RuntimeContext
  eval/       Tree-walking Evaluator, Capabilities, FFI dispatch
  tools/      CLI inspection & build helpers (lang_inspect, embed_stub)
  tests/      C++ unit & backend regression tests
lib/std/      Layer 1 standard library, syntax, and self-hosted build drivers
tests/        Layer 1 & end-to-end .lang regression tests
scripts/      Repository guardrails & CI verification scripts
```

## Non-Negotiable Engineering Invariants

1. **Pre-stable internal APIs — no compatibility glue.**
   When changing an internal struct, signature, or IR convention, update every consumer in the same PR. Do not leave dead fields, compatibility shims, unused fallbacks, or commented-out legacy code.

2. **Single Source of Truth (SSOT).**
   - Canonical AST value/expr/shape IDs and deduplication belong exclusively in [compiler/ast/AstIndex.h](compiler/ast/AstIndex.h).
   - Static dataflow, monomorphic call targets, static-frame eligibility, and `sret` return-shape inference belong exclusively in [compiler/analysis/static_analysis.dl](compiler/analysis/static_analysis.dl).
   - Do **not** write duplicate AST traversals or ad-hoc value hashing inside `compiler/backend/`.

3. **Strict module boundaries (enforced by [scripts/check_arch.py](scripts/check_arch.py)).**
   - **Never modify `compiler/runtime/` to accommodate the LLVM backend.**
   - `compiler/utility/` depends on nothing inside `compiler/`.
   - `compiler/ast/` depends only on `utility/`.
   - `compiler/opt/` and `compiler/parser/` depend only on `ast/` (and `utility/`).
   - `compiler/analysis/` depends only on `{ast, utility}`.
   - `compiler/backend/` depends only on `{analysis, ast, opt, utility}` — never `runtime/` or `eval/`.
   - `compiler/runtime/` never depends on `{analysis, opt, backend, parser}`.

4. **Static-frame & ShapeArena invariant.**
   Static open-frame `ShapeLayout`s (which carry a leading `-24B` parent fatptr header) must **never** be interned/deduplicated into `ShapeArena` with closed structs—doing so would collide `shape_ptr` addresses and break `#parent(closed_struct_ptr)`.

5. **Soufflé rules discipline.**
   - Keep Stratum 1 strictly positive (no negation before Stratum 2).
   - Every `.output` relation in [compiler/analysis/static_analysis.dl](compiler/analysis/static_analysis.dl) must be consumed by [compiler/analysis/StaticAnalysis.cpp](compiler/analysis/StaticAnalysis.cpp).
   - Soufflé-generated C++ must compile under C++17; self-authored C++ targets compile with `-Wall -Wextra` and must stay warning-free.

6. **Keep `AGENTS.md` rot-free.**
   Never record line numbers, temporary TODOs, or active sprint status here—track progress in GitHub Issues and durable design rationale in `std/design/adr/`.

## Build & Verification

Run the architecture guardrail and both feature-flag configurations before opening a PR:

```bash
# 1. Architecture & link guardrails
python3 scripts/check_arch.py

# 2. Core build (LLVM & Soufflé OFF)
cmake -S compiler -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure

# 3. Full AOT build (LLVM & Soufflé ON)
cmake -S compiler -B build-llvm -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DLANG_ENABLE_LLVM=ON -DLANG_ENABLE_SOUFFLE=ON
cmake --build build-llvm -j
ctest --test-dir build-llvm --output-on-failure
```
