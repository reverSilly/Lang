# Lang Core Static Analysis (`compiler/analysis/static_analysis.dl`)

本文档说明静态分析器的架构、EDB/IDB 关系表定义、分层（Stratification）结构、统一静态帧 ABI（RFC-002 + RFC-006）与健全性保证。实现位于 `compiler/opt/AstConstProp.h/.cpp`、`compiler/analysis/static_analysis.dl`、`compiler/analysis/StaticAnalysis.h/.cpp`、`compiler/backend/LlvmStaticFrame.cpp` 与 `compiler/aot/AotBridge.h/.cpp`。

## 1. 设计原则与 SSOT 单向流水线（RFC-006）

```text
Standalone Core AST (3 Expr / 8 AstValue / 20 Builtin)
   │
   ▼
[AstInline]                   — 内联小原型、拆分共享零参 Builtin（#this/#caller/#in）并隔离嵌套原型 clone_map
   │
   ▼
[AstConstProp (analyze_only)] — 复用 Runtime::DynamicFrame + 递归不动点/widening，单一值 / Shape / 开放帧布局 / 死分支 / #this 快照源
   │ (analysis -> opt)                            │ (backend -> opt)
   ▼                                              │
[FactExtractor + Soufflé]     — 仅做调用图 / 必 #break / 逃逸 / 协程挂起传播 / 跨帧 #drop / 静态帧准入
   │                                              │
   ▼                                              ▼
[LlvmBackend / HybridLowerer] ◄───────────────────┘
   — 消费 ConstPropResult 做常量/Shape/槽偏移/惰性 #this 物化，消费 AnalysisResult 做结构判定
```

1. **零 Layer 1 假设**：所有规则仅面向 `CORE_SPEC.md` 冻结的 Core AST，严禁硬编码 Layer 1 语法糖或标准库符号名。
2. **单一事实源（SSOT）**：值、Shape、指针目标（`SymbolicFrame` / `SymbolicSlot`）、开放帧布局与闭合计划完全由 `AstConstProp`（复用 `Runtime::DynamicFrame`）单趟计算；`static_analysis.dl` 不再重复推导常量、Shape 或槽位布局，总行数精简至 ~230 行。
3. **按 `Expr*` 索引 + `AstInline` 节点拆分**：`AstConstProp` 与 Soufflé 均直接按去重后的 `Expr*` 索引；跨调用点/跨帧隔离由前置 `AstInline` 负责（拆分共享 `#this`/`#caller`/`#in` 并按调用点克隆内联原型体），避免在分析层用 0-CFA 模拟多态作用域。
4. **健全性优先（Soundness-First）**：凡无法静态证明的动态值、部分开放布局或未知指针目标，一律通过 `unknown` / `!cp_frame_layout_ok` 阻断静态化并回退到 `lang_runtime` Hybrid 桥接。

---

## 2. ID 域与预留常量

所有 EDB/IDB 关系均使用稠密 32 位整数（`number` / `souffle::RamSigned`）：

| ID 域 | 含义 | 约定 |
| :--- | :--- | :--- |
| `ExprId` (`e`) | 去重后的 `Ast::Expr` 节点 | `1..N`（`0` 保留给 root `FrameId` 避免根 `#block` 撞号） |
| `ProtoId` (`p`) | 唯一 `Prototype` | `0` 为顶层入口；`1..N` 为每个 `AstProtoVal` / `IntrinsicVal` / `FfiExternVal` / `FfiBindPtrVal` |
| `FrameId` (`f`) | 抽象栈帧（按 `#block` 站点划分） | `0` 为根帧；每个 `#block` 节点用自身的 `ExprId` 作为其帧 ID |
| `ShapeId` (`sh`) | 布局 Shape（由 `AstIndex` 统一管理） | `1..12` 为预留内置 Shape，自定义/复合 Shape 从 `13` 起连续分配 |

---

## 3. EDB 输入事实表（`.input`）

由 `FactExtractor::run(root, cp)` 结合去重 AST DAG 与 `ConstPropResult` 填充（共 22 张表）：

| 类别 | 关系名与列 | 含义 |
| :--- | :--- | :--- |
| **AST 结构** | `in_proto(e, p)` / `proto_root(p, root_e)` | 表达式所属原型与原型根节点 |
| **AST 结构** | `expr_builtin(e, kind)` / `expr_arg(e, idx, arg_e)` / `expr_arg_count(e, cnt)` | `BuiltinExpr` 种类、参数与参数个数 |
| **AST 结构** | `expr_seq_item(seq_e, idx, item_e)` / `expr_seq_len(seq_e, len)` / `expr_is_value(e)` | 序列项与常量节点标记 |
| **原型属性** | `is_ast_proto(p)` / `is_non_ast_proto(p)` / `proto_may_escape_this(p)` | AST 原型、非 AST 原型与黑盒逃逸（FFI）标记 |
| **`AstConstProp` 调用目标** | `cp_eval_target(ev_e, callee_p)` / `cp_eval_unknown(ev_e)` | `#evaluate` 的已知/未知目标原型 |
| **`AstConstProp` 调用目标** | `cp_block_target(blk_e, callee_p)` / `cp_block_unknown(blk_e)` | `#block` 的已知/未知目标原型 |
| **`AstConstProp` 调用目标** | `cp_branch_target(br_e, idx, callee_p)` / `cp_branch_unknown(br_e, idx)` / `cp_branch_dead(br_e, idx)` | `#branch` 各分支（`idx ∈ {1,2}`）的已知/未知目标，以及由常量 `raw1` 条件判定的死分支 |
| **`AstConstProp` 布局与指针** | `cp_frame_layout_ok(f)` | `FrameSummary::is_static_layout == true`（全程 `!has_untracked_layout && !has_untracked_binds`） |
| **`AstConstProp` 布局与指针** | `cp_expr_ptr_frame(e, target_f)` / `cp_expr_ptr_slot(e, target_f)` / `cp_expr_ptr_unknown(e)` | 表达式指向某帧、某帧槽位或未知目标 |

---

## 4. 分层推导规则（Stratification）

### Stratum 1：纯正规则不动点（无 `!`、无 `count`）

1. **调用图与帧层级（`proto_runs_in` / `frame_parent` / `frame_ancestor`）**：
   - 入口：`proto_runs_in(0, 0)`。
   - `#block`：创建新帧 `b`，记录 `frame_parent(b, caller_f)` 并传递闭合 `frame_ancestor`。
   - `#evaluate` / `#branch`：消费 `cp_eval_target` / `cp_branch_target`（并按 `!cp_branch_dead(br, idx)` 跳过死分支），目标原型共享当前帧 `f`。
2. **控制流落穿最小不动点（`expr_may_fallthrough` / `proto_may_fallthrough`）**：
   - 计算表达式/原型是否可能正常落穿（不经 `#break` 退出）；其补集 `!proto_may_fallthrough` 在 Stratum 2 等价于“必 `#break`”（最大不动点，递归回边自动不落穿）。
3. **逃逸与协程挂起传播（`frame_escapes` / `frame_may_suspend`）**：
   - `frame_escapes`：`#resume` 传出指向某帧/槽的指针，或运行了 `proto_may_escape_this`（FFI）。
   - `frame_may_suspend`：仅 `#resume` 可挂起协程并通过 `#coro_root_frame` 反射活跃栈帧链；沿 `frame_ancestor` 向上传递，禁止任何可能挂起的帧及其祖先静态化。

### Stratum 2+：分层输出与静态帧总判定

1. **单态调用**：`monomorphic_block(b, p)`、`monomorphic_eval(ev, p)`、`monomorphic_branch(br, idx, p)`。
2. **必 `#break`**：`frame_always_breaks(f) :- is_block_frame(f), monomorphic_block(f, p), !proto_may_fallthrough(p, f).`
3. **静态帧准入（`static_frame(f)`）**：当且仅当 `is_block_frame(f)` 且不满足以下任一 `frame_disqualified(f)` 条件：
   - `!cp_frame_layout_ok(f)`（`AstConstProp` 检测到未追踪布局或未追踪绑定）；
   - `active_builtin(f, t, K_THIS), (cp_expr_ptr_unknown(t) ; cp_expr_ptr_frame(t, tf), tf != f)`（帧内 `#this` 无法确定唯一且匹配的 `SymbolicFrame`）；
   - `frame_escapes(f)` 或 `frame_may_suspend(f)`；
   - `frame_has_non_mono_call(f)`（本帧就地 `#evaluate` / `#branch` 存在非单态调用）；
   - `!monomorphic_block(f, _)` 或目标非 AST 原型；
   - **跨帧 `#drop` 守卫**：后代帧 `#drop` 指向本帧槽位（`cp_expr_ptr_slot(ptr_e, target_f), target_f != f`）或未知指针（`cp_expr_ptr_unknown(ptr_e)` 连坐祖先帧）。本帧内静态 `#drop` 及同名换类型重绑**完全允许**静态帧化。

---

## 5. 统一 `frame_stack` 静态帧 ABI 与 `#this` 惰性物化（RFC-002 + RFC-006）

1. **统一 `frame_stack` 压帧/退帧**：进入静态帧调用 `lang_rt_push_static_frame(ctx, body_size, body_align, nullptr)`，参数直接取自 `cp_.frame_summaries[block_expr]`；入帧不生成“开放并集 `open_shape`”，运行期 `#allocate` / `#bind` / `#drop` 零 shape 更新。
2. **按需 `#this` 快照物化**：`StaticPlace` 直接持有 `const Opt::AbstractFrameShape*`。对 `#field(#this, sym)` 直接查询 `frame_shape->dyn.field(sym)` 发射静态 `GEP`（支持部分快照交集）；仅当裸 `#this` 逃逸到运行期 `PointerLayout` 时，才对完整快照调用 `intern_open_shape` 并发射去重 `.rodata` `ShapeLayout`。
3. **单参数 `@lang_sf_proto_<N>` 与两阶段闭合**：签名统一为 `(ptr %ctx, ptr %out_is_break, [ptr %out_val], ptr %this_sf)`；fallthrough 闭合直接消费 `FrameSummary::{closed_shape, closed_src_offsets}` 调用 `lang_rt_finish_static_frame_close`，若 `frame_always_breaks`（已接入 `cp_branch_dead`）则直接消除 fallthrough 分支。

---

## 6. IDB 输出表与下游消费映射（共 5 张 `.output`）

| IDB `.output` 关系 | 供 `LlvmBackend` / `LlvmStaticFrame` 驱动的优化 |
| :--- | :--- |
| `static_frame(f)` | 启用统一 `frame_stack` 静态帧，布局/槽偏移/闭合信息直接读 `cp_.frame_summaries` 与 `cp_.expr_summaries` |
| `frame_always_breaks(f)` | 消除不可达 fallthrough 闭合分支 |
| `monomorphic_block(b, p)` | `#block` 去虚化直调 `@lang_rt_block_fn` 或静态帧入口 `@lang_sf_proto_<N>` |
| `monomorphic_eval(ev, p)` | `#evaluate` 去虚化直调、静态帧内联原生 Intrinsic 与 `@lang_sf_proto_<N>` |
| `monomorphic_branch(br, idx, p)` | `#branch` 分支去虚化直调、死分支直跳与同质 `TypedVal` 合并 |
