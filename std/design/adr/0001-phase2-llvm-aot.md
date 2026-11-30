# ADR-0001: Phase 2 LLVM AOT 后端架构与渐进实现路线

- **状态**：Accepted（已定稿）
- **日期**：2026-11-30
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/archive/11-phase2-static-analysis.md`
- **前置基线**：冻结的 Phase 1 Core（4 种 AST 节点 / 21 个 Builtin / 两态槽）、统一后端契约 `emit({ ast, options? }) -> Artifact`（PR #24）、零前端依赖的 `lang_runtime` 静态库

---

## 1. 背景与目标

Phase 1 已通过 C++23 解释器、自举 Layer 1 标准库、声明式 FFI 与独立打包工具链验证了 Lang 的核心语义。Phase 2 的目标是在**不破坏 Core 极简边界、零 Layer 1 语法假设**的前提下，引入原生 AOT 编译后端 `capabilities.backends.llvm.emit`，将同一棵环境无关的 Standalone `Ast` 降级为原生目标文件（`.o`）或 LLVM IR（`.ll`），并满足：

1. **语义 100% 等价**：任意合法的 Lang 程序经 `backends.llvm.emit` 编译运行的结果，必须与 `backends.interpreter.run` 完全一致。
2. **真 AOT 性能收益**：通过静态分析将局部无逃逸的动态帧、单态 `Prototype` 调用、常量 `Shape`/`Symbol` 分发消除为零开销 LLVM 寄存器与原生指令，避免沦为“展开解释器循环”的伪 AOT。
3. **渐进可验证交付**：避免“一次性写完重型分析器与后端才能跑通 Hello World”，保证每个垂直切片都能产出可运行、可回归的原生二进制。

---

## 2. 核心架构决策

### 决策 1：直接链接 `libLLVM` C++ API（拒绝手写 `.ll` 文本 + 外部 `clang`）
- **做法**：在 CMake 中以可选开关 `-DLANG_ENABLE_LLVM=ON` 接入 `find_package(LLVM)`（不启用时不影响 Phase 1 构建），使用 `llvm::IRBuilder`、`llvm::verifyModule`、`llvm::PassBuilder` 与 `llvm::TargetMachine` 直接在内存中生成 LLVM IR（`options.kind = ir`）与目标文件字节（`options.kind = object`）。
- **理由**：
  - 手写 `.ll` 文本相当于引入额外且脆弱的抽象层，缺乏编译期 IR 类型校验，且强依赖外部 `clang`/`llc` 进程，违背 `emit -> Artifact` 纯函数产出二进制的契约。
  - `libLLVM` 一次打通 `ir`（`module->print`）和 `object`（内存 `raw_svector_ostream`），并直接复用 LLVM `O0..O3` 优化管线（`SROA`、`mem2reg`、`InstCombine`、`GVN`、`SCCP`）。
- **链接职责**：`llvm.emit` 产出 `kind = object`（`.o` 字节）并在 `Artifact.meta.link_libs` 中声明从 `FfiExternVal` 收集的外部库依赖；最终链接为可执行文件交由 `lib/std/build.lang` 编排（初期调系统 `cc`/`ld`，后续按需嵌入 `lld`）。

### 决策 2：Hybrid 混合执行模型（静态快路径 + `lang_runtime` 兜底）
- **做法**：
  - 静态分析已证明的局部（无逃逸帧、单态 `Prototype`、常量 `Shape`/`Symbol`、`IntrinsicVal`、标量 `FfiExternVal`）→ 直接生成纯 LLVM `alloca`/GEP/直调/硬件指令。
  - 静态分析无法证明的局部（运行期动态键 `#field(p, dyn_sym)`、`field_map.*` 泛型反射、`shapes.intern_shape` 动态拼装结构体、多态 `Prototype` 集合、动态逃逸协程）→ 自动降级调用静态链接进目标二进制的 `lang_runtime` 薄 C ABI 桥接函数（`lang_rt_*`）。
- **理由**：Lang 的核心表达力依赖一等 `Shape`、透明反射与一等 `Prototype`。若采用“纯静态严格拒绝”，大量合法特性（如多态闭包集合、`mem.lang` 反射、动态结构体）将无法编译，破坏解释器与 AOT 语义等价。Hybrid 模型让所有现有 Layer 1 测试从 Slice 0 起即可 100% 编译通过，后续优化只需持续把热路径从慢路径推向快路径。

### 决策 3：外置声明式求解器选用 Soufflé（Datalog 编译为 C++ 嵌入）
- **前提**：求解器是**与 `libLLVM` 协同工作**的。代数化简、常量折叠、ZST 剥离、寄存器提升、死分支消除已由 LLVM 承担；求解器唯一且关键的职责是计算 LLVM 看不懂的 **Lang Core 层静态事实**（逃逸/静态帧、`Prototype` 指向集合、`Shape`/`Symbol` 常量流向）。
- **选用 [Soufflé](https://souffle-lang.github.io/) 的理由**：
  - **能力 100% 互补、零重叠**：专精全程序指针分析、逃逸分析、调用图与不动点事实计算，只产出只读事实表喂给 LLVM Codegen，不做多余的 AST 重写。
  - **纯 C++ 同生态、零运行期进程依赖**：构建期通过 `souffle -g` 将 `.dl` 规则编译为纯 C++ 源码直接编入 `lang_compiler`，运行期通过 `souffle::ProgramFactory` 在内存中直接灌入/读取 `Relation`，无外部进程、无文本序列化、无跨语言 FFI。
  - **规则可扩展**：新增分析能力只需追加声明式 `.dl` 规则，不污染 C++ 求解引擎。
- **暂不选用 [egglog](https://github.com/egraphs-good/egglog) 的理由**：egglog 的核心强项（E-Graph 代数等价重写）与 LLVM `InstCombine`/`GVN` 重叠度高；面对带可变槽位副作用（`#write`/`#drop`/循环）的 AST 容易出现图膨胀与 extraction 难题；且 Rust 生态接入 C++23 CMake 需额外引入 Cargo/FFI 工具链或外部进程。

### 决策 4：整程序单 `.o` 与进程唯一 Runtime 链接模型
- **整程序单 `.o`（Phase 2 默认）**：Lang 的模块与标准库在编译期已全部 stage 进同一棵 Standalone `Ast`，因此一次编译产出唯一一个用户 `app.o`，天然为 Soufflé 提供全程序分析视图；不引入 C/C++ 式头文件与前向声明分离编译。未来若项目规模增长需要多核并行 LLVM 后端，可在进入 LLVM 前按函数图自动切分 `codegen-units`（参考 Rust CGU），对语言语义保持透明。
- **进程唯一 Runtime**：
  - `app.o` 本身不包含 runtime，仅保留对 `lang_rt_*` 的未定义外部符号引用（`UND`）并导出入口符号 `lang_user_main`。
  - 最终链接可执行文件时链入**唯一一份** `liblang_aot_entry.a`（提供唯一 C `main` 壳，初始化全局唯一 `RuntimeContext`、注入 `args`、调用 `lang_user_main`、提取退出码）与 `liblang_runtime.a`。若程序未引用任何 `lang_rt_*`，链接器按需裁剪静态库即可得到零 runtime 体积的纯原生二进制。
  - 未来若支持将 Lang 编为多 `.so` 共享库在同进程加载，则改为动态链接唯一的 `liblang_runtime.so` 保证全局唯一 `ShapeArena`/`SymbolPool`（Phase 2 暂不实现）。

---

## 3. 三段式管线与边界契约

```text
Standalone Ast (Core IR)
   │
   ├─► [1. Fact Extractor (~150 LOC C++)] ──► 输入事实 (EDB: Bind, Drop, Field, Block, Eval, ...)
   │                                                │
   │                                                ▼
   │                                     [2. Soufflé Datalog Solver (C++ 嵌入)]
   │                                                │
   │                                                ▼
   │                                        推导结论 (IDB: StaticFrame, EvalTargets, SlotShape, ...)
   │                                                │
   └───────────────────────────┬────────────────────┘
                               ▼
                 [3. LlvmCodegen (AST + IDB -> llvm::Module) + PassBuilder]
                   ├─ 静态已证明 ──► 原生 LLVM IR (alloca / GEP / direct call / intrinsic / C ABI call)
                   └─ 动态未证明 ──► Hybrid 桥接 (call @lang_rt_* 链接 lang_runtime)
                               │
                               ▼
                   Artifact { kind, format, target, meta: { entry, link_libs }, bytes }
```

### 3.1 后端 Capability 接口（开放可扩展约定）
仅冻结最小不变量：**后端消费 `ast` + 可选开放结构体 `options`，纯内存返回 `Artifact`，不执行磁盘 IO 与权限副作用**。首批约定字段如下，后续可按需无破坏扩展（如 `shared_lib`/`static_lib`/`bitcode`/`asm`、`entry_mode`、`debug_info`、`target_cpu`、`link_flags` 等）：

```lang
capabilities.backends.llvm.emit({
    ast     := <AstHandle> ;
    options := {                         ! 可选，开放结构体，缺省走后端默认 !
        kind      := object ;            ! 首批支持: ir | object（未来可扩展） !
        opt_level := O2 ;                ! 首批支持: O0 | O1 | O2 | O3 !
        target    := { arch := ... ; os := ... ; abi := ... }  ! 缺省宿主平台 !
    }
}) -> Artifact
```
- `kind = ir`：`format = llvm_ir`，`bytes` 为可读 `.ll` 文本。
- `kind = object`：`format = elf | macho | pe`，`bytes` 为目标平台 `.o`/`.obj` 字节；`meta.link_libs` 记录从 `FfiExternVal` 收集的外部库名（去重）。

### 3.2 Lang Core 概念到 Object File（`.o`）的映射

| Lang Core 概念 | 静态快路径（已证明）→ `.o` 表示 | Hybrid 兜底（未证明）→ `.o` 表示 |
| :--- | :--- | :--- |
| **`Prototype`（`AstProto`）** | `.text` 中的内部原生函数（单态时直接内联消失） | `.text` 中的统一 thunk 函数，运行时注册进 `PrototypeArena` |
| **`#block`（栈帧）** | 函数栈帧上的 LLVM `alloca`（经 `SROA`/`mem2reg` 进寄存器，零 `.o` 符号） | `call @lang_rt_push_frame` / `lang_rt_close_flatten` |
| **`#field(p, sym)`** | 单条常量偏移指针算术（`GEP` / `lea`） | `call @lang_rt_field(ctx, ptr, sym_id)` |
| **`RawBytes` / 常量 Struct** | `.rodata` 只读数据段中的静态字节 | 同 `.rodata` |
| **`Symbol` / `Shape` 常量** | 仅作静态字段名/静态布局时编译期消失；作为运行期值时存 `.rodata` 描述表，启动时驻留进唯一 Arena 并缓存在 `.bss` | 同左 |
| **`IntrinsicVal`** | `.text` 中的单条原生 CPU 指令（`add`/`mul`/`icmp` 等） | 恒为静态，无需兜底 |
| **`FfiExternVal`（标量）** | 符号表中的 `UND <sym>` + `.text` 中的直接原生 C ABI `call`（零 `libffi`、零 wrapper） | 作为一等 `Prototype` 动态调用时生成 `.text` 薄 thunk wrapper，依然走原生 `call` |
| **`FfiExternVal`（按值 C Struct）** | 初期复用 Hybrid `lang_rt_ffi_call`（走 `libffi` 保证跨平台 SysV/Win64 struct ABI 精确），后续按需补平台 struct lowering | 同左 |
| **`FfiBindPtrVal`** | `.text` 中的原生间接函数指针调用（`call rax`，零 `libffi`） | 同左 |
| **顶层程序入口** | `.text` 中导出的 `lang_user_main` 符号 | 同左 |

### 3.3 Facts 接口草图（输入事实 EDB / 推导结论 IDB）
- **输入事实（EDB）**：
  - 结构与控制流：`ExprSeq(id, idx, child)`、`ExprBlock(id, proto_id, is_mut)`、`ExprBranch(id, cond, t_proto, e_proto)`、`ExprEval(id, proto_expr)`、`ExprBreak(id, val)`
  - 槽与字段：`ExprAllocVal(id, val, is_mut)`、`ExprBind(id, sym_expr, ptr_expr)`、`ExprDrop(id, ptr_expr)`、`ExprField(id, base, sym_expr)`、`ExprDeref(id, ptr)`、`ExprWrite(id, dst, val)`、`ExprShape(id, val)`
  - 常量与原语：`ConstSym(id, sym_name)`、`ConstShape(id, shape_id)`、`ConstProto(id, proto_id)`、`ConstIntrinsic(id, op_id)`、`ConstFfiExtern(id, lib, name, abi_id)`
- **推导结论（IDB）**：
  - `StaticFrame(block_id)`：该 `#block` 帧指针不逃逸且所有 `#field` 键均为常量 `Symbol` → 可降级为静态 LLVM struct `alloca`。
  - `EvalTarget(eval_id, proto_id)`：每个 `#evaluate` 点可能流到的候选 `Prototype` 集合（基数为 1 即单态直调/内联）。
  - `ExprConstShape(expr_id, shape_id)` / `ExprConstSym(expr_id, sym_name)`：常量 `Shape`/`Symbol` 流向，驱动 `ops.lang` / `p_smart_bind` / `fn_lookup_sym` 死分支折叠。

---

## 4. 渐进垂直切片路线

| 阶段 | 范围与交付物 | 验收标准 |
| :--- | :--- | :--- |
| **Slice 0：LLVM + Hybrid 骨架** | 接入 CMake `-DLANG_ENABLE_LLVM=ON`、`capabilities.backends.llvm.emit`（`ir` / `object`）、薄 `lang_rt_*` C ABI 桥接与 `liblang_aot_entry.a`、空事实求解器桩；实现 `IntrinsicVal` 与标量 `FfiExternVal` 原生降级。 | `test_literals`、`test_pack_exe` 经 `llvm.emit(object)` + 系统链接器产出原生二进制并退出码正确；`kind = ir` 输出通过 `verifyModule`。 |
| **Slice 1：Soufflé 接入与静态帧消除** | CMake 集成 `souffle -g`、实现 `Ast -> EDB` 导出器与首版 `.dl` 规则（`StaticFrame`、`ExprConstSym`、`ExprConstShape`）。 | `test_literals`、`test_ops` 核心热循环消除动态 `FieldMap`，生成的 `.ll` IR 中可见原生 `add`/`icmp` 与静态 `alloca`/`SROA` 寄存器。 |
| **Slice 2：`Prototype` 去虚化与特化** | 扩展 `.dl` 指向分析求出 `EvalTarget`，支持单态直调/内联与小集合 `switch` 分派；折叠 `p_smart_bind` 与 `fn_lookup_sym` 首帧快路径。 | `test_functions`、`test_tuples`、`test_raii_syntax` 大部分调用转为原生直接调用，实测运行耗时相对 Phase 1 解释器提升 1–2 个数量级。 |
| **Slice 3：协程原生化与链接体验** | 评估对局部协程降级至 `llvm.coro.*`（逃逸协程继续走 Hybrid 兜底）；在 `build.lang` 中补齐 `.o` 自动链接（或按需嵌入 `lld`）。 | 全部 Layer 1 回归套件在 `llvm` 后端下 100% 绿灯。 |

---

## 5. 影响与风险控制

1. **构建与 CI 依赖**：CI 新增 `llvm-18-dev`（以及 Slice 1 起的 `souffle`）；通过 `-DLANG_ENABLE_LLVM=OFF` 默认/可选开关保持 Phase 1 纯 C++23 极简构建能力不被破坏。
2. **调试可控性**：`options.kind = ir` 可随时 dump 任意阶段的 `.ll` 文本，配合 Soufflé 输出的 IDB 事实表，静态分析误判与 IR 生成问题可完全隔离定位。
3. **不反向污染 Core**：严禁为迎合 LLVM 而在 `Layer0.cpp`、`CORE_SPEC.md` 或 `Ast.h` 中引入面向 Layer 1 语法的特化节点。
