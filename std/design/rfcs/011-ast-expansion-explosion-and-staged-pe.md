# RFC-011: 消除 AST 展开爆炸与发散——Stdlib 预优化、外部根环境与递归断路器

* **状态**：Draft

* **日期**：2026-12-22

* **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/rfcs/004-core-ast-constant-propagation.md`、`std/design/rfcs/005-unified-eval-substrate-and-module-architecture.md`、`std/design/rfcs/006-constprop-driven-static-analysis-and-codegen.md`、`std/design/rfcs/007-proto-desc-and-explicit-instantiation.md`、`std/design/rfcs/009-escape-analysis-and-dead-slot-elimination.md`、`std/design/rfcs/010-constprop-soundness-and-pass-contract.md`

## 1. 问题陈述与实测证据

在 `master`（`67648c0`，RFC-010 合并后）上对三项基准测试运行默认预算（`opt_round < 6`、`max_body_nodes = 256`、`max_added_nodes = 8,192`）与最大预算（`opt_round < 64`、`max_body_nodes = 10^6`、`max_added_nodes = 10^8`、`kMaxConstUnroll = 1024`），实测结果如下：

| Benchmark | 默认预算运行 | 默认 `.o` / 函数数 | 默认动态帧 vs 静态帧 | 最大预算编译与峰值 | 最大预算最终状态 | 
| ----- | ----- | ----- | ----- | ----- | ----- | 
| `empty.lang` | 1.02–1.33 ms | 23.9 KB / 1 | — | — | 启动地板（\~1 ms） | 
| `bench_loop` | 197–219 ms | 4.98 MB / 2,762 | 134,426 动态 vs 5 静态 | 184–197 s，RSS 3.27 GB；第 15 轮峰值 **1,527,847 exprs / 60,414 protos** | 第 51 轮坍缩至 **5,684 exprs / 162 protos**，8/8 静态帧，运行 **0.98 ms**（循环被编译期全折叠） | 
| `bench_calls` | 540–569 ms | 4.07 MB / 2,404 | 200,437 动态 vs 22 静态 | **>300 s 超时**，RSS 2.52 GB；第 31 轮 **1,456,577 exprs / 55,930 protos** | **单调发散不收敛**，无产物 | 
| `bench_mem_struct` | 226–240 ms | 3.82 MB / 2,243 | 64,606 动态 vs 5 静态 | **>300 s 超时**，RSS 2.19 GB；第 36 轮 **1,231,532 exprs / 45,843 protos** | **单调发散不收敛**（即使 `max_inline_depth = 1` 仍在 31 轮达 499,638 exprs / 21,490 protos 超时） | 

核心结论：

1. **优化方向本身成立，代价失控**：`bench_loop` 放开预算后从 281 帧仅 5 静态（197 ms）收敛到 8/8 全静态（0.98 ms），说明多层展开 + `AstConstProp` + Soufflé 静态帧分析的语义链路本身能工作。

2. **调 `AstInline` 阈值是 workaround**：默认预算把 `bench_loop` 截断在膨胀半山腰；放开预算后 `bench_calls` / `bench_mem_struct` 直接进入单边发散。

## 2. 本质复杂度 vs 偶然复杂度

### 2.1 本质复杂度

1. **Core AST 无静态类型系统**：Layer 1 的算术/比较（`op_add`、`op_eq`）、向上查找（`fn_lookup_sym`）、智能绑定（`p_smart_bind`）和 RAII 反射（`fn_is_pod`、`fn_destroy`）脱离调用点时对参数 `Shape` 一无所知，必须依赖上下文敏感的部分求值才能特化为单态静态代码。

2. **多层展开往往是必要过程**：即使单层展开本身不立即触发化简（例如先剥开 `p_eval_op` → `op_add` → `is_i64`），展开多层后暴露出具体 `Shape` 和常量，才能像 `bench_loop` 一样整段坍缩并全静态化。

3. **0-CFA 按 `ExprId`/`ProtoId` 聚合**：共享 `AstProtoVal` 在不同调用上下文下若不拆分，会导致布局冲突（基线 `bench_loop` 中 276 个失格帧有 260 个因 layout 失格，其中 168 个与 `record_frame_summary` 多调用上下文不一致有关）。

### 2.2 偶然复杂度

1. **Stdlib 包裹层未经预优化就直接注入用户程序**：`ops.lang`（`wrap_std_op`、`ops.lang:43-59`）和 `raii.lang`（`wrap_raii_p`、`raii.lang:44-60`）通过外层 proto 用 `#bind(iops, <ValueExpr: StructVal>)` / `#bind(__ro, <ValueExpr: StructVal>)` 绑定模块常量结构体，再 `#evaluate(#proto(op_raw))` / `#evaluate(#proto(raii_raw))`。这些 `AstValue` 其实已经在包裹 proto 内部可见，却以运行期 `#bind` + `#field`/`#deref` 形式随每次展开被成倍复制。

2. **存在四类真正的发散结构**（见第 3 节）。

3. **Stdlib 分支内存在动态绑定分叉，且 `constprop` 缺少外部传入的分析 root**（见第 4 节）。

## 3. 四类发散结构剖析

### 3.1 跨轮次失忆的自递归 / 分叉递归无界展开

* **代码定位**：`compiler/opt/AstInline.cpp:63-67, 149-163`。

* **机制**：`active_stack_` 仅在单次 `inline_small_protos` 调用内比较指针（`p == proto_root`）。`instantiate_cloned` 克隆后产生新 `ExprPtr` 地址；本轮结束 `active_stack_` 清空，下一轮完全不记得新副本源自哪个递归定义。

* **实测实例（`tests/benchmarks/bench_calls.lang:29-34`）**：`ConstProp` 把 `$.req.self` 折叠为 `#proto(fib_step)` 后，每轮 `AstInline` 在 `a`/`b` 两个调用点各克隆一份副本，按 $2^k$ 指数增长。

### 3.2 共享模板块的跨轮次“剥洋葱”链式克隆

* **代码定位**：`compiler/opt/AstInline.cpp:184-211, 267-270`。

* **机制**：`block_proto_refs_[B] > 1` 触发浅克隆（保留嵌套 `AstProtoVal` 共享指针），但克隆外层块 `A` 会使其内部所有嵌套子 proto 的引用计数立刻翻倍（`> 1`）；下一轮 `depth` 归零，所有内层子 proto 再次被克隆。因此即使把 `max_inline_depth` 调回 `1`，`bench_mem_struct` 仍在 31 轮涨到 499,638 exprs / 21,490 protos 并超时。

### 3.3 `ConstProp` 冻结 × `AstInline` 展开的正反馈死循环

只要递归或 `while` 循环的**调用目标**被折叠成字面 `#proto(P)`，而**终止条件**未折叠（运行期输入、`bench_mem_struct` 中 `__destroy` 经 `acc_p` 逃逸修改 `.acc`、或命中 `kMaxConstUnroll` / `clobber_current_frame`），`ConstProp` 就会保留包含 `#evaluate(#proto(P))` / `#block(#proto(P), ...)` 的分支；下一轮 `AstInline` 看到字面 `#proto(P)` 又无条件展开一层。`bench_loop` 第 15 轮之所以能坍缩，是因为其循环上界全为常量且小于 `kMaxConstUnroll = 1024`。

### 3.4 外层收敛循环的 `changed` 假阳性

* **代码定位**：`compiler/opt/AstConstPropRewriter.cpp`、`lib/std/build_llvm.lang:31`。

* **实测证据**：`bench_loop` 第 51–64 轮连续 14 轮中 `inline` 全为 0、AST 序列化字节数（`161957`）与哈希（`1256fbb938400dd4`）完全不变，但 `RewriteResult.changed` 仍为 `1`，只能靠轮次上限硬停。

## 4. 动态帧退化规则与外部根环境

### 4.1 明确 `has_untracked_layout` 与 `has_untracked_binds` 的既有语义

分析器（`AstConstProp.h:43-46`）本来就把这两个标志分开了：

* **`has_untracked_layout`**：只管**物理布局**（偏移/大小是否完全确定，能否静态分配帧）。要确定帧静态布局，`sym`、`mut`、`shape` 三者必须全部确定；少任何一个（包括 `AstConstProp.cpp:308-318` 中 `seed_sl == nullptr`），标 `has_untracked_layout = true` **是完全正确的**。此时仅表示该槽与该帧不能静态化，**已知变量的常量传播与已知 `Shape` 折叠仍然正常进行**。

* **`has_untracked_binds`**：只管**符号表完整性**（是否发生过未知符号名的 `#bind`），用于判断 `bind` 是否必然成功（`AstConstPropBuiltins.cpp:169`）以及 `field` 未命中时能否断定返回 null（`AstConstPropBuiltins.cpp:305`）。

### 4.2 `clobber_current_frame` 保持保守实现

在 Lang Core 中，`mut == false` 只禁止 `#write` 原地改写，**不禁止 `#drop`**。若在未完全展开的循环/递归体中强行保留不可变槽原值，或省略 `escape.mark_frame_escaped` / `has_untracked_binds = true`，会引入 unsoundness（后续 `#deref` 错折已 drop 的槽、`resolve_slot` 误判 closed-world trap、`bind` 错折返回常量、死槽消除误删 `#bind`/`#drop`）。

因此，本 RFC **保持 `AstConstProp.cpp:514-525` 的 `clobber_current_frame` 保守实现不变**。

### 4.3 真正需要修改的两处问题

1. **`constprop` 缺少外部传入的分析 root（`AstConstProp.cpp:82-94`）**：

   * 目前 `Analyzer::run` 要么以封闭空根帧（`FrameEnv{}`）运行程序 root（这对 closed-world root 是正确的），要么在对逃逸/无调用点 proto 重分析时造一个 `has_untracked_layout = true; has_untracked_binds = true;` 的全黑洞根帧。

   * **改动**：让 `analyze_ast`（以及暴露给 Layer 1 的 `optimize_proto`）支持**外部传入分析 root / 初始 `FrameEnv`**，显式指定已知的不可变环境绑定（常量值）和未知入口参数（名字与可变性已知、值为 `Top`），使 stdlib proto 能在注入用户程序前以正确的部分已知上下文做预优化。

2. **Stdlib 分支内的动态绑定分叉（修 stdlib，不扭曲分析器）**：

   * 以 `lib/std/syntax/raii.lang:156-200`（`p_raii_assign`）为例，`then` 分支绑定 `unb`/`same_t`，`else` 分支绑定 `pod_b`，同一帧在两个分支中产生不同符号集，`join_frame_env`（`AstConstPropLattice.cpp:227-249, 777-792`）将其标为动态帧是符合语义的。

   * **改动**：修 stdlib 写法——将各分支独有的临时绑定收进各自独立的子 `#block`，或将公共槽前置绑定。

## 5. 架构解法与范围收敛

### 5.1 支柱一：Stdlib Staging 期预优化（保留 Layer 1 语法）

* 不要求 `ops.lang`、`raii.lang`、`functions.lang`、`mem.lang` 手写 Layer 0 Core。

* 这些模块中 `iops`/`__ro`/`F`/`T` 已经通过外层包裹 proto（`wrap_std_op`、`wrap_raii_p`）作为字面 `AstValue` 存在于 proto 内部；只需在 `stage_target.lang` / `layer1.lang` 注入用户程序之前，通过第 4.3 节的外部 root 入口对包裹后的 stdlib proto 执行一次 **`ConstProp + Rewrite`**（可配合单次小预算内联展开内层跳板）。

* 目标：一次性折叠掉 `#bind(iops, ...)`、`#bind(__ro, ...)`、模块内 `#field`/`#deref` 查表与单层转发跳板；依赖调用点 `Shape` 的多态分支留给用户程序编译期处理。

### 5.2 支柱二：根治四类发散结构（守住 RFC-010 健全性）

* **跨轮次 `OriginProtoId` + SCC 递归断路器**：为 `AstProtoVal` 分配稳定 `OriginProtoId`（克隆时继承）；`AstInline` 每轮构建静态调用图并运行 Tarjan 找 SCC。凡属于非平凡 SCC（自环或节点数 $\ge 2$）的 `OriginProtoId`，禁止 `AstInline` 跨轮次递归展开，切断发散结构 3.1、3.2、3.3。

* **修复 `RewriteResult.changed` 假阳性**：`AstConstPropRewriter.cpp` 仅在真实发生语义等价改写（或 AST 结构哈希变化）时置 `changed = true`，切断发散结构 3.4。

* **保留多轮 `AstInline ↔ AstConstProp`**：正因为 `AstInline` 拿不到未来多层展开后的分析信息，而单层展开又未必立刻触发化简（`bench_loop` 即反例），本 RFC **保留**现有多轮“展开 → 折叠收缩”机制，用 stdlib 预优化压低单份展开体积，用 SCC 断路器保证终止。暂不引入 `SpecKey` 缓存表或全局 post-order 重写；后续视 Slice 1/2 实测结果再评估。

### 5.3 明确不做“死 proto 消除”

核查代码后的事实：

1. `compiler/backend/LlvmConstTable.cpp:445-450` **只在遍历 AST 实际遇到的 `ValueExpr(AstProtoVal)` 时**才调用 `get_or_emit_ast_proto_fn(v.ast)`。若 proto 在 AST 中已被完全内联或删除，根本不会被编译发射。

2. 仓库目前只有 `compiler/opt/AstConstPropAnalyzer.h:146-175` 中的轻量句法收集 `collect_escaped_protos` / `escaped_protos_`，用途仅限 `AstConstProp.cpp:82-94`（当存在 `has_unknown_call_` 时重分析逃逸 proto），**并不存在**足以支撑 codegen 删除决策的完备 proto 逃逸分析。

3. 因此，本 RFC **不包含** `LlvmConstTable` 死 proto 消除。

## 6. 分阶段实施路线与验收指标

| Slice | 改动范围 | 核心交付 | 验收指标 | 
| ----- | ----- | ----- | ----- | 
| **Slice 1：终止性断路器** | `Ast.h`（`OriginProtoId`）、`AstInline.cpp`（SCC 断路器）、`AstConstPropRewriter.cpp`（精准 `changed`） | 根治四类发散结构；保持 `clobber_current_frame` 保守实现不变 | 1\. 大预算下 `bench_calls` / `bench_mem_struct` 不再超时，有限轮次自然收敛；2. `bench_loop` 收敛后无连续 `changed=1` 空转；3. `ctest` 全通过 + `check_arch.py` 6/6 OK | 
| **Slice 2：外部根环境与 Stdlib 预优化** | `AstConstProp`（支持外部传入分析 root / 初始 `FrameEnv`）、`CompilerCaps`（暴露 `optimize_proto`）、`lib/std/syntax/layer1.lang`、`raii.lang`（清理分支动态绑定分叉） | Stdlib 保持 Layer 1 写法，注入用户程序前一次性折叠外层包裹中的模块常量与跳板；消除 `p_raii_assign` 等分支符号分叉 | 1\. Round 0 用户程序 AST 节点数显著下降；2. 注入后的 `op_*`/`p_raii_*` 内部 `#bind(iops/__ro, ...)` 与跳板被消除；3. 全量 `ctest` 通过 | 
| **Slice 3：动态基准与实测评估** | `tests/benchmarks/bench_loop_dyn.lang`、`scripts/run_bench.py` | 补齐动态输入循环基准，评估 Slice 1+2 后的默认预算编译耗时、AST 峰值与静态帧比例，再决定是否需进一步调整内联策略 | 1\. 产出 Slice 1+2 前后四项基准对比数据；2. 明确后续是否需要让 `AstInline` 消费部分分析摘要 | 

## 7. 风险与权衡

* **外部 root 预优化的 soundness**：传入 `analyze_ast` 的 `known_env` 必须是 staging 期完全不可变的纯常量值，所有调用期可变化输入（`__arg`、`__parent`、`a`/`b`、`ptr`、`dst`、`rhs`）必须显式作为 `Top` 参数传入。

* **保守 `clobber_current_frame` 的代价**：在 `#drop` 语义允许丢弃不可变槽的前提下，保持保守 clobber 会牺牲部分未收敛循环后的常量折叠机会，但能以零复杂度代价守住 soundness。

* **守住 RFC-010 不变量**：本 RFC 不修改 RFC-010 确立的 `FlowState` 格公理、槽生命周期原子事务与 `analyze`/`rewrite` 分离契约。