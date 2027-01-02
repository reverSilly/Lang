# RFC-014: 上下文敏感部分求值器（Context-Sensitive Partial Evaluator）

* **状态**: Stages 0–5 Implemented（`feat/rfc-014-online-pe`，待 §7.2 指标/基准收尾与合并）

* **关联分支**: `feat/rfc-014-online-pe`（基线 `be37ba1`）

* **前置背景**: RFC-007（SymbolicProto）、RFC-010（Immutable ConstPropAnalysis）、RFC-011（AST Expansion Explosion & Staged PE）、RFC-013（Static Frames / LLVM alloca）

## 1. 目标与核心原则

当前 `lib/std/build_llvm.lang:25-60` 采用多轮外层循环（`constprop.analyze -> constprop.rewrite -> astinline`），先在共享 `Ast::Expr*` 的 `records[Expr*]` 上丢失上下文信息，再尝试靠克隆与重分析找回。

本 RFC 将架构明确为 **Context-Sensitive Partial Evaluation**：

> **首版原则：先解决“已经分析出来的信息无法被利用”的问题（PE），再独立解决“分析器本身无法得到足够精确信息”的问题（逃逸/FFI/递归不动点）。**

```
                  Core AST
                     │
                     ▼
          ┌───────────────────────┐
          │   Partial Evaluator   │
          │  Abstract Eval + CoW  │
          │  CloneSpine + Local   │
          │       Rewrite         │
          └───────────┬───────────┘
                      │
                 Residual AST
                      │
                      ▼
          ┌───────────────────────┐
          │    Global Analysis    │
          │  Escape / Liveness /  │
          │    FrameSummary       │
          └───────────┬───────────┘
                      │
                      ▼
          ┌───────────────────────┐
          │    Global Rewrite     │
          │  Dead Slot / Bind /   │
          │  Write / Seed Elim    │
          └───────────┬───────────┘
                      │
                      ▼
              Final Analysis
              (if rw.changed)
                      │
                      ▼
                 LLVM Backend

```

关键边界：

* **PE 不导出最终 `ConstPropAnalysis` / `EscapeSink`**：无需维护与输出 AST 严格对齐的增量 `SlotKey` 映射，`records[Expr*]` 继续保持干净单表。

* **PE 仍然保留必要的保守逃逸/副作用感知**：避免在未知外部调用之后错误折叠（如 `external_function(p); deref(p)`）。只是不再要求 PE 的内部状态与最终输出 AST 指针一一对齐。

## 2. 正确性硬约束

### 2.1 区分 Escaped / Live / Lost Provenance（禁止直接删 `join_values` 逃逸标记）

当前实现（如 `AstConstPropLattice.cpp:494` 将两个不同的 `SymbolicSlot` 合并为普通 `ShapedValue`）利用 `mark_value_escaped` 防止 `is_slot_dead`（`AstConstPropInternal.h:83`：`!live_slots.contains(k) && !is_slot_escaped(k)`）误删仍可能被间接访问的槽。

* **丢失指针来源 ≠ 必然逃逸 ≠ 可以安全删除。**

* 首版 PE **保留现有保守逃逸行为**，解耦工作独立放到 Stage 4B 设计并验证。

### 2.2 抽象值已知 ≠ 表达式可删除；区分 Pure / Discardable / Movable

`#move(ptr)` 是破坏性移出（读取并执行 `#drop(ptr)`，见 `CORE_SPEC.md:86` 与 `AstConstPropBuiltins.cpp:299`），即使返回值已知也不是纯表达式。

| 性质 | 含义 | 
| ----- | ----- | 
| **Pure** | 自身不产生可观察副作用 | 
| **Discardable** | 在结果未使用时可安全删除 | 
| **Movable** | 可以跨越其他操作重新安排求值时刻 | 

三者互不等价：**纯读取不自动具备跨副作用移动的资格**（例如 `#branch(true, deref(p), sequence(write(p, proto_B), proto_C))` 必须保留对 `proto_A` 的捕获时刻）。

### 2.3 已知 `#branch` 消除的必要条件

已知条件分支的消除**必须**同时保持（参考 `AstConstProp.cpp:206` 与 `AstConstPropRewriter.cpp:401` 的 `dead_ok` 校验）：

1. 原始参数求值顺序与参数值捕获时刻；

2. 未选中分支的参数合法性检查（如 `#branch(true, valid_proto, 42)` 必须保留 trap）；

3. trap 行为。

若无法在 Residual AST 中表达等价的求值顺序，则保守保留原始 `#branch`。

### 2.4 递归特化的入口不变式

通过 `__code` 外层重绑只解决了 `shared_ptr` 无环所有权，不保证递归语义健全。特化版本 `spec_body` 依赖的所有静态假设，必须对所有能进入该版本的调用边（含递归回边）成立：

```
Entry(spec) ⊒ InitialEntry ⊔ RecursiveEntries

```

* 首版优先采用 **Entry Specialization**（只优化首次入口，内部递归仍回原版 `origin_body`）；

* **Recursive Specialization（Stage 5）**：只有证明递归回边满足特化假设且不丢失终止条件后，才允许自递归重入 `spec_body`。

### 2.5 隔离可观察 Prototype 值与内部调用目标

首版限定：

* 仅重写已证明安全的**直接调用目标**；

* 不递归替换普通 `StructVal` 中所有指向 `origin_body` 的字段；

* 未证明 `__code` 不作为数据逃逸时，保持原始 proto。

## 3. Partial Evaluator 核心设计

### 3.1 `EvalRes` 契约、上下文适用范围与非正常控制流

```
struct EvalRes {
    AbstractValue val;
    bool pure;
    Ast::ExprPtr residual;
};

```

**上下文适用范围契约**：Residual AST 是本次抽象执行的结果，而不是原 AST 节点的全局替代品：

```
Residual AST 的采用范围 ≤ 产生该 Residual AST 的抽象上下文适用范围

```

* **允许采用**：根表达式局部折叠、已证明可直接消除的纯调用、已内联到当前调用点、已创建独立特化副本；

* **禁止采用**：未特化的共享 proto body（不得直接写回 `AstProtoVal.body`）、未收敛的递归试探。

**非正常控制流契约**：**`AbstractValue::bottom()` 不代表 `residual` 为空。**

| 抽象执行结果 | Residual 要求 | 
| ----- | ----- | 
| **Normal** | 保留等价结果和必要副作用 | 
| **Break** | 保留此前操作及 `#break`（丢弃不可达后缀） | 
| **Trap** | 保留此前操作及产生 trap 的操作 | 
| **Unreachable** | 不生成不可达后缀，但保留导致不可达的操作 | 
| **Top** | 保留运行时求值 | 
| **预算失败** | 不得将不完整 residual 当成最终结果 | 

### 3.2 单次抽象执行（避免 `Analyze -> Residualize` 双重提交）

由于现有抽象执行器原地修改 `FrameStack`、`EscapeSink`、`records`、`active_protos_` 等状态：

* **非递归调用**：单次执行 `eval_expr(body, fs, Residualize)`，结束后按 Profitability Gate 决定采用生成的特化 AST 还是丢弃并保留原调用（抽象状态只提交一次）。

* **递归不动点**：明确隔离入口快照、试探期状态与最终提交边界。

### 3.3 原地 CoW vs 有界 `CloneSpine`

* **原地局部简化（CoW）**：未触发 `Inline` / `Specialize` 时，无变化子树直接复用原 `ExprPtr`。

* **隔离特化 / 内联（`CloneSpine`）**：为本次特化执行体内所有存活的非 `ValueExpr` 节点（`BuiltinExpr` / `SequenceExpr`）分配新 `Expr` 节点，仅纯常量 `ValueExpr` 零拷贝共享。

* **复制时机（推荐）**：先用 CoW 构造候选 residual，通过 Profitability Gate 决定采用时再执行 `CloneSpine`（避免对未采用的调用产生无意义完整副本，也不复制已折叠掉的节点）。

* **嵌套边界**：遇到嵌套 `AstProtoVal` 时视为新边界，由其实际调用决定是否特化，不无条件展开整张 DAG。

### 3.4 三类局部优化与 Stage 3 迁移清单

PE 局部优化分为三类，Stage 3 删除旧 Rewriter 规则前必须逐条核对：

| 类型 | 现有规则与源码位置 | 迁移归属 | 
| ----- | ----- | ----- | 
| **Pure folding** | 纯常量折叠（`AstConstPropRewriter.cpp:246`） | PE | 
| **Pure folding** | 已知分支消除（`AstConstPropRewriter.cpp:401`，须保留 `dead_ok` 与求值时刻） | PE | 
| **Pure folding** | Proto target 规范化（`AstConstPropRewriter.cpp:208`） | PE | 
| **Effect-preserving folding** | `Deref → 参数副作用 + 常量`（`AstConstPropRewriter.cpp:377`） | PE（须显式核对迁移） | 
| **Effect-preserving folding** | `Move → Drop + 常量`（`AstConstPropRewriter.cpp:392`） | PE（须显式核对迁移） | 
| **Structural simplification** | 常量 `Block → AllocateVal`（`AstConstPropRewriter.cpp:324`） | PE（须显式核对迁移） | 
| **Structural simplification** | `Block → 父帧 Field`（`AstConstPropRewriter.cpp:335`） | PE（须显式核对迁移） | 
| **Structural simplification** | `Move(Block) → Field`（`AstConstPropRewriter.cpp:356`） | PE（须显式核对迁移） | 
| **Global DCE** | Dead Allocate / AllocateVal / Bind / Write / Touch / Drop / Seed 与依赖逃逸的 Frame 消除 | Global Rewrite | 

## 4. 预算与 Profitability Gate

### 4.1 Stage 2 最小预算集与原子化回退

首版 Stage 2 仅引入三项实际用到的预算（`max_const_eval_steps` 与 `max_recursive_unroll` 留待 Stage 5 引入）：

```
struct PeOptions {
    size_t max_eval_steps;                // 总抽象执行成本
    size_t max_residual_nodes;            // 最终 AST 体积
    size_t max_specializations_per_proto; // 单个 proto 特化副本数
};

```

**回退粒度（首版原子化策略）**：

| 预算类别 | 耗尽行为 | 
| ----- | ----- | 
| `max_residual_nodes`、`max_specializations_per_proto` | 拒绝该特化，保留原调用 | 
| `max_eval_steps` | 停止本轮 PE，**安全返回原始根 AST**（避免前缀副作用重复执行或遗漏后半段写入） | 

### 4.2 分层收益判断

* **完全折叠**：满足纯度与语义条件时直接采用；

* **内联**：按残余体积与调用消除收益决定；

* **特化**：依据结构化收益（消除 `#branch`、解开间接调用、确定静态形状/偏移、触发有效折叠、形成静态 FrameLayout 机会）与复制成本决定；

* **逃逸隔离**：仅作为加分因素，**不得作为无条件复制大函数的许可**。

## 5. Stage 4 独立精度改进（不阻塞 PE 首版）

拆分为四个独立 PR，各自做差分测试和性能归因：

1. **4A. `SymbolicBoundFfi` 抽象值**：`AstConstProp.cpp:711-715` 中 `FfiBindPtrDesc` 调用产出的是二阶段绑定后的 `BoundFfiProto`（`CORE_SPEC.md:109`），使用独立 `SymbolicBoundFfi`（保留 ABI 与返回形状）。

2. **4B. 逃逸与引用来源丢失解耦**：明确区分 `Escaped` / `Live` / `Lost provenance`，在有完整保护机制后再逐点清理 `AstConstPropLattice.cpp` 保守标记。

3. **4C. 未知调用 clobber 精化**：区分“不按未知 Lang proto 处理”与“外层帧绝不被修改”（FFI 未传 `LangRtCtx*` ≠ 不能经由已传入/外部可达指针修改 Lang 内存）。

4. **4D. 递归 `#block` 返回形状不动点**：为 `eval_block` 引入返回形状晶格（`Bottom < Shape < Unknown`），同时 join 所有可达 `#break` 与正常闭帧结果（`AstConstProp.cpp:428`）；迭代次数仅作预算，未收敛回退动态布局；明确**返回形状固定 ≠ 整个 `FrameLayout` 固定**。

## 6. 实施路线与阶段门槛

| 阶段 | 核心内容 | 验收门槛 | 
| ----- | ----- | ----- | 
| **Stage 0** | 基线与统计（**不改优化语义**） | 补齐分阶段耗时与节点/特化/迭代/预算统计；建立解释器 vs 优化后差分测试。 | 
| **Stage 1** | 纯局部 PE（`EvalRes` + 局部折叠 + CoW） | 与原程序等价；覆盖参数校验、非正常控制流（`Break`/`Trap`/`Bottom`）、耦合副作用。 | 
| **Stage 2** | 非递归上下文特化（`CloneSpine` + inline/specialize + 3 项预算） | **核心里程碑**：单轮 PE 内通过确定性 `shared_proto(1, p)` / `shared_proto(2, q)` 测试（两处分支均消除、动态写入均保留、不依赖第二轮 ConstProp、原 proto 仍可供动态调用、非共享分析节点身份独立）。 | 
| **Stage 3** | 切换管线（`PE -> Global Analysis -> Global Rewrite -> Final Analysis`） | 同一个可构建变更内删除 `AstInline` 遍历、旧局部规则及 `build_llvm.lang`/`CompilerCaps.cpp` 旧驱动；完成 §3.4 全部 8 条旧规则迁移审查。 | 
| **Stage 4** | 独立精度 PR（4A–4D） | 每项单独做差分测试与性能归因。 | 
| **Stage 5** | 递归特化、全常量 CTFE、互递归 SCC | 递归入口不变式成立，展开严格受新增预算限制。 | 

## 7. 反例测试与观测指标

### 7.1 必须覆盖的反例测试

| 测试用例 | 必须保证 | 
| ----- | ----- | 
| 两个不同 `SymbolicSlot` 合并后动态读取 | 两个槽均不得被误删 | 
| 动态分支选择两个 proto 后调用 | 两个 body 均保留正确语义 | 
| `#move` 常量后再次读取 | 仍然产生 trap | 
| `#branch(true, valid_proto, 42)` | 保留未选分支参数合法性检查（trap） | 
| `#branch(true, deref(p), sequence(write(p, proto_B), proto_C))` | 保留 `proto_A` 的捕获时刻，纯读取不跨写入移动 | 
| 已知条件但未选分支参数含副作用 | 按原求值顺序执行副作用 | 
| `sequence(write(p, 1), break(42), write(p, 2))` | 保留 `write(p, 1)` 和 `break(42)`，丢弃后缀 | 
| 特化入口 `n=3`，递归达到 `n=0` | 保留终止条件，不死循环 | 
| 特化函数将 `__code` 存入外部结构 | 动态调用不使用错误的静态假设 | 
| 递归正常闭帧与 `#break` 返回不同 shape | 回退动态布局 | 
| FFI 通过指针修改外层值 | 调用后不复用旧常量 | 
| 试算路径包含外层写入 | 抽象状态不重复提交 | 
| PE `max_eval_steps` 在调用中途耗尽 | 原子化回退返回原根 AST，不重复或遗漏副作用 | 
| 同一特化 body 内共享 AST 处于不同槽状态 | 不错误合并生命周期信息 | 
| 多层嵌套失败特化 | 总求值工作量受 `max_eval_steps` 约束 | 

### 7.2 观测指标与性能基线

* **新增观测指标**：`PE visited nodes`、`PE emitted nodes`、`PE discarded nodes`、`Peak RSS`、`Final AST unique nodes`、`Final AST serialized size`。

* **正确性**：`ctest` 22/22 全绿 + 解释器/优化后差分测试全绿。

* **性能基线**：以 `dev`（`be37ba1`）和 `nb`（`bench_calls` 编译 `~8.0 s` / 运行 `116.10 ms`、`bench_mem_struct` 运行 `38.10 ms`）为参考，编译时间不超 1.5x（禁止重演 `24r` 的 `68.8 s` 膨胀），运行时间记录 5-run 分布与噪声区间。