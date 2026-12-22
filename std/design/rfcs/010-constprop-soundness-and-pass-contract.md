# RFC-010: `AstConstProp` 健全性重构、槽生命周期事务与分析/改写契约分离

- **状态**：Implemented
- **日期**：2026-12-21
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/rfcs/004-core-ast-constant-propagation.md`、`std/design/rfcs/005-unified-eval-substrate-and-module-architecture.md`、`std/design/rfcs/006-constprop-driven-static-analysis-and-codegen.md`、`std/design/rfcs/007-proto-desc-and-explicit-instantiation.md`、`std/design/rfcs/009-escape-analysis-and-dead-slot-elimination.md`、`AGENTS.md`

## 1. 背景、约束与根因诊断

### 1.1 必须守住的四条架构现实约束

本 RFC 不推翻 Lang 现有的优化管线，而是基于以下四条已验证的设计约束进行根因修整：

1. **Core AST 保持 DAG 共享**：`Ast::ExprPtr` 必须保持 `shared_ptr` DAG 共享，不能通过强制解除共享将 AST 展开为树，否则在 Layer 1 宏/RAII 展开下 AST 体积与编译耗时会指数级膨胀。
2. **脚本级优化保持多轮语义等价 `AstInline ↔ AstConstProp`**：多轮「先部分求值收缩 → 再按体积预算内联 → 再收缩」是控制代码体积、避免单遍全展开 Online PE 组合爆炸的必要机制；且语义等价的 `AST -> AST` 重写天然支持多轮编排，同时服务于解释器打包（`lib/std/build.lang`）与 LLVM AOT（`lib/std/build_llvm.lang`）。
3. **`AstConstProp` by design 是复用 `runtime` 底座的特殊部分求值解释器**：在 Lang Core 中，帧布局依赖控制流、控制流依赖常量折叠、调用目标（`ProtoDesc`/`Prototype`）又依赖帧布局与常量折叠，三者互递归，因此不可能存在“不折常量只静态化”的极简折叠器。
4. **不引入新的中端 IR**：不为了规避 AST 共享问题而额外维护一套独立的 CFG/MIR 中间表示。

### 1.2 正确性体系崩塌的四个结构性根源

近期 AOT 故障排查与静态审查暴露的 P0/P1/P2 缺陷，本质上是同一套体系内四处不变量失守的连锁反应：

1. **抽象域混用 $\top$（未知/分析放弃）与 $\bot$（必然不返回/不可达）**
   - 递归展开预算耗尽时将 `FlowState` 置为 `Diverged`（$\bot$），下游 `merge_branch_stacks` 将该臂当成永不返回丢弃，把基例常量误折叠到调用方；
   - `#branch` 的 `Broke` 非落穿臂被当成死路径丢弃整棵 `FrameStack`，仅靠 `merge_non_fallthrough_meta` 拷贝少量标量，静默丢失对祖先帧槽的写入；
   - 分支合并同偏移、不同 `alloc_id` 的 `SymbolicSlot` 时构造 `alloc_id = 0` 哨兵（意图表达 $\top$），下游 `resolve_slot` 却按 `0 != live_alloc_id` 判为“已 drop 必 trap”（$\bot$）。

2. **只复用 `runtime` 数据结构，未复用 `runtime` 语义谓词**
   - `AstConstProp` 手写了平行于 `runtime/` 的标量 UB 检查（导致 `SRem(INT_MIN, -1)` 误报 `DivByZero`，与 `Prototype.cpp` 分叉）与子字段槽状态检查（导致 `field_path` 非空写 `Uninitialized` 槽被误拒，与 `Runtime.cpp` 分叉）。

3. **死槽消除未形成“槽生命周期原子事务”**
   - `#block` 的 seed 三元组 `(sym, val, mut)` 与帧内 `#bind(sym, #allocate_val(val, mut))` 语义同构，但重写器只消除 `#drop(seed)` 却不剥离 `#block` 中的 seed 参数；DAG 共识闭包漏判 `may_trap_self` 导致保留 `#bind` 却删除 `#drop`。

4. **`analyze` 与 `rewrite` 耦合，跨 Pass 契约未自包含**
   - `const_propagation(..., analyze_only=false)` 在改写 AST 后，仍将**改写前布局**的 `FrameSummary` 挂到 `rw.memo` 新节点上，且漏掉 `effect_memo` 新建节点；
   - `LlvmStaticFrame` 曾回头反查共享子节点的 `cp_expr_summary(val_e)`，遇到多上下文 widen 成 `Top` 时静默跳过 seed 写入，导致未初始化静态帧内存读取。

## 2. 抽象域与格公理重构（根治 P0 #1 / #2 / #3）

### 2.1 `FlowState` 只表达运行时控制流，严禁表示“分析放弃”

```cpp
enum class FlowState : uint8_t {
    Normal,      // 控制流正常落穿至下一条语句
    Broke,       // 当前帧内必执行 #break，退出当前帧并回到父帧（不落穿）
    Unreachable, // 真正的 ⊥：该点之后控制流不可达（必然 trap / 永不返回）
};
```

**不变量**：

- **废除 `FlowState::Diverged`**。只有真正由运行时语义保证必触发 trap 或永不返回（如空指针 `#deref`、除数为 0、closed-world 访问已 drop 槽等）的路径才能进入 `Unreachable`。
- **trap 位点的副作用守卫**：任何因触发 trap 而置 `flow = FlowState::Unreachable` 的位点，**必须先调用 `mark_external_effect()`**。`Unreachable`（$\bot$）只表示该点之后的程序状态不可达（因此 `merge_branch_stacks` 可以丢弃该臂的后续状态），但触发 trap 的动作本身是可观测副作用，绝不能因此被当作纯死代码消除。
- **递归/循环展开预算耗尽（`!can_unroll`）是 $\top$ 而非 $\bot$**：
  - 在 `eval_block` 和 `eval_proto_body` 命中 `!can_unroll` 时：
    1. 将当前帧及可能受影响的逃逸外层帧的可变/未跟踪状态做保守退化（`weaken_all_mut` + `clobber_current_frame` + `mark_external_effect`）；
    2. **保持 `fs.cur().flow = FlowState::Normal`**（不得置为 `Unreachable`）；
    3. 返回 `{AbstractValue::top(), /*pure=*/false}`。
  - 结果：在 `#branch(cond, base_case, recursive_call)` 中，递归臂以 `Normal + Top` 参与 `merge_branch_stacks`，合并后分支结果必然为 `Top`（或 `Shaped`），彻底杜绝把基例常量 `1` 误折叠到调用方；同时 `SequenceExpr` 后续语句仍会被保守分析，不再被静默跳过。

### 2.2 退出通道与祖先帧存储正交合并

**运行时语义与分析器失真根因**：

- 在运行时，`#branch` 在当前帧 `frames[N-1]` 内执行。`Broke` 臂在执行 `#break` 之前，可能已通过外层指针（如捕获的 `__parent`）**原地修改了祖先帧 `frames[0..N-2]` 中的槽**；随后 `#break` 退出当前帧 `frames[N-1]`（跳过当前帧的后续语句），控制流回到父帧 `frames[N-2]` 继续执行，而这些对祖先帧的修改**已经发生且对后续执行可见**。
- 在分析器中，`eval_branch` 是在两份拷贝出来的 `FrameStack`（`t_fs` 与 `e_fs`）上分别求值两臂的。旧实现见 `e_fs.cur().flow == Broke` 就直接丢弃整份 `e_fs`（仅拷贝顶帧的几个标量 meta），导致 `e_fs.frames[0..N-2]` 中记录的祖先帧写入被丢弃，`dst.frames[0..N-2]` 残留分支前的旧常量。

因此，`merge_branch_stacks` 对 `(t_flow, e_flow)` 的 3×3 合并规则收口如下：

| `then` \ `else` | `Normal` | `Broke` | `Unreachable` ($\bot$) |
| --- | --- | --- | --- |
| **`Normal`** | 逐帧 join 全部 `frames[0..N-1]`，join 返回值，`flow = Normal` | 顶帧 `frames[N-1]` 取 `then`（仅合并 `peak_size`/`align`/`untracked_*`/`break_acc`/`has_external_effect`）；**所有祖先帧 `frames[0..N-2]` 必须对 `then` 与 `else` 逐帧 join**；返回值取 `then`，`flow = Normal` | 取 `then` 全部栈与返回值（仅在 `else` 必不可达时合法丢弃） |
| **`Broke`** | 对称于 `(Normal, Broke)` | **逐帧 join 全部祖先帧 `frames[0..N-2]`**；顶帧合并 meta 与 `break_acc`；`flow = Broke` | 取 `then` 全部栈与 `break_acc`，`flow = Broke` |
| **`Unreachable`** ($\bot$) | 取 `else` 全部栈与返回值 | 取 `else` 全部栈与 `break_acc`，`flow = Broke` | `flow = Unreachable`，返回 `Bottom` |

**要求**：删除仅拷贝标量字段的 `merge_non_fallthrough_meta`（或仅保留其用于顶帧 meta 合并，绝不替代祖先帧的逐帧槽值 join）。

### 2.3 废除 `alloc_id = 0` 双义哨兵

- **强不变量**：任何有效的 `SymbolicSlot` 必须满足 `alloc_id >= 1`。
- 在 `join_values` 中，当两个 `SymbolicSlot` 的 `(frame_id, offset, field_path, target_shape, mutability)` 相同但 `alloc_id` 不同时：
  - 将两个 `alloc_id` 对应的槽在 `EscapeSink` 中标记逃逸（`mark_slot_escaped`）；
  - **直接返回 `AbstractValue::shaped(pointer_shape)`**（未知布局的合法指针），不再保留 `SymbolicSlot`；
- 在 `merge_branch_stacks` 合并同一偏移的槽位时，若两臂 `alloc_id` 不同，将该槽视为“不可追踪身份”并标记逃逸，任何指向该偏移的旧 `SymbolicSlot` 不得再被当作精确命中。
- 在 `resolve_slot` 入口断言 `ss.alloc_id != 0`；至此，在 closed-world 帧中 `sit->second.alloc_id != ss.alloc_id` 才严格等价于「访问已 drop 的槽」。

## 3. 语义真源统一（根治 P1 #4 / #5 与 P2 #7 / #8）

### 3.1 标量运算与 UB 谓词单一真源（P1 #4）

- 标量算术（`SDiv` / `SRem` / `UDiv` / `URem` / 移位 / 越界等）的合法性与求值结果必须直接调用 `compiler/runtime/PureOps.h` 导出的同一组谓词与运算函数，**删除 `AstConstProp.cpp` 中手写的平行检查**。
- 对齐 `Prototype.cpp`：`SRem(INT_MIN, -1)` 合法并返回 `0`（仅除数为 0 时 trap）；`SDiv(INT_MIN, -1)` 仍按规范 trap。
- 同步修正 `RFC-004` 中过时的 `Utility::ScalarOps` 路径描述为 `compiler/runtime/PureOps.h`。

### 3.2 子字段指针与 `Uninitialized` 槽状态机对齐（P1 #5）

- 按 `CORE_SPEC.md` 与 `compiler/runtime/Runtime.cpp`（`find_slot_in_chain` 按槽精确起始地址命中）统一规则，在 `compiler/runtime/` 中抽出一份供 `Runtime` 与 `AstConstProp` 共用的槽访问判定规则：
  - 当指针指向槽内非零字节偏移（`field_path` 非空且子字段相对槽起点偏移 `> 0`）时，运行时 `find_slot_in_chain` 不命中槽头，`#write` 仅校验 `mutability == 1`、`#deref` 直接读取，不触发 `DerefUninitOrDropped`；
  - 当指针精确指向槽起点（偏移为 `0`）时，`#write` 允许写入 `Uninitialized` 槽并将其置为 `Live`，`#deref` 要求 `Live`。
- 若未来 `CORE_SPEC.md` 决定收紧子字段对 `Uninitialized` 槽的访问，则修改该唯一共享判定函数，由 `runtime` 与 `opt` 同步生效。

### 3.3 诊断去重与指针诊断补齐（P2 #7 / #8）

- `Diagnostic` 集合按 `(const Ast::Expr* expr, Diagnostic::Kind kind)` 去重，防止循环迭代或共享 DAG 节点多次命中时重复输出诊断。
- 对 `#write` 的 `ShapedValue(pointer_shape)` 分支和 `#block` 的非法 proto 参数补齐与 `runtime` 一致的静态 trap 判定（null / immutable / shape mismatch）。

## 4. 槽生命周期事务与 `#block` Seed 的统一消除

### 4.1 `#block` Seed 与 `#allocate`/`#bind` 的语义统一

`#block(proto, is_mut, sym_0, val_0, mut_0, ...)` 中的第 `i` 个 seed 三元组，在语义上完全等价于进入子帧后立即执行 `#bind(sym_i, #allocate_val(val_i, mut_i))`。**Seed 槽并不天然不可消除**；此前误删 `#drop(__d)` 却保留 seed 的根因，在于创建点（`#block` seed）和销毁点（`#drop`）没有纳入同一套原子消除机制。

### 4.2 槽生命周期事务（Slot Lifecycle Transaction）

在分析阶段为每个被访问到的槽 `SlotKey(frame_id, alloc_id)` 记录完整引用关系，改写前通过不动点闭包计算最终可消除集合 `DeadSlotSet`：

```cpp
// 表示一个“原子可消除单位”：要么是一个普通槽操作 AST 节点，要么是 #block 的第 seed_idx 个 seed 三元组
struct SlotSite {
    const Ast::Expr* expr = nullptr;
    int32_t seed_idx = -1; // -1 表示普通槽操作节点；>= 0 表示 #block 的第 seed_idx 个 seed 三元组
};
```

**原子消除不变量**：一个 `SlotKey k` 进入 `dead_slots`，**当且仅当**以下条件同时满足：

1. **无外部可观测依赖**：`k` 未逃逸（`!is_slot_escaped(k)`）、无未折叠读取（`!live_slots.contains(k)`）、且在所在帧的所有 `Normal` 落穿路径上均不存活（不进入 `closed_shape`）；
2. **所有关联位点均可安全消除**：引用 `k` 的全部 `SlotSite` 均满足 `!may_trap_self` 且 `!target_slots_unknown`；
3. **共享位点共识闭包（DAG 闭环）**：对于任意一个 `SlotSite s`（例如共享 `proto` body 里的 `#drop` 节点，或共享 `#block` 的某个 seed 三元组），如果 `s` 触及的槽集合中有任意一个 `k'` 不能消除，则 `s` 必须保留，进而 `s` 触及的**全部**槽均退出 `dead_slots`（迭代至不动点）。

### 4.3 对称改写规则

- **普通槽操作节点**（`#allocate` / `#allocate_val` / `#bind` / `#write` / `#touch` / `#drop`）：当其触及的全部 `SlotKey` 均在 `dead_slots` 中时，降级为按原求值顺序保留子参数副作用（`rewrite_for_effect(args)`）；
- **`#block` 的第 `i` 个 seed 三元组 `(sym_i, val_i, mut_i)`**：当其对应的 `SlotKey`（若该 `#block` 被多上下文访问则为全部对应 `SlotKey`）均在 `dead_slots` 中，且 `sym_i`、`mut_i` 无副作用时：
  - 将 `(sym_i, val_i, mut_i)` 从 `#block` 参数列表中整组剥离；
  - 若 `val_i` 存在潜在副作用（`!is_pure(val_i)`），则在 `#block` 之前以 `SequenceExpr` 保留 `rewrite_for_effect(val_i)`（严格保持 `#block` 实参从左到右求值语义；若 `val_i` 纯则直接省去）。
- **结果**：像 `a_init_libc` 中的临时参数 `__d` 及其末尾 `#drop(__d)` 会作为同一个事务**同时被完整消除**，既保持闭合 struct 的精确 25 字段布局，又消除多余的 seed 拷贝与 drop 开销。

## 5. `analyze` 与 `rewrite` 拆解及跨 Pass 契约设计

### 5.1 C++ 内部拆解：单一生产者 + 两个平等消费者

彻底废弃 `ConstPropOptions::analyze_only`，并将 `AstConstProp` 拆分为**只读分析器**与**两个平等消费者（`rewrite` 和 `LlvmBackend`）**：

```
                    ┌──▶ Opt::rewrite_ast(ast, analysis) ──▶ RewriteResult { new_ast, changed, stats }
                    │        (不输出任何 FrameSummary / 布局元数据)
Opt::analyze_ast(ast) ──▶ ConstPropAnalysis (不可变，绑定 root 指针)
                    │
                    └──▶ Backend::compile_llvm(ast, const ConstPropAnalysis* analysis, opts)
                             (analysis != nullptr: 消费自包含 FrameSummary 启用静态帧等特化，缺字段直接 throw;
                              analysis == nullptr: 跳过 Lang 层分析特化，走纯动态 lowering)
```

**`ConstPropAnalysis` 契约定义**：

```cpp
struct FrameSummary {
    const Ast::Expr* block_expr = nullptr;
    uint32_t frame_id = 0;
    bool is_static_layout = false;
    uint64_t body_size = 0;
    uint64_t body_align = 1;
    const Runtime::ShapeLayout* closed_shape = nullptr;
    std::vector<uint64_t> closed_src_offsets;
    std::vector<uint64_t> seed_offsets;
    std::vector<const Runtime::ShapeLayout*> seed_shapes; // 与 seed_offsets 1-to-1 对齐
    const Runtime::ShapeLayout* break_shape = nullptr;
    bool frame_escaped = true;
};

struct ConstPropAnalysis {
    const Ast::Expr* analyzed_root = nullptr; // 身份守卫：仅对同一棵未改写 AST 有效
    std::shared_ptr<Runtime::RuntimeContext> rt;
    std::unordered_map<const Ast::Expr*, ExprInfo> exprs;
    std::unordered_map<const Ast::Expr*, FrameSummary> frames;
    std::unordered_set<SlotKey> dead_slots;
    std::vector<Diagnostic> diagnostics;
    // 以及 Rewrite 所需的按 Expr* 索引的只读决策表（折叠常量值、block fold 决策等）
};
```

**两条硬边界**：

1. **`rewrite_ast` 绝不迁移旧 `FrameSummary`**（彻底消除 P2 #6）：改写产生新 AST 后，旧 `ConstPropAnalysis` 的布局信息天然失效；若需继续下一轮优化或进后端，必须对新 AST 重新 `analyze_ast`。
2. **`LlvmBackend` 绝不反查共享子节点的 `cp_expr_summary` 来补全静态帧布局**：凡 `is_static_layout == true` 的 `#block`，其 `seed_offsets`、`seed_shapes`、`closed_shape`、`closed_src_offsets` 全部自包含在 `FrameSummary` 中；`LlvmStaticFrame` 遇到任何契约缺失或数量不匹配直接 `throw std::runtime_error`（Fail-Fast），禁止 `if (!sl) continue;` 类静默降级。

### 5.2 Lang 编译期脚本层（`CompilerCaps`）的暴露方案

拆开 `analyze` 和 `rewrite` 后，Lang 编译期脚本（`lib/std/build.lang`、`lib/std/build_llvm.lang`）**不需要**把 `ConstPropAnalysis` reify 成复杂的 Lang 结构体——直接复用 `CompilerCaps.cpp` 现有的 **Opaque Host Handle** 模式（与当前脚本里透传 `arena`、`ast` 的方式一致）：

```lang
! lib/std/build_llvm.lang 中的编排示意 !
! 迭代上限内：先分析，再改写；若未变化，直接复用最后一份 analysis 进 LLVM 后端 !
an := #block($.ev, $.F, f, $.c_opt.analyze, $.F, arena, $.arena, $.F, ast, $.ast, $.F) ;
rw := #block($.ev, $.F, f, $.c_opt.rewrite, $.F, arena, $.arena, $.F, ast, $.ast, $.F, analysis, $.an, $.F) ;
! 若 rw.changed == 0：直接把 ($.ast, $.an) 传入 c_llvm.compile，零重复分析！ !
! 若 rw.changed == 1：可选 release_analysis($.an) 回收本轮内存 -> inline -> 下一轮 analyze !
```

**防误用守卫与优化开关语义**：

- `AnalysisHandle` 内部封装 `std::shared_ptr<const Opt::ConstPropAnalysis>`，携带 `analyzed_root` 指针；
- `c_opt.rewrite(arena, ast, handle)` 和 `c_llvm.compile(ast, handle, opts)` 入口强制校验 `handle->analyzed_root == ast.get()`，若脚本误将改写前的旧 `handle` 传给了新 `ast`，立即在编译期报错拒绝。
- **有无 `handle` 直接表达是否启用 Lang 层分析优化**：
  - 传入有效 `handle`：`c_llvm.compile` 消费该 `ConstPropAnalysis`，启用静态帧（`LlvmStaticFrame`）等 Lang 层特化；**`LlvmBackend` 内部彻底删除隐式自动调用 `Opt::analyze_ast` 的路径**。
  - 省略 `handle`（或传 `0`）：`c_llvm.compile` 跳过 Lang 层分析特化，直接按纯动态语义做 LLVM IR lowering（与 LLVM 自身的 `opt_level` `-O0`/`-O2` 正交），既消除了后端隐藏的重复分析，也提供了干净的未优化基线供调试与差分测试。

**`AnalysisHandle` 的资源生命周期与释放**：

- **默认方案（随 `AstArena` 托管 + 可选提前释放）**：与 `AstArena::nodes`（`std::deque<Ast::ExprPtr>`）保持同一套指针稳定容器模式，在 `AstArena` 中增加 `std::deque<std::shared_ptr<const Opt::ConstPropAnalysis>> analyses;`。由于每份 `ConstPropAnalysis` 本身就绑定于该 `arena` 中的某棵 `ast`，当脚本在构建结束调用 `ast.destroy_arena(arena)` 时，所有关联的分析结果自动一并释放，杜绝脚本漏 free 导致的泄漏。
- **峰值内存控制（可选提前释放）**：额外暴露 `c_opt.release_analysis(handle)`，仅在原地执行 `slot.reset()` 释放 `ConstPropAnalysis` 内部的大哈希表与 `RuntimeContext` 引用（不挪动 `deque` 元素地址；若后续误用已释放的 `handle`，入口判空直接报错）。多轮优化循环可在 `rewrite` 完成后立刻释放旧轮分析结果。

**与“脚本层仍保持黑盒 `const_prop(ast)`”的权衡**：

- 暴露 Opaque `AnalysisHandle` 仅在 `AstArena` 中增加一个托管容器（不引入任何新的 Lang 结构体布局或序列化格式），即可让 `build_llvm.lang` 在收敛轮次**省掉目前 `LlvmBackend` 内部重复跑的整整一遍 `analyze`**，并使脚本层清晰体现“分析”与“改写/代码生成”的显式数据流。
- 实施上可先完成 §5.1 的 C++ 内部拆解（保持现有脚本无缝跑通），再在独立切片中将 `AnalysisHandle` 接入 `CompilerCaps` 与 `lib/std/build_llvm.lang`。

## 6. 减法清单与代码卫生（Design Gate）

按 `AGENTS.md` §6 / §7，本 RFC 落地时明确**删除**以下历史包袱：

1. 删除 `FlowState::Diverged` 及其所有误用分支；
2. 删除仅拷贝标量字段的 `merge_non_fallthrough_meta`；
3. 删除 `join_values` 中构造 `alloc_id = 0` 的双义哨兵路径；
4. 删除 `AstConstProp.cpp` 中手写的平行标量 UB 检查（改调 `PureOps.h`）；
5. 删除 `ConstPropOptions::analyze_only`、`LlvmBackend` 内部隐式重跑 `analyze_ast` 的路径，以及 `AstConstProp.cpp` 末尾把旧 `FrameSummary` 映射到 `rw.memo` 新节点的过期回填代码；
6. 将逼近 1500 行上限的 `AstConstProp.cpp`（当前 1466 行）按职责拆分为分析核心、帧/内建求值与外部入口，消除 `K::This` 每次访问深拷贝整份 `FrameEnv` 的性能热点（按版本号缓存 `std::shared_ptr<const AbstractFrameShape>`）。

## 7. 分阶段实施切片

每个切片独立编译、独立测试、独立可回滚：

1. **Slice 1 — 抽象域格公理修复（P0 #1 / #2 / #3）**
   - `FlowState::Unreachable` 拆分（含 trap 位点必调 `mark_external_effect()` 守卫）与递归预算耗尽退化为 `Normal + Top`；
   - `merge_branch_stacks` 祖先帧全量 join；
   - 废除 `alloc_id = 0` 双义哨兵；
   - 在 `test_ast_const_prop.cpp` 补齐对应回归测试（动态分支非尾递归、祖先槽在 `Broke` 臂被改写、tail-reclaim 同偏移不同 `alloc_id` 分支返回指针）。

2. **Slice 2 — 语义真源统一与诊断修正（P1 #4 / #5、P2 #7 / #8）**
   - 标量 UB 谓词统一复用 `PureOps.h`（修 `SRem(INT_MIN, -1)`）并更新 `RFC-004` 文档引用；
   - 子字段指针读写 `Uninitialized` 槽与 `Runtime.cpp` 共用同一套判定；
   - 补齐诊断去重与 `ShapedValue(pointer_shape)` 诊断检查。

3. **Slice 3 — 槽生命周期事务与 `#block` Seed 统一消除**
   - 引入 `SlotSite` 与原子消除闭包；
   - 支持从 `#block` 剥离死 seed 三元组（保留副作用顺序），移除临时性的“无条件将 `#block` seed 标活”妥协方案。

4. **Slice 4 — `analyze` / `rewrite` 拆解与 `CompilerCaps` Opaque Handle**
   - C++ 层拆分 `Opt::analyze_ast` / `Opt::rewrite_ast`，删除 `analyze_only`、后端隐式重跑分析与陈旧 `FrameSummary` 回填；
   - `LlvmBackend` 按 `analysis` 指针有无显式决定是否启用静态帧等 Lang 层特化；
   - `CompilerCaps` 与 `lib/std/build*.lang` 接入随 `AstArena` 托管（含 `analyzed_root` 守卫与可选 `release_analysis`）的 Opaque `AnalysisHandle`；
   - 拆分 `AstConstProp.cpp` 文件并优化 `K::This` 快照缓存。
