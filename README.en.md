# Lang

A minimalist, strictly layered, self-hosted programming language featuring a C++23 interpreter, self-hosted Layer 1 standard library, Core AST optimization pipeline (`PartialEval` / `AstConstProp`), Soufflé 2.5 Datalog static analysis, and an LLVM 18 AOT backend.

> 中文说明请见 [README.md](README.md)。For architecture invariants and contributor guidelines, see [AGENTS.md](AGENTS.md).

## Core Design Principles

- **Minimalist Core**: Layer 0 syntax, 3 Core AST node kinds (with 8 stageable `AstValue` variants), 22 Core Builtins, and a two-state slot lifecycle (`Uninitialized` / `Live` vs absent).
- **Strict Layering, Zero Magic**: `lib/std/` has the exact same privileges as user libraries; Layer 1 syntax conveniences never leak into `Layer0.cpp` or the Core runtime.
- **Self-Hosted Syntax & Staging**: Full Layer 1 syntax, RAII ownership, and build drivers are bootstrapped in pure `.lang` via compile-time capabilities (`capabilities.syntax`, `capabilities.ast`, `capabilities.opt`, `capabilities.backends`).

## Repository Layout

```text
compiler/           # C++23 compiler & runtime (strict acyclic module DAG; see AGENTS.md)
  utility/          # Leaf primitives (SymbolPool, VirtualStack, Overloaded)
  ast/              # Core AST, AstKey, AstPrinter, AstCodec, PackFormat
  runtime/          # Unified evaluation substrate (CoreAbi, PureOps, FieldMap, Shape, FrameStack, ProtoDesc, Prototype, FfiDispatch, Runtime, CliArgs, AstValueBridge)
  parser/           # PEG engine & Layer 0 frontend
  eval/             # Pure Core tree-walking Evaluator
  opt/              # Core AST partial-evaluation & optimization passes (PartialEval, AstConstProp)
  analysis/         # AstIndex, Soufflé 0-CFA rules (static_analysis.dl), StaticAnalysis C++ bridge
  aot/              # AOT runtime bridge & entry (AotBridge, aot_entry; zero Evaluator / cereal)
  backend/          # LLVM 18 AOT lowering (LlvmBackend, LlvmConstTable, LlvmIntrinsics, LlvmStaticFrame)
  caps/             # Compile-time host capabilities (Capabilities, CoreCaps, FfiCaps, CompilerCaps, EmbeddedStub)
  tools/            # CLI inspection & build helpers (lang_inspect, embed_stub)
  tests/            # C++ unit & backend regression tests
lib/std/            # Self-hosted Layer 1 standard library & build drivers
  boot/             # boot0 -> boot1 -> core_syntax bootstrap chain
  syntax/           # Layer 1 syntax modules (types, literals, ops, functions, tuples, raii, layer1)
  start.lang        # Unified bootstrap entry
  stage_target.lang # Shared target staging helper
  run.lang          # Isolated target runner (stages libc / mem / cli)
  build.lang        # Standalone interpreter-stub executable packer
  build_llvm.lang   # LLVM AOT object (.o) compiler driver
  print_ast.lang    # Core AST printer driver
  libc.lang         # Declarative standard C FFI module
  mem.lang          # Stageable RAII & ownership primitives
tests/              # Layer 1 regression suite (tests/layer1/), benchmarks (tests/benchmarks/), e2e tests
scripts/            # Guardrails (check_arch.py), 3-way diff runner (run_diff_test.py), benchmarks (run_bench.py)
std/design/         # Authoritative specs (CORE_SPEC.md, STATIC_ANALYSIS.md), ADRs (adr/), RFCs (rfcs/)
editors/vscode/     # VS Code syntax highlighting extension
```

## Build & Test

Requirements: C++23 compiler (e.g. GCC 14 or Clang 18), `CMake >= 3.20`, and `libffi` development headers (`libffi-dev`, `pkg-config`). Full AOT builds additionally require `llvm-18-dev`, `clang-18`, and `Soufflé 2.5`. `cereal` and `Boost.PFR` are fetched automatically by CMake.

```bash
# 1. Architecture, sync & size guardrails
python3 scripts/check_arch.py

# 2. Core build (interpreter only, LLVM & Soufflé OFF)
cmake -S compiler --preset core
cmake --build build -j
ctest --test-dir build --output-on-failure -j

# 3. Full AOT build (LLVM 18 & Soufflé 2.5 ON) with 3-way differential tests
cmake -S compiler --preset llvm
cmake --build build-llvm -j
ctest --test-dir build-llvm --output-on-failure -j

# 4. ASan / UBSan build
cmake -S compiler --preset asan -DCMAKE_CXX_COMPILER=clang++-18
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure -j
```

## Usage Examples

```bash
# Run a Layer 1 program via the interpreter
./build/lang lib/std/start.lang lib/std/run.lang tests/layer1/test_functions.lang

# Pack a standalone interpreter-stub executable
./build/lang lib/std/start.lang lib/std/build.lang tests/test_pack_exe.lang ./build/pack_exe
./build/pack_exe hello

# Compile and link a native binary via the LLVM AOT backend
./build-llvm/lang lib/std/start.lang lib/std/build_llvm.lang tests/test_pack_exe.lang ./build-llvm/pack_exe.o
g++ ./build-llvm/pack_exe.o ./build-llvm/liblang_aot_rt.a ./build-llvm/liblang_rt_core.a -lffi -ldl -o ./build-llvm/pack_exe_aot
./build-llvm/pack_exe_aot hello
```

## Specs & CI

- Core semantics & memory model: [std/design/CORE_SPEC.md](std/design/CORE_SPEC.md)
- Static analysis architecture: [std/design/STATIC_ANALYSIS.md](std/design/STATIC_ANALYSIS.md)
- CI pipeline: `.github/workflows/ci.yaml` (Core, ASan/UBSan, LLVM+Soufflé 3-way diff, `check_arch.py`, `jscpd`, and `clang-tidy`).
