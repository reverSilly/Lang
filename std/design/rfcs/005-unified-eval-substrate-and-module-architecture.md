# RFC-005: 统一求值底座与编译器模块分层架构重构

- **状态**：Implemented（PR #86 / #87 / #88 / PR 4 全部完成）
- **日期**：2026-12-05
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/adr/0003-static-shape-rodata-and-embedded-bc.md`、`std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`、`std/design/rfcs/004-core-ast-constant-propagation.md`
- **关联 Issue**：#85（取代并整合三层边界重构）、#76（`AstConstProp` 部分求值器）、#82（LLVM `-O2` 常量传播与 `PureOps`）

---

## 1. 核心理念：三大“求值器”共享同一套求值底座

Lang 编译器里存在三个不同阶段的“求值器”：
1. **Interpreter（`eval/`）**：完整动态求值器；
2. **Constant Propagation（`opt/`）**：静态部分求值器（Partial Evaluator）；
3. **LLVM Backend（`backend/` + `aot/`）**：静态编译期求值 + 动态运行期发射的混合求值器。

三者在语义上操作的是**同一套 Core 值与布局体系**（`ShapeLayout`、`ShapeArena`、`FieldMapInline`、`FieldMapArena`、`SymbolPool`、`PrototypeArena`、`PureOps`、`Runtime::Value`、`intern_ast_value` / `reify_ast_value`）。常量传播本质上只是带未知值（`Shaped` / `Top`）的特殊求值器，求值期完全应该直接使用运行期同一套 `ShapeArena` / `ShapeLayout*` / `PureOps` / `Runtime::Value`，求值完毕按需 `reify_ast_value` 写回 AST，而不是平行再造一套值系统。

---

## 2. 现状架构诊断（基于源码实测）

当前 `scripts/check_arch.py` 与 `compiler/CMakeLists.txt` 存在 6 处结构性耦合，直接导致了重复造轮子与构建目标混杂：

```python
# 当前 check_arch.py（存在双向环与职责混杂）：
ALLOWED_DEPS = {
    "utility":  set(),
    "ast":      {"utility"},
    "parser":   {"ast", "utility"},
    "opt":      {"ast", "utility"},                          # 被迫与 runtime 完全隔离
    "analysis": {"ast", "utility"},                          # 被迫重造 ShapeInterner
    "backend":  {"analysis", "ast", "opt", "utility"},
    "runtime":  {"ast", "eval", "utility"},                  # 反向依赖 eval！
    "eval":     {"ast", "backend", "parser", "runtime", "utility"}, # 混杂了纯解释器与宿主机 Capabilities
}
```

逐项定位根因：
1. **`runtime <-> eval` 双向依赖环**：
   - `compiler/runtime/` 下**只有 `AotBridge.cpp`** `#include` 了 `../eval/Evaluator.h` 和 `../eval/CliArgs.h`（`LangRtCtx` 嵌了一个 `Evaluator ev` 来委托 `eval_proto_sync` / `eval_block_sync`）；
   - `runtime/Prototype.h` 仅因 `NativeFn = std::function<Value(Eval::Evaluator&)>` 前向声明了 `Eval::Evaluator`；
   - 其余 `Shape`、`FieldMap`、`FrameStack`、`PureOps`、`Runtime`、`FfiDispatch`、`Prototype.cpp` 均**零 `eval/` 依赖**。
2. **构建目标粗放，`lang_stub` 与 AOT 二进制互相拖带**：
   - `CMakeLists.txt` 只有 `lang_runtime` 与 `lang_compiler` 两个静态库，导致打包解释器 `lang_stub` 白白链接了 `AotBridge.cpp`；
   - AOT 可执行文件因为 `AotBridge.cpp` 委托 `Evaluator`，白白链接了完整解释器 `Evaluator.cpp` 与 `AstCodec` / `cereal`（实际上 AOT 运行期只执行 `LangAotProtoFn` / `FfiProto` / `IntrinsicProto` / `BoundFfiProto`）。
3. **`eval/` 混杂纯解释器与宿主机 Capabilities**：
   - `Evaluator.{h,cpp}` + `CliArgs.{h,cpp}` 是纯目标运行时；
   - `Capabilities.{h,cpp}`、`RuntimeCaps.cpp`（实为编译期 Tier 1 原语安装器，Runtime 本身零 capabilities）、`FfiCaps.cpp`、`CompilerCaps.cpp`、`EmbeddedStub.h` 是宿主机编译期装配层，把 `parser/`、`backend/` 拉进了 `eval/`。
4. **`intern_ast_value` / `reify_ast_value` 放错层级**：
   - 两者（`eval/Evaluator.h:15–16`）只依赖 `Runtime::RuntimeContext` 与 `Ast::AstValue`，根本不碰 `Evaluator`，却放在 `eval/` 中，挡住了 `opt/` 与 `analysis/` 复用。
5. **`Ast::ShapeInterner`（9 内置）与 `Runtime::ShapeArena`（12 内置）完全重复**：
   - `AstInterner.h` 中的 `bootstrap`、`make_struct_auto`、`make_key` 是 `ShapeArena` 的平行重写，只因当年 `ast`/`analysis` 不能依赖 `runtime/ShapeArena`；
   - 同样，因为 `opt` 不能依赖 `runtime`，`AstConstProp` 被迫另起平行值系统与 `try_reify_ast_value`。
6. **`PureOps` 标量冗余 trap 检查 + 宏劈裂 + 命名不清**：
   - `PureOps.cpp:25–58` 在 `sdiv`/`udiv`/`srem`/`urem`/`shl`/`ashr`/`lshr` 中塞了 `if (...) pure_trap(...)`，**阻断 LLVM 把底层标量 intrinsic 翻译为单条机器指令**；
   - `Shape.h` / `FieldMap.h` 被 `#if !defined(LANG_PURE_OPS_BITCODE)` 硬劈成两半；
   - `FieldMap.h:59` 的 `hash_symbol_id(SymbolId)` 只是哈希表桶下标折叠（`sym ^ (sym >> 32)`），却作为顶层自由函数与 `Utility::hash_symbol` 产生歧义；
   - `AotBridge.h` 仍残留不需 `LangRtCtx*` 的 `lang_rt_bytes_at`。

---

## 3. 目标分层架构与严格无环 DAG

### 3.1 模块分层总览（严格有向无环图，零环路）

```text
Level 0: utility/     零依赖底层设施（SymbolHash, SymbolPool, VirtualStack, ScalarOps, Overloaded）
   ▲
Level 1: ast/         纯语法树与跨阶段编解码（Ast, AstCodec, AstPrinter, PackFormat）
   ▲
Level 2: runtime/     统一求值底座（纯值/ABI/Arena/PureOps/跨阶段桥，零 eval/aot/backend 依赖）
         ├── CoreAbi.h             纯 POD ABI 布局（SlotState / PointerLayout / FieldEntry / FieldMapInline / ShapeLayout / Value / shape_field_of）
         ├── PureOps.{h,cpp}       零分支标量指令 + 纯内存原语（双重编入宿主与 embedded_ops.bc）
         ├── FieldMap / Shape / Prototype / FrameStack / FfiDispatch / Runtime
         └── AstValueBridge.{h,cpp} intern_ast_value / reify_ast_value / intern_ast_shape（从 eval/ 迁回）
   ▲
   ├──────────────┬──────────────┬──────────────┬──────────────┐
Level 3:        eval/          opt/         analysis/         aot/          parser/
             (完整求值器)   (部分求值器)    (Soufflé)      (AOT 运行期桥)  (Layer0 PEG)
             Evaluator      AstInline      AstIndex        AotBridge
             CliArgs        AstConstProp   StaticAnalysis  aot_entry
   ▲              ▲              ▲              ▲              ▲
Level 4:      backend/ (LLVM AOT 混合求值器，仅 LANG_USE_LLVM=ON 时构建)
              └── LlvmBackend / LlvmConstTable / LlvmIntrinsics / LlvmStaticFrame / EmbeddedPureOps
   ▲
Level 5:       caps/ (编译期宿主机 Capabilities 装配层，原 eval/*Caps*)
               └── Capabilities / CoreCaps (原 RuntimeCaps) / FfiCaps / CompilerCaps / EmbeddedStub
```

### 3.2 重构后的 `scripts/check_arch.py`

1. **`ALLOWED_DEPS` 升级为严格无环 DAG**（`eval` / `opt` / `analysis` / `aot` 四方平级构建在 `runtime` 之上）：

```python
ALLOWED_DEPS: dict[str, set[str]] = {
    "utility":  set(),
    "ast":      {"utility"},
    "parser":   {"ast", "utility"},
    "runtime":  {"ast", "utility"},                                        # 统一求值底座，零 eval 依赖
    "eval":     {"ast", "runtime", "utility"},                             # 纯 Core 解释器
    "opt":      {"ast", "runtime", "utility"},                             # 部分求值器，直接复用 runtime
    "analysis": {"ast", "runtime", "utility"},                             # Soufflé 分析，直接复用 ShapeArena
    "aot":      {"ast", "runtime", "utility"},                             # AOT 运行期桥（解耦 Evaluator 后零 eval/cereal 依赖）
    "backend":  {"analysis", "aot", "ast", "opt", "runtime", "utility"},   # LLVM AOT 后端
    "caps":     {"ast", "backend", "eval", "opt", "parser", "runtime", "utility"}, # 宿主机 Capabilities
}
```

2. **`check_arch.py` 新增拓扑环检测**：CI 自动对 `ALLOWED_DEPS` 执行 Kahn 拓扑排序断言，永久禁止任何模块间环依赖。

### 3.3 CMake 构建目标拆分（4 个静态库，各取所需）

| CMake Target | 包含模块 | 链接对象 | 依赖边界 |
| :--- | :--- | :--- | :--- |
| **`lang_rt_core`** | `utility` + `runtime`（不含 `AstValueBridge` 时甚至零 `ast`） | 所有执行目标的公共底座 | 零 `eval`、零 `AotBridge`、零 `cereal`、零 `LLVM` |
| **`lang_interpreter`** | `lang_rt_core` + `ast` + `eval/`（`Evaluator` + `CliArgs`） | `lang_stub`（打包解释器） | 零 `AotBridge`、零 `parser` / `caps` / `LLVM` |
| **`lang_aot_rt`** | `lang_rt_core` + `aot/`（`AotBridge` + `aot_entry`） | AOT 编译产出的可执行文件 | 解耦 `AotBridge` 对 `Evaluator` 委托后：**零 `Evaluator`、零 `cereal`、零 `LLVM`** |
| **`lang_compiler`** | `lang_interpreter` + `parser` + `opt` + `analysis` + `backend` + `caps` | `lang`、`lang_inspect` | 完整编译期驱动（可选链接 LLVM / Soufflé） |
| **`embedded_ops.bc`** | `runtime/PureOps.cpp`（依赖 `utility/ScalarOps.h`、`runtime/CoreAbi.h`） | 嵌入 `lang_compiler` | Freestanding LLVM bitcode |

> **AOT 与解释器彻底解耦**：`AotBridge.cpp` 迁至 `compiler/aot/` 后，将 `LangAotProtoFn`、`FfiProto`、`BoundFfiProto`、`IntrinsicProto` 的动态分派直接在 `AotBridge`（或 `runtime/` 共享的 `Prototype` 分派器）完成，不再在 `LangRtCtx` 中嵌入 `Evaluator ev`；AOT 产出的二进制体彻底摆脱解释器与 `cereal` 序列化库。

---

## 4. 关键子系统重构明细

### 4.1 `utility/ScalarOps.h` 与 `runtime/PureOps.{h,cpp}`：零分支、单条 LLVM 指令
- **语义对齐**：Core 的整数/位/浮点/强转/比较 intrinsic 是底层机器运算，直接对应单条 LLVM 指令（`add`/`sdiv`/`shl`/`sext`/`icmp` 等），不应插入任何阻断单指令翻译的运行期检查；
- **`compiler/utility/ScalarOps.h`**（纯头文件、freestanding、零异常、零分支）：
  - 下沉全部标量运算模板，**删除 `sdiv`/`udiv`/`srem`/`urem`/`shl`/`ashr`/`lshr` 中的 `if (...) pure_trap(...)` 检查**，保证 `embedded_ops.bc` 中每个标量函数直接编译为单条 LLVM 指令；
  - 仅在编译期部分求值（`AstConstProp`）折叠常量前由调用方自行规避编译器进程内 C++ UB（如 `b == 0`、`INT_MIN / -1`、`b >= W` 时跳过折叠，保留原指令）。
- **清理 `AotBridge` 中残留的无状态原语**：删除 `lang_rt_bytes_at`（统一走 `lang_bc_bytes_at`）；`lang_bc_shape_field_of` 规范化为 `lang_bc_field`（并对动态 `shape_ptr` 调点加 `NoInline`，解决 #82 IR 膨胀）。

### 4.2 `runtime/CoreAbi.h`：统一 Core POD 布局，消除宏劈裂与命名歧义
- 将 `FieldMap.h` 与 `Shape.h` 中所有四方共享的 POD 布局结构抽入 **`compiler/runtime/CoreAbi.h`**（仅依赖 `<stdint.h>`、`<stddef.h>`）：
  - `SlotState`（`Uninitialized = 0, Live = 1`，用于开放帧 `FieldEntry::state`）；
  - `PointerLayout`（24B 胖指针布局，服务于解释器、LLVM 静/动态帧、`PureOps.bc` 与 `FieldEntry::rel_ptr`）；
  - `FieldEntry`（40B）、`FieldMapInline`（24B）、`ShapeLayout`（40B）、`Value`（16B）与 `shape_field_of`；
- 将 `FieldMap.h:59` 的顶层自由函数 `hash_symbol_id(SymbolId)` 收进 **`FieldMapInline::bucket_index(SymbolId)`**（私有静态方法），消除与 `Utility::hash_symbol` 的命名歧义；
- `PureOps.cpp` 只 `#include "CoreAbi.h"` 与 `"../utility/ScalarOps.h"`；`Shape.h` / `FieldMap.h` 直接 `#include "CoreAbi.h"`，**彻底删除所有 `#if !defined(LANG_PURE_OPS_BITCODE)` 宏块**。

### 4.3 断开 `runtime -> eval` 依赖并拆出 `caps/`
1. **`AotBridge.{h,cpp}` 迁至 `compiler/aot/`**，并移除 `LangRtCtx` 内嵌的 `Evaluator ev`（改为直接按 `PrototypeObject` 分派 `AotProto` / `FfiProto` / `IntrinsicProto`）；`CliArgs` 迁至 `runtime/` 或 `utility/` 供 `eval/` 与 `aot/` 共用。
2. **`intern_ast_value` / `reify_ast_value` / `intern_ast_shape` 迁至 `compiler/runtime/AstValueBridge.{h,cpp}`**，供 `eval/`、`opt/`、`analysis/` 共用。
3. **解除 `Prototype.h` 对 `Eval::Evaluator` 的前向声明**：`NativeFn` 改用 `runtime/` 内定义的轻量宿主接口（如 `NativeEvalHost`），由 `Eval::Evaluator` 实现。
4. **拆出 `compiler/caps/`**：迁入 `Capabilities.{h,cpp}`、**`CoreCaps.cpp`**（原 `RuntimeCaps.cpp`，消除“Runtime 有 capabilities”的命名误导）、`FfiCaps.cpp`、`CompilerCaps.cpp`、`EmbeddedStub.h`。

### 4.4 删除 `Ast::ShapeInterner`，用 `ShapeArena` + 薄映射取代
- 核对 `AstInterner.h` 与 `AstIndex.cpp`：`Ast::ShapeInterner`（~130 行）的 `bootstrap`、`make_struct_auto`、`make_key` 完全是 `Runtime::ShapeArena` 的重复实现；
- 重构后 **`AstIndex` 迁入 `analysis/`**（或依赖 `runtime/`），直接持有 `Runtime::ShapeArena` + `Utility::SymbolPool` 并调用 `Runtime::intern_ast_shape`：
  - 只需维护一个 **~15 行的双向表**（`unordered_map<uint64_t, int32_t>` + `vector<uint64_t>`，预编号 12 个内置 `.rodata` `ShapeLayout*` 为 `1..12`）给 Soufflé Datalog 提供稠密 `int32_t` ID；
  - **直接删除 `Ast::ShapeInterner`**，彻底根治 9 vs 12 内置 Shape 分裂；`AstInterner.h` 中仅保留 `intrinsic_spec_key` / `ast_value_key` 等纯键工具（或并入 `AstIndex`）。

---

## 5. 对 RFC-004（`AstConstProp` 部分求值器）的直接简化

RFC-005 落地后，`opt/AstConstProp` 直接依赖 `runtime/`，升级为真正的**部分求值器**：

- **求值期直接持有轻量 `Runtime::RuntimeContext`**（复用 `ShapeArena`、`SymbolPool`、`FieldMapArena`、`PrototypeArena`、`VirtualStack`）；
- **`AbstractValue` 彻底简化**：
  - `Bottom`（不可达）
  - `Concrete(Runtime::Value)`（所有编译期已知值——`RawBytes`、`Symbol`、`Prototype`、`Pointer(Shape)`、`FieldMap`、闭合 `Struct`——**100% 是真实的 `Runtime::Value`**，零 `ShapeField` 模拟、零 `PrototypeValue` 包装）
  - `SymbolicSlot(frame_id, slot_id, field_path)` / `SymbolicFrame(frame_id)`（仅用于尚未闭合的开放帧/槽相对地址）
  - `Shaped(const Runtime::ShapeLayout*, optional lazy fields)`（仅知 `ShapeLayout*` 或部分字段已知）
  - `Top`（连 `ShapeLayout*` 都未知）
- **100% 复用运行期实现**：
  - 全部 37 个标量运算、`EqBytes`、`#field`（`shape_field_of`）、全部 7 个 `FieldMap*`（**含 `FieldMapInsert` 和 `InternShape`**）、全部 `Symbol*` / `Bytes*` 均直接调用 `PureOps` + `RuntimeContext`；
  - **Phase 2 落盘直接调用 `Runtime::reify_ast_value(rt, val)`**，彻底删除手写的 `try_reify_ast_value`。

---

## 6. 分阶段实施路线（每步独立 PR、CI 全绿）

| 阶段 | 改动范围 | 核心收益 |
| :--- | :--- | :--- |
| **Phase 1** | 抽出 `runtime/CoreAbi.h` + `utility/ScalarOps.h`，收拢 `FieldMapInline::bucket_index`，清理 `PureOps.cpp` 标量 trap 分支与 `LANG_PURE_OPS_BITCODE` 宏 | 消除宏劈裂；LLVM 标量 intrinsic 直译单条指令；核对现有除零/移位单测 |
| **Phase 2** | 迁出 `compiler/aot/AotBridge.*`（解耦 `Evaluator` 委托）、迁入 `runtime/AstValueBridge.*`、解耦 `Prototype.h` 的 `NativeFn`、拆出 `compiler/caps/`（`RuntimeCaps` → `CoreCaps`）、拆分 4 个 CMake 目标并更新 `scripts/check_arch.py`（加环检测） | 彻底消灭 `runtime <-> eval` 环；`lang_stub` 零 `AotBridge`，AOT 二进制零解释器与 `cereal`；确立 `opt/analysis -> runtime` 合法依赖 |
| **Phase 3** | 删除 `Ast::ShapeInterner`，`AstIndex` 迁入 `analysis/` 改用 `ShapeArena` + 薄 `shape_addr <-> int32_t` 映射（12 内置统一），解耦 `AstPrinter`（PR #88）；同步按新底座精简 RFC-004 文档（`AstConstProp` 实现归属 RFC-004 / #76） | 消除两套 Shape 去重与 9 vs 12 分裂；为 RFC-004 铺平零平行轮子的部分求值底座 |
| **Phase 4** | 删除 `lang_rt_bytes_at`（统一走 `lang_bc_bytes_at_val`）与 `lang_rt_field`，`lang_bc_shape_field_of` 规范化为 `lang_bc_field` 并对动态 `shape_ptr` 调点加 `NoInline`，同时为 `rt_fn` 补齐 LLVM 函数属性（`nounwind` / `noreturn` / `memory(read)` / `noalias`）（#82） | 消除动态查表 4× CGSCC 膨胀，释放 LLVM `-O2` GVN / LICM / DSE 优化 |

---

## 7. 验收标准
1. `scripts/check_arch.py` 通过（含新增的无环 DAG 拓扑校验）；
2. 4 个 CMake 库目标边界清晰：`lang_stub` 零 `AotBridge`，AOT 二进制零 `Evaluator` / `cereal` / `LLVM`；
3. `Ast::ShapeInterner` 彻底移除，全局唯一 `ShapeArena`（12 个内置 Shape）；
4. 全部 C++ 单测、Layer 1 解释器 E2E 与 Layer 1 LLVM AOT E2E 100% 通过；
5. `embedded_ops.bc` 中 `lang_bc_sdiv_i64` / `lang_bc_shl_i64` 等确认编译为单条 LLVM 指令（无 `lang_rt_trap` 分支）。
