# RFC-015: 跨帧 `.sym` 寻址折叠、`pointer_shape` `sret` 与静态访存消除

* **状态**: Proposed
* **关联分支**: `feat/rfc-014-online-pe`（基线 `35aed4f`）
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
3. **单一真相源（SSOT）**：运行期与 `constprop` 对槽位状态和访问权限的规则必须一致（`compiler/runtime/FrameStack.h:282-294`）；不在 `constprop` 中为运行期根本不维护的概念额外造规则。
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
  * `emit_call_sf_proto`（`LlvmStaticFrame.cpp:260-291`）在 `sret_shape_id > 0` 时使用调用方 `alloca` 返回，不再递增 `scratch_ops_counter`。
* **后续可选增强**：若 `sret` 指针参数与 `alloca` 仍影响 LLVM 将自递归转为循环，再评估对标量与 24B `PointerLayout` 使用直接返回值（`ret i64` / `ret { i64, i64, i8 }`）及 `tail` 调用优化。

### 3.2 切片 B：PE 折叠跨帧 `.sym` 寻址 `#block`（不新增原语）

**问题**：普通 `astinline` 无法消除 `#block`（因为 `#block` 创建新帧并使用 `#break`）。对于 `lib/std/syntax/functions.lang:19-61` 的 `fn_lookup_sym`，它本身就是沿着当前帧的 `__parent` / `__fn_env` 字段逐跳查找并 `#field(..., sym)` 返回。

**方案**：当 `PE` 能够静态求值完 `fn_lookup_sym` 的查找路径时，不保留 `#block(fn_lookup_sym, ...)`，而是直接按实际走过的跳数重建为纯 Core AST 表达式链：

* 0 跳（命中当前帧）：
  `#field(#this, sym)`
* 沿 `__parent` 走 *k* 跳（例如 *k = 1*）：
  `#field(#deref(#field(#this, __parent)), sym)`
* 沿 `__fn_env` 命中闭包环境：
  `#field(#field(<cur>, __fn_env), sym)`

**为什么可以直接下推到后端**：

* `LlvmBackend.cpp:890-905` 已经实现了 `#deref(StaticPlace)` 产出 `SymbolicFrame` 时的直接 `load i64` + `inttoptr` → `StaticPlace{is_frame=true}`。
* `try_step_static_field`（`LlvmStaticFrame.cpp:97-124`）已经实现了对 `StaticPlace{is_frame=true}` 的常量偏移步进。
* 因此，只要折叠出 `#field(#deref(#field(#this, __parent)), sym)` 链，无需新增 Core AST 原语即可直接消除整个 `fn_lookup_sym` 的 `#block` 调用、参数打包与返回。

**安全前提与回退**：

1. 仅当调用参数纯（无副作用）、`__parent` / `__fn_env` 链上每一步的帧与字段在 PE 期间唯一确定、且结果没有越过动态帧或被未知写入污染时才折叠。
2. 遇到动态 `__parent`、未知 `__fn_env` 或查找失败（返回 null 指针）时保留原 `#block`。
3. 折叠必须遵守 `pe.max_residual_nodes` 预算。
4. 需确认每一步 `#field` 得到的中间 `StaticPlace` 的 `frame_ptr` 与 `frame_shape` 在后端均完整可用（特别是外层帧经过 `scoped` `{}` 多层嵌套时，`__parent` 字段确实保存指向外层帧的 `PointerLayout`）。

**注**：此处不依赖 `field_path`；对于跨帧普通槽位，重建出的表达式链就是运行期 `fn_lookup_sym` 实际执行的寻址序列的精确特化。

### 3.3 切片 C：消除已证明安全指针上的 `lang_rt_deref` / `lang_rt_write`

**前置缺口**：目前 `Opt::ExprInfo`（`compiler/opt/AstConstProp.h:193-197`）只导出 `{ value, is_pure, frame }`，没有导出该 `#deref` / `#write` 是否已排除运行期 trap（null、`shape` 不匹配、`Uninitialized`、`immutable`），也没有导出目标槽位此时是否已处于 `SlotState::Live`。

**方案**：

1. 在 `ConstPropAnalysis`（`AstConstProp.h` 与 `AstConstPropBuiltins.cpp`）为 `#deref` / `#write` 表达式导出最小静态证明位（仅当 `constprop` 已确认不会触发对应运行期 trap 时置位）：
   * `#deref`：非空、shape 已知且与运行期规则一致（`slot_deref_allowed` 为真）。
   * `#write`：非空、shape 匹配、`mutability == 1` 且 `slot_write_allowed` 为真；另区分“写入前已 `Live`”与“需要把 `Uninitialized` 置为 `Live`”。
2. 在 `LlvmBackend.cpp:885-927`（`lower_memory_builtin`）：
   * 若 `ptr_val` 已是 `StaticPlace`，保持现有直接 `emit_load_static_place` / `emit_store_static_place` 路径。
   * 若 `ptr_val` 是 `TypedVal{SH_POINTER, ptr}` 且分析已证明安全：
     * 直接从 `ptr` 读取 `addr`（字段偏移 `0` 的 `i64`）并 `inttoptr`；
     * `#deref`：按已知目标 shape 直接 `load` / `memcpy` 到 `alloca`（返回 `TypedVal`），跳过 `materialize_dyn` 与 `lang_rt_deref`；
     * `#write`：若目标帧为 `alloca` 帧，或写入前已知为 `Live`（不会产生 `Uninitialized → Live` 状态变化），直接 `store` / `memcpy`，跳过 `materialize_dyn` 与 `lang_rt_write`。
3. 其余未证明安全的路径保持调用 `lang_rt_deref` / `lang_rt_write`。

### 3.4 独立重构项（切片 D）：`SymbolicSlot`、`field_path` 与运行期语义对齐

**现状事实核对**：

* 运行期（`compiler/runtime/FrameStack.h:282-294`、`FrameStack.cpp:124-150,335-338`、`Runtime.cpp:144-180`）**不维护 `field_path`**。它只通过 `find_slot_in_chain(ptr.addr)` / `find_direct_slot(addr - frame_addr())` 判断 `ptr.addr` 是否等于某条直接记录的起始偏移。
* `constprop` 在 `SymbolicSlot`（`compiler/opt/AstConstProp.h:68-76`）中额外维护了 `std::vector<uint32_t> field_path`，用途有二：
  1. 供 `read_field_at` / `write_field_at`（`AstConstPropBuiltins.cpp:457,614,688`）索引嵌套 `ShapedValue::known_fields`；
  2. 在 `#bind` / `#drop` / `#move` / `fold_block` 中用 `field_path.empty()` 拒绝子字段（`AstConstProp.cpp:159,184`、`AstConstPropBuiltins.cpp:358,386`、`PartialEval.cpp:510`）。
* 当结构体 `s` 与其首字段 `s.a` 的字节偏移都为 `0` 时，运行期按 `ptr.addr` 匹配无法区分两者，而 `constprop` 的 `field_path.empty()` 会拒绝 `s.a`——**这里存在 `constprop` 与运行期语义不一致**。

**决策**：

* 本切片**不阻塞**切片 A/B/C。
* 若后续实施减法重构，目标为：
  1. 对齐 `constprop` 与运行期关于 `ptr.addr == entry.addr` 的判定规则（SSOT 收敛到 `FrameStack.h`）；
  2. 评估移除 `SymbolicSlot`，统一使用 `ShapedValue(PointerLayout)` + `SymbolicAddr`（需实测去掉扁平 `SymbolicSlot` 后 `opt/` 的内存分配与分析耗时影响，并解决 `read_field_at`/`write_field_at` 如何定位嵌套字段的问题）。

---

## 4. 实施顺序与删减清单

| 切片 | 内容 | 删除 / 消除 | 主要涉及文件 |
| --- | --- | --- | --- |
| **A** | `pointer_shape` 定长 24B `sret` | 删除 `compute_proto_sret_shape` 与 `emit_static_block_placed` 中的 `!= ptr_sl` 排除 | `compiler/backend/LlvmStaticFrame.cpp` |
| **B** | 跨帧 `.sym` 寻址 `#block` 折叠为 `#field`/`#deref` 链 | 消除外层帧查找的 `#block(fn_lookup_sym, ...)` | `compiler/opt/PartialEval.cpp`（及必要的路径记录逻辑） |
| **C** | 已知安全 `TypedVal{SH_POINTER}` 直接访存 | 消除安全路径上的 `materialize_dyn` + `lang_rt_deref`/`lang_rt_write` | `compiler/opt/AstConstProp.h`, `AstConstPropBuiltins.cpp`, `compiler/backend/LlvmBackend.cpp` |
| **D（独立）** | `field_path` 语义对齐与 `SymbolicSlot` 减法评估 | 评估删除 `SymbolicSlot` 与 `try_resolve_frame_addr_slot` | `compiler/opt/*`, `compiler/analysis/StaticAnalysis.cpp`, `compiler/backend/LlvmStaticFrame.cpp` |

---

## 5. 风险与未决问题

1. **切片 B 路径提取**：需要确定最干净的表达方式——是在 `eval_block` 评估 `fn_lookup_sym` 时直接识别并记录 `{ parent_hops, env_sym?, target_sym }`，还是通用地记录 `SymbolicFrame` 的可达 `__parent`/`__fn_env` 链（避免写死对 `fn_lookup_sym` 具体 AST 结构的脆弱模式匹配）。**倾向后者**：基于帧图/抽象值语义推导 `#this -> __parent -> ... -> sym` 路径，而不是匹配特定 Stdlib 源码形状。
2. **切片 B 对 `static_frame` 准入的影响**：将跨帧查找展开成 `#field(#deref(#field(#this, __parent)), sym)` 后，需核对 `static_analysis.dl` 中 `frame_disqualified`、`sf_needs_runtime_frame` 与 `cp_frame_ptr_slot` 是否仍保持正确判定，不引入误降级。
3. **切片 C 与 `clobber` 的交互**：静态访存证明必须尊重现有的 `clobber_current_frame` / `clobber_all_frames` / `clobber_escaped_frames`，不弱化任何副作用屏障。

---

## 6. 验证计划

每个切片完成后单独执行：

1. `python3 scripts/check_arch.py`
2. Core / LLVM / ASan 预设构建与 `ctest --output-on-failure -j`（C++ 零 `-Wall -Wextra` 警告）
3. 语义差分测试（解释器 vs AOT），重点覆盖：
   * 切片 A：返回 `pointer_shape` 的静态 `#block` 与递归 `lang_sf_proto_*`；
   * 切片 B：多层 `{}` 嵌套访问外层变量、闭包 `__fn_env` 访问、动态 `__parent` 回退、查找失败返回 null；
   * 切片 C：`Uninitialized` `#deref` 仍 trap、immutable `#write` 仍 trap、`Uninitialized` `#write` 在运行时帧正确转 `Live`。
4. 独立运行 `wrap_with_state`、`scoped` 与 `scripts/run_bench.py --build-dir build-llvm --runs 5 --markdown`，记录 `scratch_*`、`lang_rt_deref`、`lang_rt_write`、`blk_fn` 数量与中位耗时变化。
