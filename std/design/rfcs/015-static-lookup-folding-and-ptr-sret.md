# RFC-015: 跨帧 `.sym` 寻址折叠、`pointer_shape` `sret` 与静态访存消除

* **状态**: Proposed
* **关联分支**: `feat/rfc-015-static-lookup-and-sret`（PR #112 合并后从 `feat/rfc-014-online-pe` 切出；调研基线 `35aed4f`）
* **前置背景**: RFC-006（StaticAnalysis & StaticFrame）、RFC-010（ConstProp 契约与 `SlotState` SSOT）、RFC-013（Static Frame `alloca`）、RFC-014（Online PE）

## 1. 背景与现状指标

在 `35aed4f` 之后，`wrap_with_state`（外层 `res := { ... }`，内层仍保留 `(...)` 与手动 `#drop`）与 `scoped`（每个 `while`/`if` 体都用 `{ ... }` 包裹，对齐 C++ 作用域）已经能够把主循环全部静态化（`alloc=0, bind=0, blk_fn=0`），但仍存在明显运行时开销：

* `wrap_with_state`：**`9.8150 ms`**（`obj=485,072 B`, `sf_defs=15`, `push_sf=7`）
  * 最热循环 `lang_sf_proto_598`: `lines=191, alloc=0, bind=0, write=1, blk_fn=0, scratch=49, self_call=1, tail=0`
* `scoped`：**`23.6927 ms`**（`obj=480,544 B`, `sf_defs=22`, `push_sf=7`）
  * 最热循环 `lang_sf_proto_642`: `lines=236, alloc=0, bind=0, write=1, blk_fn=0, scratch=74, self_call=1, tail=0`

根因集中在三处相互独立的地方：

1. **跨帧 `.sym` 寻址 `#block` 未消除**：Layer 1 的 `$.sym`（`lib/std/syntax/functions.lang:19-61`）展开为 `#block(fn_lookup_sym, F, __parent, #this, F, sym, <sym>, F)`。`PartialEval.cpp:503-532` 的 `fold_block` 仅在 `slot->frame_id == parent.frame_id && slot->field_path.empty()` 时折叠为 `#field(#this, sym)`；一旦 `sym` 落在外层帧，整个 `#block(fn_lookup_sym, ...)` 被完整保留。
2. **`pointer_shape` 被排除在定长 `sret` 之外**：`LlvmStaticFrame.cpp:45-61`（`compute_proto_sret_shape`）和 `LlvmStaticFrame.cpp:342-345`（`emit_static_block_placed`）显式排除了 `pointer_shape`（`!= ptr_sl`），导致 `lang_sf_proto_*` 每次返回 24B `PointerLayout` 都走 `%LangVal` + `lang_rt_scratch_alloc(24)` + `lang_rt_scratch_commit` + `lang_rt_scratch_reset`。
3. **已知静态指针退回 `lang_rt_deref` / `lang_rt_write`**：`LlvmBackend.cpp:885-927` 的 `lower_memory_builtin` 只识别 lowering 期间的 `StaticPlace`；指针一旦经由 `pointer_shape` 槽位或函数返回变成 `TypedVal{SH_POINTER, alloca [24B]}`，就无条件调用 `materialize_dyn` + `lang_rt_deref` / `lang_rt_write`。

此外，在排查过程中确认了一项 `constprop` 与运行期之间的表示/语义差异（`SymbolicSlot::field_path`），本 RFC 一并记录并拆分为独立重构项。

---

## 2. 设计原则

1. **不新增 Core AST 原语**：保持 `compiler/ast/Ast.h` 中现有原语集合不变；跨帧寻址折叠优先复用现有的 `#field` / `#deref` / `__parent` / `__fn_env` 组合表达。
2. **不引入无依据的前置条件**：
   * `sret` 与 `scratch` 仅改变 24B `PointerLayout` 结构体本身的存放位置，不改变 `addr` 字段指向哪里。运行时 `lang_rt_scratch_commit` / `lang_rt_finish_frame_break`（`compiler/aot/AotBridge.cpp:133-167`）没有任何悬空检查，因此 `pointer_shape` 走 `sret` 不以“不悬空保证”为前提。
   * 在 `compiler/analysis/static_analysis.dl:169-174` 中，`frame_escapes` 仅涵盖 `#resume` 和 `proto_may_escape_this`（FFI）；内部 `lang_sf_proto_*` 之间返回外层帧指针不是逃逸。
3. **保守安全证明（must-hold）**：消除运行期检查的静态证明必须跨所有可达访问路径全合取成立，且不漏掉运行期状态迁移或形状校验。
4. **独立可测切片**：性能修复切片与 `SymbolicSlot` 表示重构分开推进，避免混改。

---

## 3. 方案设计

### 3.1 切片 A：允许 `pointer_shape` 走静态内部函数定长 24B `sret`

**目标**：消除 `lang_sf_proto_*` 返回 `PointerLayout` 时的 `lang_rt_scratch_alloc(24)` / `lang_rt_scratch_commit` / `lang_rt_scratch_reset`。

* **删除**：
  * `compiler/backend/LlvmStaticFrame.cpp:47,55,58`（`compute_proto_sret_shape`）中的 `brk_sl != ptr_sl` / `root_sl == ptr_sl` 排除判断。
  * `compiler/backend/LlvmStaticFrame.cpp:342-345`（`emit_static_block_placed`）中的 `fsum.break_shape != ptr_sl` 排除判断。
* **不变性检查**：
  * `PointerLayout` 是固定 24B（`{ i64 addr, i64 shape, i8 mut, [7 x i8] pad }`，`LlvmBackend.cpp:51`）。
  * `emit_store_lowered_to_ptr`（`LlvmBackend.cpp:501-541`）的 `ConstAstVal` / `TypedVal` / `StaticPlace` / `DynVal` 四个分支均已支持 `SH_POINTER`。
  * `materialize_dyn(StaticPlace)`（`LlvmBackend.cpp:565-572`）与 `emit_store_lowered_to_ptr(StaticPlace)`（`LlvmBackend.cpp:532-534`）共用 `emit_store_static_place_as_ptr` → `emit_store_pointer_layout`（`LlvmBackend.cpp:414-423,485-499`），其中 `mut` 按 `i64` 写入偏移 16（已清零 7B padding），行为完全一致。
  * `emit_call_sf_proto`（`LlvmStaticFrame.cpp:260-291`）在 `sret_shape_id > 0` 时使用调用方 `alloca` 返回，不再递增 `scratch_ops_counter`。
* **指标预期说明**：
  * 单独完成切片 A 时，`emit_call_sf_proto` 返回 `TypedVal{SH_POINTER, sret_alloca}`，但在切片 C 落地前，紧随其后的 `#deref`/`#write` 仍会调用 `materialize_dyn` + `lang_rt_deref`/`lang_rt_write`。
  * 因此切片 A 的验收聚焦 `lang_sf_proto_*` 返回路径的 `scratch_*` 调用下降（不要求 `lang_rt_deref`/`lang_rt_write` 同步归零）。
* **后续可选增强**：若 `sret` 指针参数与 `alloca` 仍影响 LLVM 将自递归转为循环，再评估对标量与 24B `PointerLayout` 使用直接返回值（`ret i64` / `ret { i64, i64, i8 }`）及 `tail` 调用优化。

### 3.2 切片 B：PE 折叠跨帧 `.sym` 寻址 `#block`（不新增原语）

**问题**：普通 `astinline` 无法消除 `#block`（因为 `#block` 创建新帧并使用 `#break`）。对于 `lib/std/syntax/functions.lang:19-61` 的 `fn_lookup_sym`，它本身就是沿着当前帧的 `__parent` / `__fn_env` 字段逐跳查找并 `#field(..., sym)` 返回。

**方案**：当 `PE` 能够静态确定目标槽位及从当前 `FrameEnv` 出发的查找路径时，不保留 `#block(fn_lookup_sym, ...)`，而是直接重建为纯 Core AST 表达式链：

* 0 跳（命中当前帧）：
  `#field(#this, sym)`
* 沿 `__parent` 走 *k* 跳（例如 *k = 1*）：
  `#field(#deref(#field(#this, __parent)), sym)`
* 沿 `__fn_env` 命中闭包环境：
  `#field(#field(<cur>, __fn_env), sym)`

**路径推导方式**：

* 不写死匹配 `fn_lookup_sym` 的 AST 源码形状，而是基于当前 `FrameEnv` 沿 `__parent`（及末跳可选 `__fn_env`）做 BFS / 逐跳查找目标 `slot->frame_id`。
* 每跳必须校验对应 `__parent`（或 `__fn_env`）槽位处于 `Live` 且值唯一确定为 `SymbolicFrame`；最终命中的 `FieldEntry` 必须与 `slot->offset` / `alloc_id` / `mutability` 完全一致；任一步不满足或找不到路径则安全回退原 `#block`。

**为什么可以直接下推到后端**：

* `LlvmBackend.cpp:890-905` 已经实现了 `#deref(StaticPlace)` 产出 `SymbolicFrame` 时的直接 `load i64` + `inttoptr` → `StaticPlace{is_frame=true}`。
* `try_step_static_field`（`LlvmStaticFrame.cpp:97-124`）已经实现了对 `StaticPlace{is_frame=true}` 的常量偏移步进。

**安全前提、关键风险与验证项**：

1. **种子检查（与现有 `fold_block` 一致）**：所有种子键为编译期常量 `SymbolId`，可变标志为常量 `Raw1`（`PartialEval.cpp:504-507`）。
2. **参数纯度与预算**：调用参数纯（无副作用）、路径未越过动态帧或被未知写入污染；折叠遵守 `pe.max_residual_nodes` 预算。
3. **关键风险：`sf->shape->is_complete()`**：`LlvmBackend.cpp:892-895` 要求 `#deref` 产出的 `SymbolicFrame` 满足 `sf->shape->is_complete()` 且在 `analysis_.static_frames` 中，才会降为 `StaticPlace{is_frame=true}`。在 `scoped` 多层 `{}` 场景下，若外层帧在子 `{}` 块**之后**仍有 `#allocate`/`#bind`，需先写定向用例验证该点拿到的外层 `SymbolicFrame` 是否仍满足 `is_complete()`；若不满足，展开出的 `#deref(#field(#this, __parent))` 会退回 `lang_rt_deref`。
4. **临时槽位消除**：`PartialEval.cpp:526` 的 `fold_block` 会把结果包成 `#allocate_val(out, args[1].val)`。折叠后 `.sym` 变为 `#allocate_val(#field(#deref(...), sym), F)`，需确认后续 Global Rewrite 或 `LlvmBackend` 能消除这层只读/一次性 `#move` 的 24B 临时槽位，避免增加帧体积。

### 3.3 切片 C：消除已证明安全指针上的 `lang_rt_deref` / `lang_rt_write`

**前置缺口**：目前 `Opt::ExprInfo`（`compiler/opt/AstConstProp.h:193-197`）只导出 `{ value, is_pure, frame }`，没有导出该 `#deref` / `#write` 是否已排除运行期 trap（null、`shape` 不匹配、`Uninitialized`、`immutable`），也没有导出目标槽位此时是否已处于 `SlotState::Live`。

**方案**：

1. **按 `(frame_id, Expr*)` 维护全访问合取（must-hold）的安全证明**：
   * 避免将安全位简单挂在跨帧聚合的 `records[expr]` 上导致不同帧/路径相互污染（复用 `frame_exprs` 同级的 `(frame_id, Expr*)` 键）。
   * 只要任意一次访问走了 `may_trap_self`、未知分支、目标类别不一致或缺少证明，必须将该条目的证明位合取拉回 `false`。
2. **证明条件（严格收敛）**：
   * **`#deref`**：非空、目标为**非 frame** 的定长已知 `target_shape`、`slot_deref_allowed` 为真（若需支持 `SymbolicFrame`，必须显式镜像 `LlvmBackend.cpp:890-905` 分支，不能混走定长 `load`）。
   * **`#write`**：非空、目标为非 frame 的定长已知 `target_shape`、**显式要求 RHS shape 已知且与 `target_shape` 相等**（注意 `AstConstPropBuiltins.cpp:657` 在 `val_sl == nullptr` 时不会 trap，但此时 shape 匹配并未被证明，必须拒绝直写）、`mutability == 1` 且 `slot_write_allowed` 为真。
   * **区分 `static_frame_alloca` 与 `sf_needs_runtime_frame`**：`sf_needs_runtime_frame` 为真的静态帧仍会 push 到 `coro.frames`，其 `Uninitialized -> Live` 状态迁移**不能跳过**。只有同时满足“所有访问指向的 `target_frame_id` 都映射到 `analysis_.static_frame_alloca`”**或**“所有访问在写入前已证明处于 `SlotState::Live`”时，才允许 `#write` 跳过 `lang_rt_write`。
3. **后端下推（`LlvmBackend.cpp:885-927`, `lower_memory_builtin`）**：
   * 若 `ptr_val` 已是 `StaticPlace`，保持现有 `emit_load_static_place` / `emit_store_static_place` 路径。
   * 若 `ptr_val` 是 `TypedVal{SH_POINTER, ptr}` 且上述 `(cur_sf_cp_fid, expr)` 证明成立：
     * 直接从 `ptr` 读取 `addr`（字段偏移 `0` 的 `i64`）并 `inttoptr`；
     * `#deref`：按已知定长 `target_shape` 直接 `load` / `memcpy` 到 `alloca`（返回 `TypedVal`），跳过 `materialize_dyn` 与 `lang_rt_deref`；
     * `#write`：直接 `store` / `memcpy`，跳过 `materialize_dyn` 与 `lang_rt_write`。
4. 其余未证明安全的路径保持调用 `lang_rt_deref` / `lang_rt_write`。

### 3.4 独立重构项（切片 D）：`SymbolicSlot`、`field_path` 与子字段语义

**现状事实核对**：

* 运行期（`compiler/runtime/FrameStack.h:282-294`、`FrameStack.cpp:124-150,335-338`、`Runtime.cpp:144-180`）**不维护 `field_path`**，仅通过 `find_slot_in_chain(ptr.addr)` / `find_direct_slot(addr - frame_addr())` 判断 `ptr.addr == entry.addr`。
* `constprop` 在 `SymbolicSlot`（`compiler/opt/AstConstProp.h:68-76`）中维护 `std::vector<uint32_t> field_path`，用于：
  1. 供 `read_field_at` / `write_field_at`（`AstConstPropBuiltins.cpp:457,614,688`）索引嵌套 `ShapedValue::known_fields`；
  2. 在 `#bind` / `#drop` / `#move` / `fold_block` 中用 `field_path.empty()` 拒绝子字段（`AstConstProp.cpp:159,184`、`AstConstPropBuiltins.cpp:358,386`、`PartialEval.cpp:510`）。
* 当结构体 `s` 与其首字段 `s.a` 的字节偏移均为 `0` 时，运行期无法区分两者；**这是运行期检查的欠近似（`PointerLayout` 未携带 `is_subfield`），而不是应该放宽 `constprop` 去迎合地址碰撞的理由**。

**决策**：

* 本切片**不阻塞**切片 A/B/C。
* 规范立场：对子字段执行 `#drop` / `#move` / `#bind` 本身应视为非法/UB。后续若评估删除 `SymbolicSlot`（统一到 `ShapedValue(PointerLayout)` + `SymbolicAddr`），必须**保留等价的 `is_subfield` 判定**并明确 `read_field_at`/`write_field_at` 的定位方式，而不是让 `constprop` 静默接受非法的 `#drop(.s.a)` / `#move(.s.a)`；同时实测 `opt/` 的内存分配与分析耗时影响。

---

## 4. 实施顺序与删减清单

| 切片 | 内容 | 删除 / 消除 | 主要涉及文件 |
| --- | --- | --- | --- |
| **A** | `pointer_shape` 定长 24B `sret` | 删除 `compute_proto_sret_shape` 与 `emit_static_block_placed` 中的 `!= ptr_sl` 排除 | `compiler/backend/LlvmStaticFrame.cpp` |
| **B** | 跨帧 `.sym` 寻址 `#block` 折叠为 `#field`/`#deref` 链 | 消除外层帧查找的 `#block(fn_lookup_sym, ...)` | `compiler/opt/PartialEval.cpp`（及路径推导逻辑） |
| **C** | 已证明安全 `TypedVal{SH_POINTER}` 直接访存（`(frame_id, Expr*)` must-hold） | 消除安全路径上的 `materialize_dyn` + `lang_rt_deref`/`lang_rt_write` | `compiler/opt/AstConstProp.h`, `AstConstPropBuiltins.cpp`, `compiler/backend/LlvmBackend.cpp` |
| **D（独立）** | 明确子字段 `#drop`/`#move`/`#bind` 规范并评估 `SymbolicSlot` 减法 | 评估删除 `SymbolicSlot` 与 `try_resolve_frame_addr_slot`（保留 `is_subfield` 语义） | `compiler/opt/*`, `compiler/analysis/StaticAnalysis.cpp`, `compiler/backend/LlvmStaticFrame.cpp` |

---

## 5. 风险与前置验证

1. **切片 B `sf->shape->is_complete()`**：实现前先构造“外层 `{}` 在内层 `{}` 之后仍有 `#allocate`/`#bind`”的定向用例，确认外层 `SymbolicFrame` 在后端是否满足 `LlvmBackend.cpp:892-895` 的静态化条件。
2. **切片 B `#allocate_val` 临时槽位**：核查折叠出的 `#allocate_val(#field(#deref(...), sym), F)` 在 Global Rewrite 与 `LlvmBackend` 之后是否会被消除或引发帧体积膨胀。
3. **切片 B 对 `static_frame` 准入的影响**：核对展开 `#field(#deref(#field(#this, __parent)), sym)` 后，`static_analysis.dl` 中的 `frame_disqualified`、`sf_needs_runtime_frame` 与 `cp_frame_ptr_slot` 是否保持预期判定。
4. **切片 C 与 `clobber` 的交互**：静态访存证明必须尊重现有的 `clobber_current_frame` / `clobber_all_frames` / `clobber_escaped_frames`，不弱化任何副作用屏障。

---

## 6. 验证计划

每个切片完成后单独执行：

1. `python3 scripts/check_arch.py`
2. Core / LLVM / ASan 预设构建与 `ctest --output-on-failure -j`（C++ 零 `-Wall -Wextra` 警告）
3. 语义差分测试（解释器 vs AOT），重点覆盖：
   * 切片 A：返回 `pointer_shape`（含 `StaticPlace`、`is_frame=true`、`is_subfield=true`）的静态 `#block` 与递归 `lang_sf_proto_*`；
   * 切片 B：多层 `{}` 嵌套访问外层变量（含块后新增 `#allocate`/`#bind`）、闭包 `__fn_env` 访问、动态 `__parent` 回退、查找失败返回 null、非常量种子键/mut 标志回退；
   * 切片 C：`Uninitialized` `#deref` 仍 trap、immutable `#write` 仍 trap、RHS 为 `top` 时 `#write` 不走直写、`sf_needs_runtime_frame` 帧中 `Uninitialized` `#write` 正确转 `Live`、同一 `Expr*` 跨帧一安全一不安全时不误优化、`#deref` 结果为 `SymbolicFrame` 时不误走定长 `load`。
4. 独立运行 `wrap_with_state`、`scoped` 与 `scripts/run_bench.py --build-dir build-llvm --runs 5 --markdown`：
   * 切片 A 验收重点为 `scratch_*` 计数与返回路径耗时；
   * 切片 B/C 验收重点为 `blk_fn`、`lang_rt_deref`、`lang_rt_write`、`scratch_*`、帧体积与中位耗时变化。
