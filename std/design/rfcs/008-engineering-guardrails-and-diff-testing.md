# RFC-008: 工程护栏体系加固与多后端差分测试矩阵

- **状态**：Accepted（分两阶段实施）
- **日期**：2026-12-09
- **关联文档**：`AGENTS.md`、`scripts/check_arch.py`、`.github/workflows/ci.yaml`、`compiler/CMakeLists.txt`

---

## 1. 动机与设计原则

Lang 当前已经具备较强的工程基线：四层静态库模块边界、`scripts/check_arch.py`（DAG 校验、Soufflé `.output` 消费、文件行数上限）、`.jscpd.json`、`LlvmBackend` 内的 `llvm::verifyModule`，以及 Core / LLVM+Soufflé 双配置 CI。

但在引入激进部分求值（`AstConstProp` + `AstInline` + Soufflé 0-CFA）与多后端（Tree-Walking Evaluator + LLVM AOT）之后，随着项目更多采用人机协作迭代，现有防线暴露出五个结构性缺口：

1. **缺乏底层内存与未定义行为（UB）门禁**：项目大量使用手写低层机制（`VirtualStack` mmap 线性栈、`FrameStack` 裸指针布局、C++20 协程对称转移、`libffi`、`AotBridge`），但 CMake 与 CI 均未接入 ASan/UBSan，悬垂指针与对齐/UB 问题只能靠人工审查发现。
2. **多后端缺少统一的语义等价护栏**：`.github/workflows/ci.yaml` 中 LLVM AOT 端到端测试采用硬编码 bash 白名单（仅覆盖 6 个用例），未收编进 CTest，也未建立“纯解释器 vs. 优化后解释器 vs. LLVM AOT”的自动差分比对。
3. **跨语言魔数与编译告警仍靠人肉维护**：`compiler/analysis/static_analysis.dl` 中的 `K_THIS .. K_MOVE` 宏依赖人工与 `compiler/ast/Ast.h` 的 `BuiltinKind` 同步；CI 未开启 `-Werror`，新增警告容易悄然累积。
4. **局部膨胀与历史噪点污染上下文**：`compiler/archive/`（含旧版 AST/Parser 代码及二进制产物 `front_end.exe`、`main.o`）与根目录 `Kaleidoscope/` 仍留在主树中，干扰代码检索与 AI 上下文；`AGENTS.md` 中的 ADR 列表已滞后于 `std/design/adr/`。
5. **反 Slop 协作约束尚未制度化**：跨模块重构前缺少强制性的“删除清单与设计闸门”，测试通过后缺少“纯减法 diff 审计”步骤。

### 核心原则

- **确定性机器门禁 > 人工自觉**：凡能用编译期检查、Python 校验脚本或 CTest 断言锁死的约束，不靠口头约定。
- **高信噪比优先**：只引入误报率极低、维护成本可控的护栏，拒绝为了形式完整引入重型噪音工具。
- **不污染 `lib/std/`**：所有纯测试驱动脚本（如优化路径解释器入口）严格归属 `tests/`，保持 `lib/std/` 仅承载标准库与正式工具链入口。

---

## 2. 显式非目标（Non-Goals）

以下能力经评估在当前阶段投入产出比偏低或会引入维护噪音，**明确不纳入本 RFC**：

1. **不开启 `-Wswitch-enum`**：`compiler/backend/LlvmBackend.cpp` 中包含对 LLVM 巨型枚举（`triple.getArch()`、`triple.getObjectFormat()`）的 `switch`。强制 `-Wswitch-enum` 会迫使编写大量无关 `case` 或局部 pragma。GCC/Clang 在 `-Wall` 下默认已启用 `-Wswitch`（无 `default:` 时漏枚举值即告警），配合 CI `-Werror` 已足够覆盖 `BuiltinKind` 等内部枚举。
2. **暂不构建随机 Core AST Property-based 生成器**：Lang Core AST 具有严格的隐式结构不变量（Frame 作用域、槽位生命周期、`Prototype`/`Shape` 匹配、协程深度），维护一套既合法又有测试价值的随机 AST 生成器成本过高。现阶段由多后端差分测试承担语义等价回归职责。
3. **不做基于耗时的 CI 红灯门禁**：GitHub Actions 共享 runner 的 CPU 抖动通常在 ±10%–25%，对耗时设硬阈值会导致频繁假阳性失败。Benchmark 接入 CI 仅用于**产出可视化数据面板（`$GITHUB_STEP_SUMMARY`）**与校验正确性（退出码 `== 0`），不以耗时波动阻断合并。

---

## 3. Phase 1（PR A）：清理、静态护栏与开发基线

PR A **不改动任何编译器运行时或代码生成逻辑**，仅涉及死代码清理、静态校验脚本、构建预设、协作规范与基准报告脚本。

### 3.1 历史噪点清理

- 删除 `compiler/archive/` 整个目录（含旧版 `Expression.h`/`Object.h`/`Parser.cpp`、`peg_parser/` 及 `sample/front_end.exe`、`sample/main.o` 等编译产物）。
- 删除根目录 `Kaleidoscope/`（早期 LLVM 教程参考代码，历史版本均由 git 完整保留）。

### 3.2 `scripts/check_arch.py` 升级

保持零第三方依赖与毫秒级执行速度，在现有 5 项检查基础上新增 2 项（不引入特判 allowlist，也不手写 C++ 词法扫描器去检查单函数行数）：

1. **`BuiltinKind` <-> `static_analysis.dl` 魔数同步校验**：
   - 解析 `compiler/ast/Ast.h` 中 `enum class BuiltinKind` 的声明顺序（`0..N-1`）；
   - 解析 `compiler/analysis/static_analysis.dl` 中的 `#define K_<NAME> <ID>`；
   - 断言数量、名称映射与整数编号 1-to-1 一致，缺项、多项或错位立即失败。
2. **ADR 索引防漂移校验**：
   - 扫描 `std/design/adr/*.md`，校验每个 ADR 文件均已在 `AGENTS.md` 中链接引用，防止架构决策与导航文档脱节。

### 3.3 `AGENTS.md` 与 PR Template 更新

- **`AGENTS.md`**：
  - 补全 ADR 索引（`0003`、`0004`、`0005`）并更新 `compiler/opt/` 描述（补入 `AstConstProp`）。
  - 在 `Non-Negotiable Engineering Invariants` 中新增两条协作约束：
    - **Design Gate before coding**：涉及跨模块改动、状态归属调整或新增核心原语时，先确认“删除清单 + 受影响不变量 + 最小独立切片”再写实现代码。
    - **Subtraction Pass before PR**：测试全绿后、提交 PR 前必须做一轮纯减法 diff 审计，清除为凑通功能而引入的临时状态、多余包装层和死分支。
- **`.github/pull_request_template.md`**：增加“减法审计（记录删除的旧状态/旧抽象，或确认已完成纯减法 diff pass）”核对项。

### 3.4 `CMakePresets.json` 与增量 `clang-tidy`

- `compiler/` 目录新增 `CMakePresets.json`（统一开启 `CMAKE_EXPORT_COMPILE_COMMANDS=ON`），收敛 `AGENTS.md` 与 CI 中重复手写的 CMake 参数：
  - `core`：`RelWithDebInfo`，`LANG_ENABLE_LLVM=OFF`，`LANG_ENABLE_SOUFFLE=OFF`
  - `llvm`：`RelWithDebInfo`，`LANG_ENABLE_LLVM=ON`，`LANG_ENABLE_SOUFFLE=ON`
  - `asan`：`RelWithDebInfo`，`LANG_ENABLE_SANITIZERS=ON`，`LANG_ENABLE_LLVM=OFF`，`LANG_ENABLE_SOUFFLE=OFF`（在 PR B 补齐 CMake 选项后生效）
- 根目录新增克制的 `.clang-tidy`：
  - 仅启用高信噪比检查：`bugprone-*`（排除 `bugprone-easily-swappable-parameters`）、`clang-analyzer-*`、`misc-unused-*`、`performance-unnecessary-copy-initialization`。
  - 排除第三方依赖、生成目录（`generated/`）及 Soufflé 生成代码。
- CI 中仅针对 PR diff 改动行运行 `git-clang-tidy-18`（增量扫描，避免触发存量代码噪音）。

### 3.5 Benchmark 驱动与 CI Summary 报告（`scripts/run_bench.py`）

- 将 `tests/benchmarks/` 下已有用例（`bench_loop.lang`、`bench_calls.lang`、`bench_mem_struct.lang` 与 `bench_cpp.cpp`）统一脚本化：
  - 调用 `lib/std/build_llvm.lang` 编译为 `.o` 并链接 `liblang_aot_rt.a` + `liblang_rt_core.a`；
  - 以 `-O2` 编译 `bench_cpp.cpp`；
  - 每个用例运行 N 轮（默认 5 轮），校验退出码为 0，计算中位数耗时与 Lang AOT / C++ 倍率。
- **CI 集成方式（可直观看数据、不因抖动误报）**：
  - 在 `build-and-test-llvm` job 末尾复用已构建好的 `lang` 与静态库，执行 `python3 scripts/run_bench.py --markdown >> "$GITHUB_STEP_SUMMARY"`；
  - 每次 push / PR 在 GitHub Actions 页面的 Summary 中直接渲染 Markdown 对比表格（用例、Lang AOT 中位数、C++ `-O2` 中位数、倍率）；
  - 仅当编译失败或运行时退出码非 0 时报错，不对耗时波动设红灯阈值。

---

## 4. Phase 2（PR B）：构建安全门禁与三路差分测试矩阵

PR B 在 CMake、CI 与 `tests/` 层建立运行时内存防线与多后端语义等价矩阵。

### 4.1 CMake 选项：`LANG_WERROR` 与 `LANG_ENABLE_SANITIZERS`

在 `compiler/CMakeLists.txt` 新增两个默认 `OFF` 的构建开关（不干扰本地日常调试）：

1. **`LANG_WERROR`（默认 `OFF`，CI 全部 job 打开）**：
   - 仅作用于仓库自写 C++ target（`lang_rt_core`、`lang_interpreter`、`lang_aot_rt`、`lang_compiler`、`lang`、`lang_stub`、`lang_inspect`、`embed_stub` 与单测），跳过 `lang_souffle_analysis` 等生成/第三方 target。
2. **`LANG_ENABLE_SANITIZERS`（默认 `OFF`）**：
   - 为自写 target 及可执行文件附加 `-fsanitize=address,undefined -fno-omit-frame-pointer` 与对应链接参数。

#### 协程对称转移与 ASan 兼容性策略

`compiler/eval/Evaluator.cpp` 依赖 C++20 协程对称转移（尾调用）防止 Layer 1 bootstrap 栈溢出。GCC 在开启 ASan 插桩时可能破坏 `-foptimize-sibling-calls` 的尾调用优化。因此：

- CI 新增独立 `build-and-test-asan` job，明确使用 **`clang++-18`**（`ubuntu-24.04` 原生包，对 C++20 对称转移与 ASan 兼容性更稳）+ `RelWithDebInfo` + `-DLANG_ENABLE_SANITIZERS=ON -DLANG_WERROR=ON`。
- 运行时设置：
  - `ASAN_OPTIONS=detect_stack_use_after_return=0:halt_on_error=1`
  - `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`
- **存量问题止损规则**：若首次开启 ASan/UBSan 检出局部小 bug（如越界/未初始化/小泄漏），在 PR B 内独立 commit 修复；若检出跨模块结构性问题，先登记 GitHub Issue 并临时隔离对应单测，防止 PR B 范围失控。

### 4.2 三路差分测试矩阵（收编进 CTest）

以 **Pure Interpreter（`lib/std/run.lang`）** 作为语义 Oracle，自动化验证优化器与 LLVM 后端不改变程序可观测行为。

#### 1. 测试专用入口：`tests/run_opt.lang`

- **位置**：严格放在 `tests/run_opt.lang`，**不放进 `lib/std/`**。
- **职责**：复用 `lib/std/stage_target.lang` 解析目标程序后，执行与 `lib/std/build_llvm.lang` 相同的 Core AST 收敛优化循环（`inline_small_protos <-> const_propagation`，最多 6 轮），随后交由 `capabilities.backends.interpreter.run` 求值。
- **价值**：无需修改 C++ 代码、无需启用 LLVM/Soufflé，即可在 Core build 中对全部 Layer 1 用例验证优化 pass 的语义保持性。

#### 2. 差分驱动：`scripts/run_diff_test.py`

接收参数：`--lang <bin>`、`--test <file.lang>`、可选 `--aot`（附带 `--cxx`、`--aot-rt`、`--rt-core`、`--work-dir`）：

1. **Path 1（Oracle — Pure Interpreter）**：运行 `lang lib/std/start.lang lib/std/run.lang <test>`，记录 `(rc_interp, stdout_interp, stderr_interp)`，要求 `rc_interp == 0`（除非用例显式声明预期退出码，如 `test_pack_exe.lang` 为 `42`）。
2. **Path 2（Opt + Interpreter）**：运行 `lang lib/std/start.lang tests/run_opt.lang <test>`，断言 `rc_opt == rc_interp` 且 `stdout_opt == stdout_interp`。
3. **Path 3（LLVM AOT，当传入 `--aot` 时）**：
   - 运行 `lang lib/std/start.lang lib/std/build_llvm.lang <test> <work_dir>/<name>.o`；
   - 链接 `liblang_aot_rt.a` + `liblang_rt_core.a` 生成临时可执行文件并运行；
   - 断言 `rc_aot == rc_interp` 且 `stdout_aot == stdout_interp`。
4. 任意路径不一致时，输出清晰的三路 diff（退出码 + stdout/stderr 差异）并返回非零退出码。

#### 3. CTest 注册与显式黑名单机制

在 `compiler/CMakeLists.txt` 中统一注册全部 `tests/layer1/*.lang` 为 `diff_layer1_<name>`：

- **默认全量纳入**：未来往 `tests/layer1/` 添加新用例时，自动同时进入 Interpreter、Opt+Interpreter 与 LLVM AOT 差分测试，不再维护易漏项的 CI bash 白名单。
- **显式 AOT 排除清单（带原因注释）**：
  - `test_control_flow`：使用协程 `#new`/`#resume`，LLVM 后端尚未实现协程 lowering；
  - `test_raii_syntax`：包含协程场景 `#new`，同上。
  - 上述两个用例仍运行 **Path 1 vs. Path 2（Interpreter vs. Opt+Interpreter）** 差分校验，仅跳过 Path 3（AOT）。待未来 LLVM 后端支持协程后删除排除项即可自动接管。
- **精简 `.github/workflows/ci.yaml`**：删除 `build-and-test-llvm` job 中硬编码的 6 个 Layer 1 AOT bash 循环，改由 `ctest --test-dir build --output-on-failure` 统一执行；保留（或一并收编）`test_pack_exe.lang` 传参 `hello` -> exit `42` 端到端验证。

---

## 5. 分阶段实施与验收清单

| 阶段 | 建议分支 | 涵盖项 | 验收命令 |
| :--- | :--- | :--- | :--- |
| **Phase 1 (PR A)** | `chore/arch-guardrails-and-cleanup` | 删除 `compiler/archive/` 与 `Kaleidoscope/`；升级 `check_arch.py`；更新 `AGENTS.md` & PR Template；新增 `CMakePresets.json`、`.clang-tidy`、CI 增量 `git-clang-tidy`、`scripts/run_bench.py`（CI 写 `$GITHUB_STEP_SUMMARY`） | `python3 scripts/check_arch.py`<br>`npx jscpd@4 --config .jscpd.json`<br>`cmake -S compiler --preset core && cmake --build build -j && ctest --test-dir build --output-on-failure`<br>CI Actions Summary 渲染 Benchmark 对比表 |
| **Phase 2 (PR B)** | `ci/sanitizers-and-diff-testing` | CMake `LANG_WERROR` / `LANG_ENABLE_SANITIZERS`；CI 新增 `clang++-18` ASan+UBSan job；新增 `tests/run_opt.lang` 与 `scripts/run_diff_test.py`；CTest 统一三路差分矩阵并精简 `ci.yaml` | Core (`-DLANG_WERROR=ON`) `ctest` 全绿<br>ASan+UBSan (`clang++-18`) `ctest` 全绿<br>LLVM+Soufflé (`-DLANG_WERROR=ON`) `ctest` 全绿 |
