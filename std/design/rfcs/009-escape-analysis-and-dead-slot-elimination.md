# RFC-009: `AstConstProp` 原生逃逸分析与多轮死槽位/死绑定消除（DCE）

* **状态**：Draft

* **日期**：2026-12-19

* **关联文档**：`std/design/CORE_SPEC.md`、`std/design/rfcs/004-core-ast-constant-propagation.md`、`std/design/rfcs/006-constprop-driven-static-analysis-and-codegen.md`、Issue #34、Issue #89

## 1. 动机与问题根因

对 `tests/benchmarks/bench_loop.lang`（1.4 KB）进行 `LANG_PROFILE=1` 实测后，当前 AOT 前端 6 轮 `inline_small_protos <-> const_propagation` 迭代耗时 **35.6 s**（占总耗时 45.8 s 的 78%）：

| 轮次 | `AstInline` 新增节点 | `AstConstProp` 表达式数 | `intrinsic_evals` | `AstConstProp` 耗时 | 
| ----- | ----- | ----- | ----- | ----- | 
| Round 1 | +2,550 | 13,014 | 3,007 | 416.3 ms | 
| Round 2 | +8,185 | 22,569 | 8,539 | 1,113.1 ms | 
| Round 3 | +8,192 | 34,064 | 17,816 | 2,430.5 ms | 
| Round 4 | +8,192 | 46,460 | 40,505 | 5,754.5 ms | 
| Round 5 | +8,192 | 60,369 | 80,502 | 8,699.6 ms | 
| Round 6 | +8,191 | 76,386 | 167,690 | 16,713.9 ms | 

根因不在于 `AstInline` 的分层浅克隆策略（`max_inline_depth = 1` 本身用于与 `AstConstProp` 交替剪枝），而在于 **`AstConstProp` 缺少逃逸分析与死槽位/死绑定消除（DCE）**：

1. **已折叠的编译期模块绑定无法退出 AST**：`stage_target.lang` 在根帧绑定了 `mem`（50 KB `StructVal`，含约 20 个底层 helper proto）与 `libc`。第 1 轮 `AstConstProp` 已将所有实际引用折叠为直接的 `AstProtoVal` 字面量，但 `#bind(mem, #allocate_val(<StructVal>, false))` 属于有副作用原语，`Rewriter` 不会消除它们，导致死结构体永久残留。

2. **死定义驱动后续轮次无效膨胀**：后续 5 轮中，`AstInline` 持续对残留死 `StructVal` 中的未调用函数做浅克隆，`AstConstProp` 又在 `!opts.analyze_only` 模式下对每个新克隆的未调用副本执行 `run_dyn`（含循环展开与不动点迭代），造成 `intrinsic_evals` 暴涨 55 倍、耗时涨 40 倍。

3. **逃逸分析缺位**：现有 `collect_escaped_protos`（`AstConstProp.cpp:187-204`）仅为纯语法扫描，无法判断帧与槽位是否真正逃逸，既无法支撑健全的死绑定消除，也无法为 Issue #89（LLVM 栈提升 / `mem2reg`）提供帧逃逸信息。

### 设计原则

* **由 `AstConstProp` 原生承载，零独立图结构**：不另造 `DceContext`、不做二次 AST 遍历、不维护逆向依赖图与 worklist；直接复用现有 `FrameEnv`、`AbstractSlot`、`ExprRecord` 与外层多轮不动点循环。

* **`Analyzer` 与 `Rewriter` 彻底解耦**：`Analyzer` 不预判 `Rewriter` 的折叠规则（Rule 1 / Rule 2）；上一轮 `Rewriter` 消除 `#deref`、`#move` 和死 `#branch` 后，下一轮 `AstConstProp` 自然看到零读取的死槽位并消除其定义。

* **Pass 职责正交**：`AstInline` 维持纯结构化 AST → AST 变换，不做针对 `StructVal` 的特判；存活且可能逃逸的未调用 prototype 仍照常进行局部 `const_prop`。

* **与 LLVM `-O2` 清晰分工**：`AstConstProp` 剥离 Lang 元语义（帧、槽位、`Shape`、`Symbol`、`Prototype`、编译期模块与帧逃逸），底层标量 `mem2reg` / GVN / LICM / 循环优化交给 LLVM `-O2`。

## 2. 逃逸分析原理：指针来源与退化捕获（Pointer-Origin & Degradation Capture）

在 Lang 中，几乎所有局部变量操作都经过胖指针 `Pointer`：`$.x` 是 `#deref(#field(#this, x))`，`raii.lang` 会把 `.x`（`SymbolicSlot`）作为 `#block` 的 seed 传入 `mem.destroy` / `mem.move_into`，`#block(...)` 自身也在父帧分配匿名槽位并返回 `Pointer`。如果采用朴素规则（“指针传入 `#block` 或进入 `#break` 即标逃逸”），几乎所有真实程序中的局部变量都会被误判为逃逸，分析结果毫无实用价值。

参考 Choi et al. (1999) Connection Graph 与 Graal PEA（Stadler et al., 2014）的虚拟对象模型，本设计利用 `AstConstProp` 本身就是**跨过程抽象解释器**的特点，基于指针来源不变量（Pointer-Origin Invariant）构建健全且精确的逃逸分析：

### 2.1 核心不变量

在 Lang Core（`CORE_SPEC.md`）中，指向帧 $f$ 或槽位 $s$ 的运行时 `Pointer` 只能源自 `#this`、`#allocate`、`#allocate_val` 与 `#field`。只要 `AstConstProp` 全程以 `SymbolicFrame(f)` 和 `SymbolicSlot(s)` 跟踪这些指针，就能严格区分**向下借用（Non-escaping Borrow）**与**真正捕获（Escape / Capture）**。

### 2.2 两种不会触发逃逸的常见场景

1. **跨过程向下借用（Interprocedural Borrowing）**：

   * 当 `.x`（`SymbolicSlot(s)`）作为 seed 传入一个**已知**子 `#block`（例如 `mem.destroy`、`ops` 包装函数）时，**不标记逃逸**。

   * `AstConstProp` 会携带当前 `FrameStack` 进入子 `#block` 求值，子 `#block` 对 `SymbolicSlot(s)` 的所有 `#deref` / `#write` / `#field` 都在分析视野内；只要子 `#block` 未触发下述捕获条件，返回后 `s` 依然是非逃逸的。

2. **值传递 vs. 指针捕获（`#break` 与 `close_static_frame`）**：

   * `#break(val)` 返回纯标量值（如 `raw8`）**不导致任何帧或槽位逃逸**；只有当 `val` 内部包含 `SymbolicFrame` / `SymbolicSlot` 时才检查其去向（指向父/外层帧时仍作为 `SymbolicSlot` 保存在父帧匿名槽位中继续受追踪）。

   * `#block` 以 `FlowState::Normal` 结束时执行 `close_static_frame`，语义上是**按值拷贝**已绑定 `Live` 槽位内容到父帧结果槽位。这只会让这些被绑定槽位标记为**被读取（Live）**，**不导致子帧 `frame_id` 本身逃逸**（无任何指向子帧的指针流出，子帧仍可在 Issue #89 中安全提升为 LLVM `alloca`）。

### 2.3 触发逃逸的 4 类精确条件（Capture Boundary）

只有以下 4 类操作会真正失去指针身份或越出分析边界，触发 `mark_slot_escaped` / `mark_frame_escaped`（含对嵌套抽象值的传递逃逸）：

1. **别名精度退化（Degradation Capture）**：

   * 一旦持有 `SymbolicSlot(s)` 或 `SymbolicFrame(f)` 的值在 `join_values`（如两个不同槽位的指针在分支后合并）、`merge_branch_stacks`、`join_loop_stacks`、`weaken_all_mut` 或 `clobber_all_frames` 中退化为匿名 `ShapedValue(pointer_shape)` 或 `Top`，**在退化发生的当下**立即将 `s` / `f` 标记为逃逸。

2. **透明 `PointerLayout` 拆解**：

   * `PointerLayout`（24B：`{ addr: raw8, shape_ptr: raw8, mutability: raw1, __ptr_tag: {} }`）是透明布局。若程序对指向 `s` / `f` 的指针执行 `#field(ptr, addr)` 或其他破坏符号指针身份的操作（取出裸地址 `raw8`），视为退化捕获，立即标逃逸。

3. **不透明外部流出（Opaque Capture）**：

   * `SymbolicSlot` / `SymbolicFrame` 流入 `NativeProto`、FFI（`FfiProto` / `FfiBindPtrProto`）、`#new`（跨协程）、未知 `#evaluate(Top)` / `#block(Top)` 或 `#coro_root_frame` / `#caller`。

4. **动态符号寻址开放帧**：

   * `#field(#this, sym)` 中 `sym` 不是常量 `Symbol` 时，无法确定访问了帧内哪个绑定槽位，该帧标记为逃逸。

5. **保留到运行期的帧反射（`#shape(#this)` / 动态 `FieldMap` 遍历）**：

   * `ShapeLayout` 与 `FieldMapInline` 是透明布局；若 `#shape(#this)` 在运行期未被常量折叠消除（如动态 `mem.cleanup_unbound` / `mem.cleanup_all` 遍历帧内 `fields` 数组），则该帧的 `size`、`align`、`count` 与各 `FieldEntry` 均属可观测状态，帧标记为逃逸（既禁止删死槽位，也禁止 Issue #89 降级为裸 `alloca`）。

   * 若 `#shape(#this)` 及相关 `mem.cleanup_*` 分支在编译期已完全展开并折叠消失（例如纯 POD 槽位），运行期不存在任何反射读取，则**不触发**帧逃逸。

### 2.4 关键推论：非别名保证（Non-Aliasing Guarantee）

由上述 4 条边界可直接推出：

> **对于任何未触发捕获的槽位** $s$**，程序在运行期不可能存在任何匿名 `ShapedValue(pointer_shape)` 指向** $s$**。**

因此，当程序别处出现未知指针的 `#write(anon_ptr, val)` 或 `#deref(anon_ptr)` 时，它**只会影响已逃逸的槽位/帧**，不会把所有非逃逸局部变量一锅端地污染掉。这保证了分析在包含循环、分支与 RAII 的真实 Lang 代码中依然有实质收益。

## 3. 槽位标识与多轮 DCE 机制

### 3.1 槽位键：`SlotKey = (frame_id, alloc_id)`

```
using SlotKey = uint64_t;
inline constexpr SlotKey make_slot_key(uint32_t frame_id, uint32_t alloc_id) noexcept {
    return (static_cast<uint64_t>(frame_id) << 32) | static_cast<uint64_t>(alloc_id);
}


```

* **为什么用 `alloc_id` 而不用 `offset`**：`FrameEnv::drop_slot`（`AstConstPropLattice.cpp:321-330`）执行 LIFO 栈顶回收，释放后 `dyn.open_shape.size` 回退，下一次 `alloc_slot` 会复用同一 `offset` 但分配新的 `next_alloc_id++`。

* **为什么不需要带 `offset`**：单条路径内 `next_alloc_id` 严格单调递增，`(frame_id, alloc_id)` 已唯一标识一次分配，且与 `AstConstPropLattice.cpp:445` 的 `bad_new_slots` 键格式一致。

* **`#branch` 拷贝的保守性**：`eval_branch` 拷贝 `FrameStack` 后，两分支从同一 `next_alloc_id` 起步，可能产生相同 `SlotKey`。对 DCE 而言这是**保守且健全的**（最多互相保活、少消一个死槽位，绝不误删活槽位；若分支布局不一致，`merge_branch_stacks` 已置 `has_untracked_layout = true`）。

### 3.2 多轮自然收敛（Zero `Analyzer`/`Rewriter` Coupling）

不再在 `Analyzer` 里预判 `Rewriter` 会折叠哪些 `#deref` / `#move`，而是交给外层多轮优化循环自然完成：

* **第** $k$ **轮 `const_propagation`**：

  * `Analyzer` 按本轮实际求值记录所有 `#deref(ss)` / `#move(ss)` 命中的槽位到 `live_slots_`；

  * `Rewriter` 执行既有常量折叠（Rule 2）与常量 `#branch` 裁剪（Rule 1），**并消除本轮已证明为死（零读取、未逃逸、不被帧关闭观测）的槽位操作**。

* **第** $k+1$ **轮 `const_propagation`**：

  * 上一轮被折叠/裁剪掉的 `#deref` / `#move` 已经从 AST 中物理消失；

  * 对应槽位（如 `mem`、`libc` 的绑定槽位，或链式死临时槽位 `a := 1 ; b := $.a + 2 ;` 中的 `a`）自然变为零读取、未逃逸，在本轮直接被消除。

> **管线顺序协同**：目前 `tests/run_opt.lang:25-26` 与 `lib/std/build_llvm.lang:25-26` 每轮均为 `inline_small_protos` → `const_propagation`。后续可在进入 `inline_small_protos` 循环前先执行一轮 `const_propagation`（或调整顺序为 `const_propagation` → `inline_small_protos`），使死模块绑定在 `AstInline` 开始克隆前就被折叠并剔除。

### 3.3 健全性不变量

一个槽位操作节点 `e`（`#allocate` / `#allocate_val` / `#bind` / `#write` / `#touch` / `#drop`）可被消除，**当且仅当同时满足**：

1. **闭世界且未逃逸**：所属帧 `is_closed_world()` 且 `!escaped_frames_.contains(frame_id)`，且槽位本身 `!slot.escaped`。

2. **本轮无任何存活读取**：`!live_slots_.contains(k)`（任何本轮可达执行中的 `#deref` / `#move` 命中该槽位即入 `live_slots_`）。

3. **不被 `close_static_frame` 观测**：

   * 非 `root` 的 `#block` 以 `FlowState::Normal` 结束时，其帧内所有仍处于 `Live` 且已 `#bind` 的槽位会被打包进父帧结果结构体，**一律加入 `live_slots_`**（注意：这保活的是槽位，不标记子帧 `frame_id` 逃逸）。

   * 以下 3 类槽位不受帧关闭保活：所在帧仅经 `#break` / `Diverged` 退出；槽位从未 `#bind` 或在 `Normal` 退出前已 `#drop`；顶层 `root` 帧（入口契约不消费 `root` 关闭结构体，仅消费 `root` 求值结果）。

4. **不改变后续同名 `#bind` 冲突结果**：

   * `#bind(sym, ptr)` 禁止同名覆盖并返回 `raw1(0)`。若同一帧内某符号 `sym` 存在多次 `#bind` 尝试（前一次成功绑定，后一次依赖 `sym` 已占用而返回 `0`），前一条 `#bind` 不可消除（除非其对应槽位已提前 `#drop` 或后一条的返回值与副作用均不可观测）。

5. **DAG 共享节点一致性共识**：同一 `const Expr*` 可能在多个调用点或循环迭代中求值。只有当 `e` 至少被访问过一次、未命中未知目标（`!target_slots_unknown`）、且其所有历史目标槽位 $k \in \text{target\_slots}$ 全部满足 `!live_slots_.contains(k)` 与 `!escaped_frames_.contains(frame_id_of(k))` 时，`Rewriter` 才允许消除 `e`。

## 4. 数据结构与最小实现

所有改动集中在 `compiler/opt/`（`AstConstProp.h`、`AstConstPropInternal.h`、`AstConstProp.cpp`、`AstConstPropRewriter.cpp`），不改变对外 API 契约。

### 4.1 复用现有结构（仅增量字段）

```
// compiler/opt/AstConstPropInternal.h
struct AbstractSlot {
    uint32_t alloc_id = 0;
    AbstractValue value = AbstractValue::bottom();
    bool escaped = false;
};

struct FrameEnv : AbstractFrameShape {
    // ... 现有字段保持不变 ...
    bool escaped = false;
};

enum class SlotAccessKind : uint8_t { None, Op };

struct ExprRecord {
    // ... 现有字段保持不变 ...
    SlotAccessKind slot_access = SlotAccessKind::None;
    std::vector<SlotKey> target_slots; // 上限如 8，溢出则置 target_slots_unknown = true
    bool target_slots_unknown = false;
};


```

在 `AstConstProp.h` 中扩展 `FrameSummary` 与 `ConstPropStats`：

```
struct FrameSummary {
    // ... 现有字段保持不变 ...
    bool frame_escaped = true; // 供 Issue #89（LLVM 栈提升 / alloca）直接消费
};

struct ConstPropStats {
    // ... 现有字段保持不变 ...
    size_t eliminated_dead_slots = 0;
    size_t eliminated_dead_binds = 0;
    size_t eliminated_dead_writes = 0;
};


```

### 4.2 前向追踪（嵌入 `Analyzer::eval_builtin` 与 Lattice）

`Analyzer` 内仅维护 `live_slots_`（`std::unordered_set<SlotKey>`）与 `escaped_frames_`（`std::unordered_set<uint32_t>`）：

1. **退化捕获钩子**：在 `join_values`、`merge_branch_stacks`、`join_loop_stacks`、`weaken_all_mut`、`clobber_all_frames` 中，若原本为 `SymbolicSlot` / `SymbolicFrame` 的值退化为匿名 `ShapedValue(pointer_shape)` 或 `Top`，立即触发对应槽位/帧的逃逸标记。

2. **`#field`**：

   * 若对 `SymbolicSlot` / `SymbolicFrame` 取出 `PointerLayout` 的裸地址字段（`addr`），触发退化捕获标逃逸；

   * 若对开放帧 `#field(#this, sym)` 传入非常量 `Symbol`，标该帧逃逸。

3. **`#allocate` / `#allocate_val` / `#bind` / `#write` / `#touch` / `#drop`**：

   * 命中已知 `SymbolicSlot` 时登记 `slot_access = Op` + `SlotKey`；否则置 `target_slots_unknown = true`；

   * `#write(dst, val)` 中若 `dst` 为已逃逸槽位或属于已逃逸帧，对 `val` 执行传递逃逸标记；

   * 向下借用（将 `SymbolicSlot` 作为已知 `#block` 的 seed 传入）**不标逃逸**。

4. **`#deref` / `#move`**：

   * 命中已知 `SymbolicSlot` 时将其 `SlotKey` 加入 `live_slots_`；

   * 命中匿名/未知指针时，仅影响已逃逸槽位（得益于 2.4 的非别名保证）。

5. **帧退出与 `FrameSummary` 汇总**：

   * `#block` 退出时，`frame_escaped = done.escaped || !done.is_closed_world()`（多次访问合并取 `||`）；

   * 非 `root` 的 `#block` 以 `FlowState::Normal` 结束时，将帧内所有 `Live` 且已 `#bind` 的槽位加入 `live_slots_`（不标子帧逃逸）；

   * `root` 帧结束时，若顶层返回值包含 `SymbolicFrame` / `SymbolicSlot`，执行传递逃逸标记。

6. **不透明调用**：`NativeProto` / FFI / `#new` / `#coro_root_frame` / `#caller` / 未知 `#evaluate` 或 `#block` 按 2.3 节标逃逸；`live_slots_` 与 `escaped_frames_` 在循环不动点迭代中单调递增，天然收敛。

### 4.3 保副作用重写（`AstConstPropRewriter`）

在 `Rewriter` 中增加 `rewrite_for_effect(expr)`（返回值被丢弃时的重写；返回 `nullptr` 表示表达式纯且可完全剔除）：

| 死槽位操作节点（Core Builtin） | 值位置被使用 | 值位置被丢弃（`SequenceExpr` 非尾项） | 
| ----- | ----- | ----- | 
| `#allocate(shape, mut)` | 保留副作用后返回 `Unit` | 仅保留不纯子表达式；全纯返回 `nullptr` | 
| `#allocate_val(init, mut)` | 同上 | 仅保留不纯子表达式；全纯（如 `StructVal`）返回 `nullptr` | 
| `#bind(sym, slot_expr)` | 保留副作用后返回折叠出的 `raw1`（`1` / `0`） | 仅保留不纯子表达式；全纯返回 `nullptr` | 
| `#write(slot_expr, val)` | 保留副作用后返回 `Unit` | 仅保留不纯子表达式；全纯返回 `nullptr` | 
| `#touch(slot_expr)` / `#drop(slot_expr)` | 保留副作用后返回 `Unit` | 仅保留 `slot_expr` 副作用；纯则返回 `nullptr` | 

`SequenceExpr` 规范化规则：

* 对 `items[0 .. n-2]` 调用 `rewrite_for_effect`，过滤 `nullptr`；

* 对尾项 `items[n-1]` 按当前上下文（Value 或 Effect）重写；

* 剩余 1 项时直接解包为该项；全空且处于值位置时返回 `ValueExpr(Unit)`。

* **Trap 保守性**：`TrapPolicy::PreserveRuntimeTrap` 下，任何 `rec->pure == false` 的子表达式都会完整保留，绝不吞掉运行时 trap 或副作用。

示例（真实 Lang Layer 1 语法）：

```
! 第 1 轮：x := #allocate_val(1, $.T_raw) ; 的读取 $.x 被折叠为 1 !
! 第 2 轮：x 零读取且未逃逸，#allocate_val 与 #bind(x, ...) 被剔除 !
_T := true ; T_raw := $._T.__raw ;
x := #allocate_val(1, $.T_raw) ;
y := $.x + 2 ;
$.y


```

## 5. 与现有管线及后续 RFC 的协同

* **与 `AstInline` 协同**：无需改动 `AstInline`。第 1 轮 `const_propagation` 折叠 `mem.*` / `libc.*` 引用后，下一轮剔除根帧死绑定，后续轮次不再克隆死 `StructVal` 内的未调用函数。

* **与未调用 Prototype 协同**：真正逃逸出去或存活的未调用 proto 保留在 AST 中，继续接受 `run_dyn` 局部常量传播。

* **与 Issue #89（LLVM 栈提升 / `mem2reg`）协同契约**：两者共享同一套 Pointer-Origin 逃逸分析底座，但关注粒度不同——**`frame_escaped`（Issue #89）是 DCE 判定条件的严格子集**：

  | 维度 | DCE（本 RFC） | Issue #89（LLVM `alloca` 提升） | 
  | ----- | ----- | ----- | 
  | 核心问题 | 槽位是否被读、被反射/关闭观测或流出 | 帧地址是否逃出 `#block` 词法生命周期或需要运行期 `FieldMap` | 
  | 粒度 | 槽位级（`AbstractSlot`）为主，帧级为辅 | 帧级（`FrameEnv`） | 
  | `close_static_frame` | 保活已绑定槽位 | **不逃逸**（按值拷贝后子帧即销毁） | 
  | 跨过程借用（传 `.x` 给已知 `#block`） | 若子 `#block` 读取则保活槽位 | **不逃逸**（只要指针未捕获，传 `&alloca` 在 LLVM 中合法） | 
  | 运行期 `#shape(#this)` / 动态 `FieldMap` | 禁止删死槽位 | **逃逸**（需保留动态帧元数据） | 

  * `FrameSummary::frame_escaped` 直接喂给 `LlvmBackend`，对满足 `is_static_layout && !frame_escaped` 的 `#block` 发射 LLVM `alloca`，将后续标量优化交棒给 LLVM `mem2reg` / `SROA`。

  * **C++ 风格作用域写法契约**：在 Lang 中，以显式 `#block` 建立词法作用域、用 `#break(val)` 返回结果（或在正常退出前 `#drop` 临时槽位）、不将指向本帧的 `Pointer` 泄漏至外部捕获边界、且不保留运行期 `#shape(#this)` 反射，即可在编译期满足 `is_static_layout && !frame_escaped`，稳定获得 Issue #89 的静态帧提升。

* **与 RFC-007（`ProtoDesc` 分离）协同**：完全正交。先落地本 RFC 压缩编译耗时，可大幅加速 RFC-007 的开发与 3-way diff 验证。

## 6. 分阶段实施与验收标准

1. **Phase 1（指针来源逃逸追踪 + `FrameSummary::frame_escaped`）**：

   * 在 `AstConstPropInternal.h` / `AstConstProp.cpp` / `AstConstPropLattice.cpp` 实现 `SlotKey`、`FrameEnv::escaped`、`AbstractSlot::escaped`、4 类精确捕获钩子与 `FrameSummary::frame_escaped`。

   * 在 `compiler/tests/AstConstPropTest.cpp` 补充逃逸分析单元测试：跨过程借用不逃逸、`#break` 标量与 `close_static_frame` 值拷贝不逃逸、`join_values` 指针退化捕获、透明 `PointerLayout` 取 `.addr` 捕获、未知指针写入不污染非逃逸局部槽位。

2. **Phase 2（多轮死槽位消除 + `rewrite_for_effect`）**：

   * 在 `AstConstPropRewriter.cpp` 实现 `rewrite_for_effect` 与 `SequenceExpr` 规范化。

   * 补充 DCE 单元测试：死 `#bind`/`#allocate_val` 多轮消除、折叠读取后消除整个 `StructVal` 模块绑定、不纯 `init` 副作用保留、`#block` 正常退出保活绑定槽位但不标子帧逃逸、DAG 共享节点一活一死不误删、`PreserveRuntimeTrap` 不吞 trap。

3. **Phase 3（端到端验证与基准对比）**：

   * `ctest` 全部 14 个 C++ 测试 suite + ASan/UBSan 通过；

   * Layer 1 全量测试与 `scripts/run_diff_test.py` 3-way 差分测试 100% 一致；

   * `bench_loop.lang` 在 `LANG_PROFILE=1` 下验证逐轮节点数、`intrinsic_evals` 与编译耗时显著下降（并对比在 `run_opt.lang` / `build_llvm.lang` 中先跑 `const_propagation` 的效果）。

### 非目标（Non-Goals）

* 不在 `Analyzer` 内耦合 `Rewriter` 折叠预测，也不在 `AstConstProp` 中维护独立 ADCE 依赖图/worklist。

* 不实现通用标量 CSE / GVN / LICM（由 LLVM `-O2` 负责）。

* 不修改 `AstInline` 的纯结构化 Pass 边界。

## 7. 实施演进补充：正交块/解引用/移动折叠与实测结果

在 `bench_loop.lang` 实测中，仅做单槽位死代码消除虽可在第 1 轮彻底清除未使用的 `mem` / `libc` / `cli` 模块，但 Layer 1 的每次赋值与控制流生成的 `#branch(#move(#block(... eq_shape ...)), ...)` 与 `#branch(#deref(#block(... is_pod ...)), ...)` 在分支折叠后仍残留大量无外部副作用的死 `#block`，被后续轮次的 `AstInline` 指数放大。

在不引入任何语法特判的前提下，基于 `SymbolicSlot` 与帧级外部副作用追踪（`FrameEnv::has_external_effect`）补充三条正交等价变换，与多轮死槽位消除自然咬合：

1. **无外部副作用且返回常量的 `#block` → `#allocate_val(C, is_mut)`**：子帧内仅含帧局部槽位操作、未修改任何外层帧、无 FFI/IO/trap 且返回编译期常量 `C` 时，等价于在当前帧直接分配该常量槽位（保留有副作用实参）。
2. **结果为常量的 `#deref(p)` → `(p ; C)`**：确定不 trap 且结果恒为常量 `C` 时剥离读操作（`p` 无副作用时化简为 `C`；弃值上下文下直接剥离 `#deref`）。
3. **结果为常量的 `#move(p)` → `(#drop(p) ; C)`**：`#move` 在 `SymbolicSlot` 语义上即“读取 + 释放”；拆出常量 `C` 并保留 `#drop(p)` 后，若该槽位在下一轮再无其他读取且未逃逸，死槽位消除自动连同分配、绑定与 `#drop` 一并清除。

同时针对 DAG 共享节点补充了一致性不变量：当共享槽位操作节点的目标槽位集合超过容量上限退化为未知目标时，立即将已有及后续目标槽位标活，避免调用方 `#bind` 被删而共享 `#drop` 留存。

### `bench_loop.lang` 实测结果（Release，6 轮优化）

| 指标 | 基线（优化前） | 仅单槽位 DCE | 完整实现（+ 三条正交规则） | 相对基线 |
| :--- | :---: | :---: | :---: | :---: |
| 总耗时（parse + 6 轮优化 + 运行） | 45.85 s | 37.05 s | **13.11 s** | **3.5×** |
| 6 轮优化循环耗时 | ~37.4 s | ~29.4 s | **~5.07 s** | **7.4×** |
| 第 6 轮 AST 体积 | ~14.9 MB（导出爆栈） | ~14+ MB（导出爆栈） | **2.2 MB（30,759 行）** | **~6.8×** |
| `field_map.count` / `.at` 求值次数 | 61,507 / 40,582 | 63,594 / 41,976 | **10,751 / 7,366** | **~5.7×** |
| 运行期 `interpreter.run` | 1,413.6 ms（+402,992 `eval_proto`） | 1,323.7 ms（+396,544） | **1,003.2 ms（+179,876）** | `eval_proto` **−55%** |
