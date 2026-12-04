# RFC-002: 统一 `frame_stack` 静态帧、两阶段原地闭合与 `dst_ptr` 统一返回协议

- **状态**：Implemented（ADR-0004 PR 3 已实现并验证）
- **日期**：2026-12-04
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`
- **关联 Issue**：#73（ADR-0004 主跟踪）

---

## 1. 背景与目标

在 PR 1（`VirtualStack` + 统一 `Value{shape_addr, ptr}`）、PR 2（动态 `OpenFrame` 迁移至 `frame_stack` + `FrameDesc` 变体）与 PR 2b（`#new` 显式栈容量）合并后，当前仅剩最后一块割裂：

1. **静态帧双轨割裂**：LLVM 后端的静态帧仍分配在 C 栈 `alloca` 上，不压入 `Coroutine::frames`，导致 `static_analysis.dl` 被迫保留 `transitive_from_child` 连坐规则（子帧不合格则沿 `frame_parent` 否决全部祖先帧）。
2. **开放静态性与闭合静态性未解耦**：当前 `StaticFallthroughPlan` 仅对 `static_frame` 计算，未对“开放动态、闭合静态”的子帧推导其 `#block` 求值结果 shape。
3. **闭合路径冗余拷贝**：动态帧 fallthrough 闭合时先打包到 `scratch_stack`、弹栈、再 `parent.allocate_val` 二次拷贝回 `frame_stack`，违背 `#block` 直接在父帧落槽并返回 fatptr 的零拷贝初衷。
4. **特判膨胀**：`#deref(#block(...))` 存在 `unwrap_deref` 特判，破坏了“`#block` 一定在父帧产生槽并返回 fatptr”的统一语义。

注：`scratch_stack` 仍然保留，职责与 `frame_stack` 正交——`frame_stack` 管理帧与槽位生命周期，`scratch_stack` 承载不对应已有帧槽的表达式级短命右值（如 24B `PointerLayout` 返回值、算术/字节拼接临时结果、FFI 返回值以及即将随子帧弹栈失效的 `#break` 值）。

本 RFC 确立 PR 3 的核心设计：
- **动/静开放帧全部在 `coro->frame_stack` 栈顶分配**并统一压入 `Coroutine::frames`（弹栈统一复用 `pop_frame()`；开放帧 `open_shape->size` 统一维护**真实字节跨度**）。
- **单一 `uint8_t* dst_ptr` 统一返回协议**：静态父帧传预留槽地址，动态父帧传当前 `frame_stack.mark()`（栈顶），**彻底消除 `nullptr` 判别与 2×2 分类讨论**；不携带 `expected_shape`（由 Soufflé 静态证明）也不携带 `is_mut`（由父帧登记槽位时设置）。
- **单一两阶段原地闭合算法通吃全部 4 种动/静父子组合**：先算闭合 `ShapeLayout`（动态子帧按原 `offset` 排序后重新计算紧凑对齐偏移 `closed_off[i]`），再 Pass 1 向前紧密整理 + Pass 2 向后对齐展开，统一栈顶恢复 `reset(max(saved_sp, aligned_dst + total_sz))`；动态开放帧 ZST +1 完全归动态父帧处理，静态开放帧 ZST 占 0B 且静态字段 `#drop` 为 no-op。
- **“开放静态”与“闭合静态（含 `#break`）”正交分离**，统一预留匿名槽分析接口（覆盖 `#block` / `#allocate` / `#allocate_val` 三类产槽原语），移除 `transitive_from_child` 并由静态分析保证静态父帧永不被动态子帧 `#drop`。

---

## 2. 核心设计决策

### 2.1 开放帧统一在栈顶分配、真实 `size` 与静态帧槽语义

- **全部开放帧在 `frame_stack` 栈顶分配**：
  - **动态帧**：`Coroutine::push_frame()` 记录 `saved_sp = base_ptr = frame_stack.mark()`，槽位按需在 `frame_stack` 栈顶 bump 分配。
  - **静态帧**：不再使用 C 栈 `alloca`，而是通过 `Coroutine::push_static_frame(body_size, align, open_shape)` 在 `frame_stack` 栈顶记录 `saved_sp = frame_stack.mark()`、按 `align` 一次性 bump 分配 `body_size` 字节得到 `base_ptr`（`saved_sp <= base_ptr`），并压入 `FrameDesc{base_ptr, saved_sp, open_shape}`（复用 PR 2 预留的 `std::variant<const ShapeLayout*, std::unique_ptr<DynamicFrame>>`，零堆分配）。
  - 弹栈 **100% 复用 `Coroutine::pop_frame()`**（不新增 `pop_static_frame`）。
- **开放帧 `open_shape->size` 统一使用真实大小**：
  - **静态开放帧**：`open_shape.size = layout.body_size`、`open_shape.align = layout.max_align`，直接复用 `emit_static_shape_gv` 发射 `.rodata` `ShapeLayout`（若开放帧布局与闭合结构体完全同构则天然共享同一 `.rodata` 常量；布局不同则 `hash_ast_shape` 自然区分）。
  - **动态开放帧**：初始 `open_shape.size = 0, align = 1`，每次在当前帧分配/登记槽位后同步维护 `open_shape.size = frame_stack.mark() - base_ptr`（即当前帧在 `frame_stack` 上的真实占用跨度）。同步更新 `test_step3.cpp` 中的协程帧反射断言。
- **静态开放帧 ZST 与 `#drop` 语义**：
  - **ZST 不步进 1 字节**：静态帧槽位全部在编译期按 `sym_id` / `expr_id` 解析，不走 `addr_to_idx` 反查，因此静态开放帧内 ZST 直接占 0B（仅动态开放帧在 `DynamicFrame` 内对 ZST 做 +1 步进以保证 `addr_to_idx` 唯一）。
  - **静态字段 `#drop` 为运行期 no-op**：内存随 `pop_frame()` 一次性回收，闭合剔除由编译期 `StaticFallthroughPlan` 静态完成，同 shape 重绑直接覆写原槽（异 shape 重绑已由 Soufflé `slot_shape_count == 1` 自动退化为动态帧）。

### 2.2 静态分析：正交分离“开放静态”与“闭合静态” + 统一匿名槽接口

将帧的静态性拆分为两个独立概念：

1. **开放静态（`static_frame(f)`）**：决定帧 `f` 自身在开放期能否免去 `DynamicFrame`、直接走编译期固定偏移布局。
   - **移除连坐规则**：
     - 删除 `static_analysis.dl` 中的 `frame_disqualified(parent_f) :- frame_disqualified(child_f), frame_parent(child_f, parent_f).`。
     - 删除 `StaticAnalysis.cpp` 中 `invalid_ft_frames` 沿 `frame_static_parents` 向上连坐删除父帧的循环。
     - 移除 `frame_has_non_mono_call` 对子 `K_BLOCK` 的无条件否决。
   - **跨帧 `#drop` 守门（由静态分析保证静态帧永不被动态子帧 `#drop`）**：
     ```prolog
     .decl frame_ancestor(f: number, anc: number)
     frame_ancestor(f, p) :- frame_parent(f, p).
     frame_ancestor(f, anc) :- frame_parent(f, p), frame_ancestor(p, anc).

     // 若帧 f 中 #drop(ptr_e) 指向外层帧 target_f，否决 target_f
     frame_disqualified(target_f) :-
         active_builtin(f, d, K_DROP), expr_arg(d, 0, ptr_e),
         ptr_slot(f, ptr_e, target_f, _), target_f != f.

     // 若帧 f 中 #drop(ptr_e) 目标无法静态确认为本帧槽，保守否决 f 的全部祖先帧
     frame_disqualified(anc) :-
         active_builtin(f, d, K_DROP), expr_arg(d, 0, ptr_e),
         !expr_static_slot(ptr_e, f, _), frame_ancestor(f, anc).
     ```
   - **静态帧内所有产槽原语的匿名槽约束（`#block` / `#allocate` / `#allocate_val`）**：
     - Core 中会在当前开放帧产生槽位的原语共 3 个：`#block`、`#allocate`、`#allocate_val`。
     - 若它们作为 `#bind(sym, expr)` 的第 2 参数被直接绑定，则复用命名槽 `sym`；
     - 否则它们会在当前帧产生一个**匿名槽（`sym = 0`）**，其目标 shape 分别为：
       - `#block`：`frame_eval_shape(expr_id)`；
       - `#allocate(sh_e, _)`：`expr_const_shape_val(sh_e)`；
       - `#allocate_val(v_e, _)`：`expr_static_shape(v_e)`。
     - 若静态父帧内任一匿名产槽表达式无法确定唯一静态 `shape_id`，则该父帧无法在编译期定长布局，退化为动态帧（`frame_has_dynamic_anon_slot(parent_f)`）。

2. **闭合静态（`frame_eval_shape(b)`）**：决定 `#block` 表达式 `b` 求值完成后写入父帧槽的值的 shape 是否静态确定，**对所有 `is_block_frame(b)`（含开放动态帧）独立计算**，且同时覆盖 `#break` 与 fallthrough 两条退出路径：
   - **仅 `#break`（`frame_always_breaks(b)`）**：所有 `#break` 表达式归结到唯一静态 shape `sh` -> `frame_eval_shape(b) = sh`。
   - **仅 fallthrough（无 `#break`）**：满足确定性闭合（单态 AST body、无条件 `#bind`/`#drop`、常量 `mutability`、存活绑定槽均有唯一静态 shape）-> `StaticAnalysis.cpp` 构造 `StaticFallthroughPlan` 并 intern 出闭合结构体 `closed_sh` -> `frame_eval_shape(b) = closed_sh`。
   - **同时存在 `#break` 与 fallthrough**：仅当所有 `#break` 的唯一静态 shape `break_sh` **等于** fallthrough 闭合出的 `closed_sh` 时，`frame_eval_shape(b) = closed_sh`；否则该 `#block` 求值结果的 shape 为动态。

3. **静态分析查询接口（`StaticAnalysis.h`）**：
   ```cpp
   // 1. 任意 #block 帧（含开放动态帧）的求值结果静态 shape（综合 #break 与 fallthrough）
   std::optional<int32_t> frame_eval_shape(int32_t block_expr_id) const;

   // 2. 静态帧内的所有匿名槽（未直接被 #bind 绑定的 #block / #allocate / #allocate_val）
   struct StaticAnonSlot {
       int32_t expr_id = 0;  // 唯一标识该产槽表达式的 ExprId
       int32_t shape_id = 0; // 该匿名槽的静态 ShapeId
   };
   std::span<const StaticAnonSlot> frame_anon_slots(int32_t frame_id) const;
   ```
   LLVM 后端 `StaticFrameLayout` 将 `frame_static_slots(f)`（命名槽）与 `frame_anon_slots(f)`（匿名槽，`sym_id = 0`）统一纳入同一个 `slots` 布局和开放期 `open_shape`，并维护 `anon_expr_to_idx[expr_id]`，统一按 `find_static_anon_slot(cur_sf_id, expr_id)` O(1) 取槽。

### 2.3 两阶段原地闭合算法（1 套逻辑通吃 4 种动/静父子组合）

#### 步骤 0 — 先计算闭合后的 `ShapeLayout`
在搬移任何字节之前，必须先拿到闭合后的 `closed_shape`：
- **动态子帧**：收集当前帧所有 `fe.is_bound() && fe.slot_state() == SlotState::Live` 的槽位，**按原偏移 `src_off = fe->offset()` 递增排序**，随后调用 `shapes.intern_struct_auto(specs)` **重新计算每个字段在闭合结构体内的紧凑对齐偏移 `closed_off[i]`**、总大小 `total_sz` 与结构体对齐 `closed_align`（纯元数据计算，不触碰 `frame_stack` 字节）。
- **静态子帧**：`closed_shape`（含 `closed_off[i]`、`total_sz`、`closed_align`）与 `src_off[i]` 在编译期 `.rodata` 已确定，零运行期计算。

#### 步骤 1 & 2 — 统一两阶段搬移与栈顶恢复
因所有动/静开放帧均在 `frame_stack` 栈顶分配，记 `B = child.base_ptr`、`saved_sp = child.saved_sp`，调用方传入唯一 `uint8_t* dst_ptr`（静态父帧传预留槽地址 `parent_slot_ptr`，动态父帧传 `frame_stack.mark()` 即 `saved_sp`，**无需 `align=16`**）：

1. **Pass 1 — 向前紧凑（无内部 padding，只向低地址移动）**：
   - 计算紧密偏移 `tight_off[0] = 0`，`tight_off[i] = tight_off[i-1] + size[i-1]`。
   - 按 `i = 0 .. n-1` 顺序执行 `std::memmove(dst_ptr + tight_off[i], B + src_off[i], size[i])`。
   - *注：Pass 1 不能直接按 `closed_off[i]` 写未对齐的 `dst_ptr == B`，反例：`B = 0x101`，`raw1@0x101(src=0), raw8@0x108(src=7), raw1@0x110(src=15)`，`closed_off = [0, 8, 16]`，`closed_off[1](8) > src_off[1](7)` 会把 `raw8` 尾字节写到 `0x110` 覆盖 `raw1`。用 `tight_off` 则恒有 `tight_off[i] <= src_off[i]`，100% 无覆盖。*
2. **Pass 2 — 向后对齐（统一对齐首地址 `closed_align` + 按重新计算的 `closed_off[i]` 展开 + 清零 padding，只向高地址移动）**：
   - 令 `aligned_dst = align_up(dst_ptr, closed_align)`，`obj_end = aligned_dst + total_sz`。
   - 若 `obj_end > frame_stack.sp_`，调用 `frame_stack.alloc` 补足差额（越界触发栈溢出保护）。
   - 按 `i = n-1` 倒序到 `0` 执行 `std::memmove(aligned_dst + closed_off[i], dst_ptr + tight_off[i], size[i])`，并将字段间与尾部 padding 清零。
3. **统一弹栈与栈顶恢复（不污染 ZST 语义）**：
   - 弹出 `frames.pop_back()`，调用 `parent.pop_child_entry()`；
   - 统一设置 `frame_stack` 栈顶：`frame_stack.reset(std::max(saved_sp, obj_end))`；
   - 返回 `Value{closed_shape_addr, aligned_dst}`（真实对象首地址与闭合 shape，**不做 ZST +1**）。

#### 4 种动/静父子组合的统一正确性证明
记 `total_tight = sum(size[i]) <= total_sz`：

| 父 -> 子 | `dst_ptr` 与 `B` 关系 | Pass 1 向前 (`dst_ptr + tight_off[i] <= B + src_off[i]`) | Pass 2 向后 (`aligned_dst + closed_off[i] >= dst_ptr + tight_off[i]`) | 栈顶 `max(saved_sp, obj_end)` |
| :--- | :--- | :--- | :--- | :--- |
| **动 -> 动** | `dst_ptr == saved_sp == B` | `tight_off[i] <= src_off[i]` ✅ | `aligned_dst >= dst_ptr`，`closed_off[i] >= tight_off[i]` ✅ | `obj_end`（保留对象）✅ |
| **动 -> 静** | `dst_ptr == saved_sp <= B` | `dst_ptr <= B` 且 `tight_off[i] <= src_off[i]` ✅ | 同上 ✅ | `obj_end`（保留对象）✅ |
| **静 -> 动** | `dst_ptr + total_sz <= saved_sp == B`（已按 `closed_align` 对齐） | `dst_ptr + tight_off[i] < dst_ptr + total_sz <= B` ✅，且完全落在预留槽内 | `aligned_dst == dst_ptr`，完全落在预留槽内 ✅ | `saved_sp`（恢复父帧栈顶）✅ |
| **静 -> 静** | `dst_ptr + total_sz <= saved_sp <= B`（已按 `closed_align` 对齐） | 同上 ✅ | 同上 ✅ | `saved_sp`（恢复父帧栈顶）✅ |

4 种情况**共用完全相同的两阶段闭合函数，零分支特判**。

#### `#break(break_val)` 路径完全同构
1. 令 `aligned_dst = align_up(dst_ptr, break_align)`，`obj_end = aligned_dst + break_size`；
2. 若 `obj_end > frame_stack.sp_`，补足差额；
3. 若 `break_size > 0`，`std::memmove(aligned_dst, break_val.ptr, break_size)`；
4. 弹出 `frames.pop_back()`、`parent.pop_child_entry()`，执行 `frame_stack.reset(std::max(saved_sp, obj_end))`；
5. 返回 `Value{break_val.shape_addr, aligned_dst}`。

#### 父帧侧统一收尾（ZST +1、`is_mut` 与动态 `open_shape.size` 归父帧）
- **静态父帧**：对象已在预留槽 `aligned_dst == parent_slot_ptr`，直接以 `StaticPlace`（带 `is_mut`）作为 fatptr 继续参与后续 lowering。
- **动态父帧**：调用 `parent.register_live_slot(aligned_dst, shape_addr, is_mut)`：
  - 将 `{aligned_dst, shape_addr, is_mut}` 登记进 `DynamicFrame::entries`（未绑定 `Live` 槽 `R_B`）；
  - **若 `shape->size == 0`（ZST）**：由动态父帧自己把 `frame_stack` 栈顶推进至 `std::max(frame_stack.mark(), aligned_dst + 1)`，保证后续槽位地址唯一；
  - 同步更新 `open_shape.size = frame_stack.mark() - base_ptr`；
  - 返回 `PointerLayout{aligned_dst, shape_addr, is_mut}`。

### 2.4 接口设计（干净 breaking change，零 2×2 分支）

#### Runtime 层（`FrameStack.{h,cpp}`）

```cpp
// 静态帧在 frame_stack 栈顶压栈（弹出直接复用 Coroutine::pop_frame()）
uint8_t* Coroutine::push_static_frame(
    uint64_t body_size, uint64_t align, const ShapeLayout* open_shape);

// 动态父帧登记子帧已落盘的结果槽（负责 is_mut、开放帧 ZST +1 步进与 open_shape.size 更新）
PointerLayout FrameDesc::register_live_slot(
    uint8_t* mem, uint64_t shape_addr, bool is_mut);

// 统一退出收尾：只接收 dst_ptr，返回 Value{actual_shape_addr, aligned_dst}
// 不含 nullptr 判别、不含 expected_shape、不含 is_mut、不含 ZST +1
Value Coroutine::finish_frame_break(const Value& break_val, uint8_t* dst_ptr);
Value Coroutine::finish_frame_close(ShapeArena& shapes, uint8_t* dst_ptr);
Value Coroutine::finish_static_frame_close(
    const ShapeLayout* closed_shape,
    std::span<const uint64_t> src_offsets,
    uint8_t* dst_ptr);
```

#### AotBridge C ABI（`AotBridge.{h,cpp}` — 干净 breaking change）

直接替换旧版 `lang_rt_block` / `lang_rt_block_fn`，不保留兼容包装：

```cpp
// 静态帧压栈、统一弹栈与栈顶查询
uint8_t* lang_rt_push_static_frame(
    LangRtCtx* ctx, uint64_t body_size, uint64_t align, const ShapeLayout* open_shape);
void lang_rt_pop_frame(LangRtCtx* ctx);
uint8_t* lang_rt_frame_stack_mark(LangRtCtx* ctx);

// 动态父帧登记已落盘槽并返回 fatptr PointerLayout (Value)
Value lang_rt_register_live_slot(
    LangRtCtx* ctx, Value placed_val, uint8_t is_mut);

// 统一子帧退出收尾（返回 Value{shape_addr, aligned_dst}）
Value lang_rt_finish_frame_break(
    LangRtCtx* ctx, Value break_val, uint8_t* dst_ptr);
Value lang_rt_finish_static_frame_close(
    LangRtCtx* ctx, const ShapeLayout* closed_shape,
    uint32_t field_count, const uint64_t* src_offsets, uint8_t* dst_ptr);

// 动态子帧执行与收尾（直接替换旧签名；返回 Value{shape_addr, aligned_dst}）
Value lang_rt_block(
    LangRtCtx* ctx, Value proto_val,
    uint32_t seed_count, const uint64_t* seed_syms, const Value* seed_vals, const uint8_t* seed_muts,
    uint8_t* dst_ptr);

Value lang_rt_block_fn(
    LangRtCtx* ctx, LangAotProtoFn fn,
    uint32_t seed_count, const uint64_t* seed_syms, const Value* seed_vals, const uint8_t* seed_muts,
    uint8_t* dst_ptr);
```

#### LLVM 后端 Lowering（真正 2 + 2 正交，零 `#deref(#block)` 特判）

1. **父帧侧（只看父帧）**：
   - 静态父帧（`cur_sf_id > 0`）：`dst_ptr = emit_sf_slot_ptr(cur_sf_ptr, target_slot)`（被 `#bind` 则取命名槽 `find_static_slot`，否则取匿名槽 `find_static_anon_slot(cur_sf_id, blk_expr_id)`）。
   - 动态父帧（`cur_sf_id == 0`）：`dst_ptr = lang_rt_frame_stack_mark(ctx)`。
2. **子帧侧（只看子帧，统一接收 `dst_ptr`、返回 `placed_val = Value{shape_addr, aligned_dst}`）**：
   - 静态子帧：`lang_rt_push_static_frame(...)` -> 写入 seeds -> 调 `@lang_sf_proto_<N>` -> `#break` 走 `lang_rt_finish_frame_break(ctx, break_val, dst_ptr)`，fallthrough 走 `lang_rt_finish_static_frame_close(ctx, closed_shape_gv, n, src_offsets_rodata, dst_ptr)`。
   - 动态子帧：调 `lang_rt_block(ctx, proto, seeds..., dst_ptr)` 或 `lang_rt_block_fn(ctx, fn, seeds..., dst_ptr)`。
3. **父帧封装 fatptr（只看父帧）**：
   - 静态父帧：返回 `StaticPlace`（对应 `target_slot`，携带 `is_mut`）。
   - 动态父帧：调 `lang_rt_register_live_slot(ctx, placed_val, is_mut)` 返回 `DynVal`（`PointerLayout`）。
4. **静态帧内的裸 `#allocate` / `#allocate_val`**：
   - 若直接被 `#bind(sym, alloc_expr)` 绑定 -> 写命名槽 `find_static_slot(cur_sf_id, sym_id)`；
   - 若为裸匿名表达式 -> 写匿名槽 `find_static_anon_slot(cur_sf_id, alloc_expr_id)` 并返回 `StaticPlace` fatptr。
5. **`#deref` 零特判**：
   - 彻底删除 `LlvmBackend.cpp` 中 `lower_memory_builtin` 对 `#deref(#block(...))` 的特判；`#block` 永远产槽并返回 fatptr，`#deref` 统一走 `StaticPlace` load 或 `lang_rt_deref`。

---

## 3. 改动文件清单

- **设计文档**：
  - `std/design/rfcs/002-unified-frame-stack-and-return-protocol.md`（本 RFC）
  - `std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`（PR 3 完成后更新状态为 Accepted）
- **Runtime & Bridge**：
  - `compiler/runtime/FrameStack.{h,cpp}`
  - `compiler/runtime/AotBridge.{h,cpp}`
  - `compiler/eval/Evaluator.cpp`（`BuiltinKind::Block` 复用 `finish_frame_break` / `finish_frame_close` + `register_live_slot`）
- **Static Analysis**：
  - `compiler/analysis/static_analysis.dl`
  - `compiler/analysis/StaticAnalysis.{h,cpp}`
- **LLVM Backend**：
  - `compiler/backend/LlvmLowerer.h`
  - `compiler/backend/LlvmConstTable.cpp`
  - `compiler/backend/LlvmStaticFrame.cpp`
  - `compiler/backend/LlvmBackend.cpp`
- **Tests**：
  - `compiler/tests/test_step3.cpp`（两阶段原地闭合单测 + 开放帧真实 `size` 断言）
  - `compiler/tests/test_llvm_backend.cpp`（4 种动/静父子组合、静态帧内匿名 `#block`/`#allocate`/`#allocate_val` 槽、跨 `__parent` 读写静态父帧、动态子帧 `#drop` 父帧触发退化、开放帧真实 `size`、零 `unwrap_deref` 路径验证）

---

## 4. 验证标准

1. `scripts/check_arch.py` 4/4 通过。
2. 全部 C++ 单测（含两阶段原地闭合与动/静混合边界单测）通过。
3. 8/8 Layer 1 端到端测试通过。
4. AOT `-O2` 测试（`test_pack_exe`、`test_raii_mem` 及混合动/静 E2E）全部通过。
5. 实测记录 `bench_loop` / `bench_calls` 的静态帧数量变化、`-O2` IR 与运行耗时对比。
