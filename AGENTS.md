# AGENTS.md

Lang is a self-hosted minimal language built on a standalone Core AST, a Soufflé 2.5 Datalog static analyzer, and an LLVM AOT backend. Read the authoritative specs before changing semantics or ABI—do not duplicate spec prose here.

## Authoritative Specs & Design Records (SSOT)

- Core semantics & memory model: [std/design/CORE_SPEC.md](std/design/CORE_SPEC.md)
- Static analysis (0-CFA & stratification): [std/design/STATIC_ANALYSIS.md](std/design/STATIC_ANALYSIS.md)
- Architecture Decision Records: [std/design/adr/](std/design/adr/)
  - [0001-phase2-llvm-aot.md](std/design/adr/0001-phase2-llvm-aot.md)
  - [0002-aot-value-abi-and-scratch-stack.md](std/design/adr/0002-aot-value-abi-and-scratch-stack.md)
  - [0003-static-shape-rodata-and-embedded-bc.md](std/design/adr/0003-static-shape-rodata-and-embedded-bc.md)
  - [0004-mmap-linear-stacks-and-unified-value.md](std/design/adr/0004-mmap-linear-stacks-and-unified-value.md)
  - [0005-prototype-materialization-ffi-and-cli.md](std/design/adr/0005-prototype-materialization-ffi-and-cli.md)
- Active RFCs: [std/design/rfcs/](std/design/rfcs/)

## Repository Map

```
compiler/
  utility/    Shared primitives (SymbolPool, VirtualStack, Overloaded) — leaf module
  ast/        Core AST nodes, AstKey, AstCodec, AstPrinter, PackFormat
  runtime/    Unified evaluation substrate (CoreAbi, PureOps, FieldMap, Shape, FrameStack, ProtoDesc, Prototype, FfiDispatch, Runtime, CliArgs, AstValueBridge)
  parser/     PEG parser & Layer 0 frontend
  eval/       Pure Core tree-walking Evaluator
  opt/        Core AST partial-evaluation & optimization passes (PartialEval, AstConstProp)
  analysis/   AstIndex (canonical ExprId/ValueId/ShapeId via ShapeArena), Soufflé 0-CFA rules (static_analysis.dl) & StaticAnalysis C++ bridge
  aot/        AOT runtime bridge & entry (AotBridge, aot_entry — zero Evaluator / cereal)
  backend/    LLVM AOT lowering (LlvmBackend, LlvmConstTable, LlvmIntrinsics, LlvmStaticFrame)
  caps/       Compile-time host capabilities (Capabilities, CoreCaps, FfiCaps, CompilerCaps, EmbeddedStub)
  tools/      CLI inspection & build helpers (lang_inspect, embed_stub)
  tests/      C++ unit & backend regression tests
lib/std/      Layer 1 standard library, syntax, and self-hosted build drivers (no test-only drivers)
tests/        Layer 1, benchmark, and end-to-end .lang regression tests
scripts/      Repository guardrails, benchmark & CI verification scripts
```

## Non-Negotiable Engineering Invariants

1. **Pre-stable internal APIs — no compatibility glue.**
   When changing an internal struct, signature, or IR convention, update every consumer in the same PR. Do not leave dead fields, compatibility shims, unused fallbacks, or commented-out legacy code.

2. **Single Source of Truth (SSOT).**
   - Canonical AST value/expr/shape IDs and deduplication belong exclusively in [compiler/analysis/AstIndex.h](compiler/analysis/AstIndex.h).
   - Static dataflow, monomorphic call targets, static-frame eligibility, and `sret` return-shape inference belong exclusively in [compiler/analysis/static_analysis.dl](compiler/analysis/static_analysis.dl).
   - Do **not** write duplicate AST traversals or ad-hoc value hashing inside `compiler/backend/`.

3. **Strict acyclic module boundaries (enforced by [scripts/check_arch.py](scripts/check_arch.py)).**
   - `compiler/utility/` depends on nothing inside `compiler/`.
   - `compiler/ast/` depends only on `utility/`.
   - `compiler/parser/` and `compiler/runtime/` depend only on `{ast, utility}` — `runtime/` never depends on `eval/`, `aot/`, `opt/`, `analysis/`, `backend/`, or `caps/`.
   - `compiler/eval/`, `compiler/opt/`, `compiler/analysis/`, and `compiler/aot/` depend only on `{ast, runtime, utility}` (with `analysis/` allowed to read `opt/`).
   - `compiler/backend/` depends only on `{analysis, aot, ast, opt, runtime, utility}`.
   - `compiler/caps/` is the top-level host compile-time assembly layer (depends on `{ast, backend, eval, opt, parser, runtime, utility}`).

4. **Static-frame & ShapeArena invariant.**
   Static open-frame `ShapeLayout`s (which carry a leading `-24B` parent fatptr header) must **never** be interned/deduplicated into `ShapeArena` with closed structs—doing so would collide `shape_ptr` addresses and break `#parent(closed_struct_ptr)`.

5. **Soufflé rules discipline.**
   - Keep Stratum 1 strictly positive (no negation before Stratum 2).
   - Every `.output` relation in [compiler/analysis/static_analysis.dl](compiler/analysis/static_analysis.dl) must be consumed by [compiler/analysis/StaticAnalysis.cpp](compiler/analysis/StaticAnalysis.cpp).
   - Soufflé-generated C++ must compile under C++17; self-authored C++ targets compile with `-Wall -Wextra` and must stay warning-free.

6. **Design Gate before coding.**
   Before implementing cross-module changes, state-ownership shifts, or new core primitives, align on: (a) what will be **deleted**, (b) which global invariants are affected, and (c) the minimal independently testable slice.

7. **Subtraction Pass before PR.**
   After tests pass and before opening a PR, run a dedicated subtraction-only diff review to remove temporary state, redundant wrapper layers, and speculative fallback branches introduced during iteration.

8. **Keep `AGENTS.md` rot-free.**
   Never record line numbers, temporary TODOs, or active sprint status here—track progress in GitHub Issues and durable design rationale in `std/design/adr/`.

## Build & Verification

Run the architecture guardrail and feature-flag presets before opening a PR (see `.github/workflows/ci.yaml` for the full CI matrix, including `jscpd` and `clang-tidy-diff`):

```bash
# 1. Architecture, sync & size guardrails
python3 scripts/check_arch.py

# 2. Core build (LLVM & Soufflé OFF)
cmake -S compiler --preset core
cmake --build build -j
ctest --test-dir build --output-on-failure -j

# 3. Full AOT build (LLVM & Soufflé ON)
cmake -S compiler --preset llvm
cmake --build build-llvm -j
ctest --test-dir build-llvm --output-on-failure -j

# 4. ASan / UBSan build (LLVM & Soufflé OFF)
cmake -S compiler --preset asan -DCMAKE_CXX_COMPILER=clang++-18
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure -j
```
