# Lang

一门追求极简 Core、严格分层、零魔法与可自举的编程语言，包含 C++23 解释器、自举 Layer 1 标准库、Core AST 优化管线（`PartialEval` / `AstConstProp`）、Soufflé 2.5 静态分析与 LLVM 18 AOT 后端。

## 核心设计理念

- **极简 Core**：核心仅包含 Layer 0 极简语法、3 种 Core AST 节点（含 8 种跨阶段 `AstValue` 变体）、22 个内置原语（Builtins）与两态槽生命周期（`Uninitialized` / `Live` vs 不存在）。
- **严格分层与零魔法**：标准库（`lib/std/`）与用户库完全同权；禁止为 Layer 1 语法便利污染 `Layer0.cpp` 或 Core 运行时。
- **可自举语法与编译期 Staging**：通过编译期能力（`capabilities.syntax` / `capabilities.ast` / `capabilities.opt` / `capabilities.backends`）在纯 `.lang` 代码中自举完整的 Layer 1 语法、RAII 所有权与编译驱动。

## 目录结构

```text
compiler/           # C++23 编译器与运行时（严格无环模块边界，见 AGENTS.md）
  utility/          # 基础原语（SymbolPool、VirtualStack、Overloaded）
  ast/              # Core AST 定义、AstKey、AstPrinter 与二进制序列化（AstCodec / PackFormat）
  runtime/          # 统一求值底座（CoreAbi、PureOps、FieldMap、Shape、FrameStack、ProtoDesc、Prototype、FfiDispatch、Runtime、CliArgs、AstValueBridge）
  parser/           # PEG 引擎与 Layer 0 解析器
  eval/             # 纯 Core 树遍历解释器（Evaluator）
  opt/              # Core AST 部分求值与优化（PartialEval、AstConstProp）
  analysis/         # AstIndex、Soufflé 0-CFA 静态分析（static_analysis.dl）与 C++ 桥接
  aot/              # AOT 运行时桥接与入口（AotBridge、aot_entry，零 Evaluator / cereal 依赖）
  backend/          # LLVM 18 AOT 代码生成（LlvmBackend、LlvmConstTable、LlvmIntrinsics、LlvmStaticFrame）
  caps/             # 编译期宿主机 Capabilities（Capabilities、CoreCaps、FfiCaps、CompilerCaps、EmbeddedStub）
  tools/            # 辅助工具（lang_inspect、embed_stub）
  tests/            # C++ 单元测试与后端回归测试
lib/std/            # 纯 .lang 自举标准库与编译驱动
  boot/             # boot0 -> boot1 -> core_syntax 引导链
  syntax/           # Layer 1 语法模块（types / literals / ops / functions / tuples / raii / layer1）
  start.lang        # 统一引导入口
  stage_target.lang # 公共目标程序 Stage 辅助
  run.lang          # 目标程序隔离运行器（注入纯 stageable libc / mem / cli）
  build.lang        # 解释器 Stub 独立可执行文件打包器
  build_llvm.lang   # LLVM AOT 目标文件（.o）编译器
  print_ast.lang    # Core AST 打印驱动
  libc.lang         # 声明式标准 C FFI 模块
  mem.lang          # Stageable RAII 与所有权原语（is_pod / destroy / drop / move / move_into / swap / clone）
tests/              # 端到端、按特性拆分的 Layer 1 回归测试（tests/layer1/）与基准测试（tests/benchmarks/）
scripts/            # 架构门禁（check_arch.py）、多后端差分测试（run_diff_test.py）与基准脚本（run_bench.py）
std/design/         # 核心规范（CORE_SPEC.md / STATIC_ANALYSIS.md）、ADR（adr/）与 RFC（rfcs/）
editors/vscode/     # VS Code 语法高亮插件
AGENTS.md           # 架构不变量、模块依赖边界与协作规范
```

## 构建与测试

依赖：支持 C++23 的编译器（如 GCC 14 / Clang 18）、`CMake >= 3.20`、`libffi` 开发头文件（如 `apt install libffi-dev pkg-config`）。开启 LLVM AOT 后端还需 `llvm-18-dev`、`clang-18` 与 `Soufflé 2.5`。`cereal` 与 `Boost.PFR` 由 CMake 自动拉取。

```bash
# 1. 架构与同步门禁检查
python3 scripts/check_arch.py

# 2. Core 构建（仅解释器，LLVM & Soufflé OFF）与测试
cmake -S compiler --preset core
cmake --build build -j
ctest --test-dir build --output-on-failure -j

# 3. 完整 AOT 构建（LLVM 18 & Soufflé 2.5 ON）与 3-way 差分测试
cmake -S compiler --preset llvm
cmake --build build-llvm -j
ctest --test-dir build-llvm --output-on-failure -j

# 4. ASan / UBSan 构建与测试
cmake -S compiler --preset asan -DCMAKE_CXX_COMPILER=clang++-18
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure -j
```

### 运行与编译示例

```bash
# 使用 Layer 1 解释运行目标程序
./build/lang lib/std/start.lang lib/std/run.lang tests/layer1/test_functions.lang

# 打包解释器 Stub 独立可执行文件
./build/lang lib/std/start.lang lib/std/build.lang tests/test_pack_exe.lang ./build/pack_exe
./build/pack_exe hello

# 使用 LLVM AOT 编译并链接为原生二进制
./build-llvm/lang lib/std/start.lang lib/std/build_llvm.lang tests/test_pack_exe.lang ./build-llvm/pack_exe.o
g++ ./build-llvm/pack_exe.o ./build-llvm/liblang_aot_rt.a ./build-llvm/liblang_rt_core.a -lffi -ldl -o ./build-llvm/pack_exe_aot
./build-llvm/pack_exe_aot hello

# 运行 LLVM AOT 基准测试
python3 scripts/run_bench.py --build-dir build-llvm --runs 5 --markdown
```

## 工程约定与协作规范

详细架构不变量、模块依赖边界与提交流程见 [AGENTS.md](AGENTS.md)，核心原则如下：

1. **Prototype 优先，AST 仅作薄胶水**
   - 在 `lib/std/syntax/` 编写语法处理器时，纯运行时逻辑一律写成 `Prototype` 并通过 `ast.value` 提升，AST 构造仅保留最薄胶水层。
2. **单一事实来源（SSOT）+ RFC / ADR**
   - Core 契约以 [std/design/CORE_SPEC.md](std/design/CORE_SPEC.md) 为准，静态分析以 [std/design/STATIC_ANALYSIS.md](std/design/STATIC_ANALYSIS.md) 为准，重大架构演进记录于 [std/design/adr/](std/design/adr/) 与 [std/design/rfcs/](std/design/rfcs/)。
3. **垂直切片与多后端差分测试**
   - `scripts/run_diff_test.py` 对同一份 Layer 1 用例对比纯解释器、优化+解释器与 LLVM AOT 三条路径的可观测行为，确保语义一致。
4. **GitHub 工作流与 CI**
   - 通过 **GitHub Actions CI**（`.github/workflows/ci.yaml`）在每次推送/PR 时自动运行 Core、ASan/UBSan、LLVM+Soufflé 3-way 差分测试、架构门禁（`check_arch.py`）、`jscpd` 与 `clang-tidy`。
