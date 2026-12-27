# Lang Core Static Analysis (`compiler/analysis/static_analysis.dl`)

本文档说明静态分析器的架构、EDB/IDB 关系表定义、分层（Stratification）结构、统一静态帧 ABI（RFC-002 + RFC-006）与健全性保证。实现位于 `compiler/opt/AstConstProp.h/.cpp`、`compiler/analysis/static_analysis.dl`、`compiler/analysis/StaticAnalysis.h/.cpp`、`compiler/backend/LlvmStaticFrame.cpp` 与 `compiler/aot/AotBridge.h/.cpp`。

## 1. 设计原则与 SSOT 单向流水线（RFC-006）

```text
Standalone Core AST (3 Expr / 8 AstValue / 22 Builtin)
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
   - `!cp_frame_layout_ok(f)`（开放帧存在未追踪布局、动态符号绑定或递归增槽）；
   - `frame_escapes(f)` 或 `frame_may_suspend(f)`；
   - `frame_has_unknown_call(f)`（帧内存在未解析目标的 `#evaluate` 或活分支 `#branch`）；
   - `frame_may_be_dropped_by_dynamic(f)`（某动态子帧或未知目标 `#drop` 可能跨帧删除该静态帧的槽位）；
   - 非单态 `#block` 目标或目标原型不是 `AstProto`。

---

## 5. 统一静态帧 ABI（RFC-002 + RFC-006）

- **分配位置**：所有静态帧均在 `Coroutine::frame_stack` 上通过 `lang_rt_push_static_frame(rt, body_size, align, frame_id)` 分配，返回指向槽位 0 的裸指针 `%this_sf`（`-24B` 处为动态 `FrameDesc` 链表头，用于跨帧 `#drop` 与调试反射）；退帧由 `lang_rt_pop_frame(rt)` 完成。
- **惰性 `#this` 指针物化**：仅在静态帧内实际出现 `#this` 表达式时，按 `AstConstProp` 预计算的该表达式点快照布局（`ShapeLayout` 置于 `.rodata`）构造 `{ %this_sf, @.lang.sf_shape.xxx, 0 }` 胖指针，零运行期 `FieldMap` 构建与哈希。
- **槽位访问**：静态帧内 `#allocate` / `#allocate_val` / `#field(#this, sym)` / `#deref` / `#write` 直接通过 `getelementptr` 寻址固定偏移；`#bind` 降级为常量 `raw1(1)`，`#drop` 降级为 no-op。
- **统一返回协议**：静态帧与动态帧共用 `LangAotProtoFn` 签名（`(rt, this_frame, out_val_ptr, out_is_break)`），支持动态父帧无缝调用静态子帧、静态父帧无缝调用动态子帧。

---

## 6. 健全性保证与边界

1. **禁止跨阶段污点**：`ShapeLayout` 的静态开放帧快照绝不进入 `ShapeArena`（避免与闭合结构体 `shape_ptr` 碰撞）。
2. **动态 `#drop` 隔离**：一旦存在未解析 `#drop` 或指向静态帧槽位的动态 `#drop`，该静态帧自动降级回 `DynamicFrame`。
3. **0-CFA 精度边界**：同一 `Prototype` 在多处多态调用点复用且未被 `AstInline` 克隆拆分时，多目标合并会触发 `frame_disqualified` 并安全回退到 Hybrid 路径（1-CFA / 函数特化见 Issue #75）。
