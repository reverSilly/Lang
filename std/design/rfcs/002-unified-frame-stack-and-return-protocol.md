# RFC-002: 统一 `frame_stack` 静态帧、两阶段原地闭合与 `FrameReturnDst` 返回协议

- **状态**：Draft（ADR-0004 PR 3 实施规范）
- **日期**：2026-12-04
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`
- **关联 Issue**：#73（ADR-0004 主跟踪）

---

## 1. 背景与目标

在 PR 1（`VirtualStack` + 统一 `Value{shape_addr, ptr}`）、PR 2（动态 `OpenFrame` 迁移至 `frame_stack` + `FrameDesc` 变体）与 PR 2b（`#new` 显式栈容量）合并后，当前仅剩最后一块割裂：

1. **静态帧双轨割裂**：LLVM 后端的静态帧仍分配在 C 栈 `alloca` 上，不压入 `Coroutine::frames`，导致 `static_analysis.dl` 被迫保留 `transitive_from_child` 连坐规则（子帧不合格则沿 `frame_parent` 否决全部祖先帧）。
2. **开放静态性与闭合静态性未解耦**：当前 `StaticFallthroughPlan` 仅对 `static_frame` 计算，未对“开放动态、闭合静态”的子帧推导其 `#block` 求值结果 shape。
3. **闭合路径冗余拷贝**：动态帧 fallthrough 闭合时先打包到 `scratch_stack`、弹栈、再 `parent.allocate_val` 二次拷贝回 `frame_stack`，违背 `#block` 直接在父帧返回 fatptr 的零拷贝初衷。
4. **特判膨胀**：`#deref(#block(...))` 存在 `unwrap_deref` 特判，破坏了“`#block` 一定在父帧产生槽并返回 fatptr”的统一语义。

本 RFC 确立 PR 3 的四项核心设计：
- **静态帧与动态帧共用 `frame_stack` 与 `Coroutine::frames`**（弹栈统一复用 `pop_frame()`，开放帧严格维护 `size == 0`）。
- **两阶段原地闭合算法**（向前紧凑 + 向后对齐），支持任意未对齐起始地址与任意过对齐类型，动/静子帧共用同一落槽语义。
- **2 + 2 正交的 `FrameReturnDst` 返回协议**（干净 breaking change，直接替换旧 `lang_rt_block` / `lang_rt_block_fn`，彻底删除 `#deref(#block)` 特判）。
- **“开放静态”与“闭合静态（含 `#break`）”正交分离**，移除 `transitive_from_child` 并由静态分析显式保证静态父帧永不被动态子帧 `#drop`。

---

## 2. 核心设计决策

### 2.1 开放帧统一与 `size == 0` 不变量

- **内存与栈描述符统一**：
  - 静态帧不再使用 C 栈 `alloca`，而是通过 `Coroutine::push_static_frame(body_size, align, open_shape)` 在 `coro->frame_stack` 上 bump 分配，并压入 `FrameDesc{base_ptr, saved_sp, open_shape}`（复用 PR 2 预留的 `std::variant<const ShapeLayout*, std::unique_ptr<DynamicFrame>>`，零堆分配）。
  - 弹栈 **100% 复用 `Coroutine::pop_frame()`**（不新增 `pop_static_frame`）。`pop_frame()` 取出 `saved_sp`、弹出 `frames.back()`、调用 `parent.pop_child_entry()`（静态父帧自动 no-op）、执行 `frame_stack.reset(saved_sp)`。
- **开放帧 `size == 0` 严格不变量**：
  - 遵循 `CORE_SPEC.md`：所有未闭合的开放帧（无论动态还是静态），其 `open_shape->size` 必须严格为 `0`。
  - `LlvmConstTable.cpp` 中的 `emit_sf_shape_addr(frame_id)` 修正为发射 `sh.size = 0`（而非 `layout.body_size`），直接复用 `emit_static_shape_gv` 的 `.rodata` `FieldEntry[]` + `buckets[]` 发射逻辑（`hash_ast_shape` 已包含 `s.size`，开放 `size == 0` 与非空闭合 `size > 0` 天然不碰撞；开放帧不注册进闭合 `ShapeArena`）。
  - 静态帧开放期 `open_shape` 包含其全部命名槽与预留匿名 `#block` 槽（`sym = 0`），各槽位偏移相对于 `base_ptr`，`mutability` 反映静态已知可变性。

### 2.2 静态分析：正交分离“开放静态”与“闭合静态”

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
   - **父帧内 `#block` 槽位约束**：因为 `#block` 必然在父帧产生一个槽，静态父帧 `parent_f` 中的每一个子 `#block` 表达式 `b` 都必须具有**闭合静态 shape**（见下）；否则 `parent_f` 无法在编译期为该槽定长，由 `frame_has_dynamic_block_slot(parent_f)` 合理退化为动态帧。

2. **闭合静态（`frame_eval_shape(b)`）**：决定 `#block` 表达式 `b` 求值完成后写入父帧槽的值的 shape 是否静态确定，**对所有 `is_block_frame(b)`（含开放动态帧）独立计算**，且同时覆盖 `#break` 与 fallthrough 两条退出路径：
   - **仅 `#break`（`frame_always_breaks(b)`）**：所有 `#break` 表达式归结到唯一静态 shape `sh` -> `frame_eval_shape(b) = sh`。
   - **仅 fallthrough（无 `#break`）**：满足确定性闭合（单态 AST body、无条件 `#bind`/`#drop`、常量 `mutability`、存活绑定槽均有唯一静态 shape）-> `StaticAnalysis.cpp` 构造 `StaticFallthroughPlan` 并 intern 出闭合结构体 `closed_sh` -> `frame_eval_shape(b) = closed_sh`。
   - **同时存在 `#break` 与 fallthrough**：仅当所有 `#break` 的唯一静态 shape `break_sh` **等于** fallthrough 闭合出的 `closed_sh` 时，`frame_eval_shape(b) = closed_sh`；否则该 `#block` 求值结果的 shape 为动态（不可静态确定）。

只要子 `#block` 满足 `frame_eval_shape(b) = sh`（哪怕它本身是开放动态帧），静态父帧就能在编译期为它预留定长槽（若被 `#bind(sym, b)` 直接绑定则复用 `sym` 槽，否则预留匿名槽 `sym = 0`）并保持自身开放静态。

### 2.3 两阶段原地闭合算法（向前紧凑 + 向后对齐）

当子帧（动态或静态）向动态父帧 fallthrough 闭合时，子帧数据本身就在 `frame_stack` 上从 `B = child.base_ptr` 开始按分配序递增排布（`src_off[0] < src_off[1] < ...`），且**不要求 `push_frame()` 对 `B` 做任何额外对齐（无需 `align=16`）**。

给定 `n` 个存活且已绑定的字段（`fe.is_bound() && fe.slot_state() == SlotState::Live`），每个字段有原偏移 `src_off[i]`、大小 `size[i]`、以及闭合结构体内的目标偏移 `closed_off[i]`，闭合结构体总大小 `total_sz`、对齐 `closed_align`：

1. **Pass 1 — 向前紧凑（不关心对齐）**：
   - 计算紧密偏移 `tight_off[0] = 0`，`tight_off[i] = tight_off[i-1] + size[i-1]`。
   - 不变量：无论 `B` 是否对齐，恒有 `tight_off[i] <= src_off[i]`。
   - 按 `i = 0 .. n-1` 顺序执行 `std::memmove(B + tight_off[i], B + src_off[i], size[i])`。数据**严格只向低地址（向前）移动**，永不覆盖后续未搬移的字段。
2. **Pass 2 — 向后对齐（统一对齐 + 填零 padding）**：
   - 令 `dst = align_up(B, closed_align)`，所需栈顶 `end = dst + (total_sz == 0 ? 1 : total_sz)`（开放帧内 ZST 步进 1 字节）。
   - 若 `end > frame_stack.sp_`，调用 `frame_stack.alloc` 补足差额（越界则触发标准栈溢出保护）。
   - 不变量：因 `dst >= B` 且 `closed_off[i] >= tight_off[i]`，恒有 `dst + closed_off[i] >= B + tight_off[i]`。
   - 按 `i = n-1` 倒序到 `0` 执行 `std::memmove(dst + closed_off[i], B + tight_off[i], size[i])`，并将每段字段间及尾部 padding 区间清零。数据**严格只向高地址（向后）移动**，永不覆盖前面未搬移的字段。
3. **原地提交给动态父帧**：
   - 弹出 `frames.back()`，调用 `parent.pop_child_entry()`；
   - 将 `frame_stack` 栈顶直接设为 `end`（`frame_stack.reset(end)`）；
   - 在动态父帧 `DynamicFrame` 中直接把 `[dst, closed_shape_addr, is_mut]` 登记为一个未绑定 `Live` 槽 `R_B`（零 `scratch_stack` 中转、零 `allocate_val` 二次拷贝，且天然支持任意 `closed_align`，包括 64B / 4096B 过对齐类型）。

**静态子帧完全对齐该语义**：静态子帧的数据同样在 `frame_stack` 上从 `B = child.base_ptr` 开始按 `src_off` 递增排布。当静态子帧向动态父帧 fallthrough 闭合时，只需把编译期已知的 `(closed_shape, src_offsets[])` 交给同一个底层原地闭合函数，同样零 `scratch_stack`、零二次拷贝。

### 2.4 统一帧间返回接口（`FrameReturnDst` — 2 + 2 正交分解）

`#block` **永远在父帧产生槽并返回 fatptr `PointerLayout`**，彻底删除 `#deref(#block)` 的 `unwrap_deref` 特判。

#### Runtime 层接口（`FrameStack.{h,cpp}`）

```cpp
struct FrameReturnDst {
    uint8_t* dst_ptr = nullptr;   // 非空 => 静态父帧预留槽（已对齐且与子帧内存零重叠）
                                  // nullptr => 动态父帧（原地落到 child.base_ptr 附近并登记为 R_B）
    uint64_t expected_shape = 0;  // dst_ptr != nullptr 时运行期校验 shape（0 表示不限）
    uint8_t  is_mut = 0;          // 返回 fatptr 的 mutability
};

// 静态帧压栈（弹出直接复用 Coroutine::pop_frame()）
uint8_t* Coroutine::push_static_frame(
    uint64_t body_size, uint64_t align, const ShapeLayout* open_shape);

// 动态父帧原地登记已落盘的槽（供两阶段原地闭合复用）
PointerLayout FrameDesc::register_live_slot(
    uint8_t* mem, uint64_t shape_addr, bool is_mut);

// 统一退出收尾（动/静子帧共用同一套 FrameReturnDst 体系）
PointerLayout Coroutine::finish_frame_break(
    const Value& break_val, const FrameReturnDst& dst);

// 动态子帧 fallthrough 闭合（收集 DynamicFrame 的 is_bound && Live 槽后走统一落槽）
PointerLayout Coroutine::finish_frame_close(
    ShapeArena& shapes, const FrameReturnDst& dst);

// 静态子帧 fallthrough 闭合（使用编译期确定的 closed_shape 与 src_offsets[] 走同一落槽）
PointerLayout Coroutine::finish_static_frame_close(
    const ShapeLayout* closed_shape,
    std::span<const uint64_t> src_offsets,
    const FrameReturnDst& dst);
```

两条落槽路径的统一行为：
- **`dst.dst_ptr != nullptr`（静态父帧）**：
  - 校验 `dst.expected_shape == 0 || actual_shape == dst.expected_shape`；
  - `finish_frame_break`：`memcpy(dst_ptr, break_val.ptr, size)` -> `pop_frame()`；
  - `finish_frame_close` / `finish_static_frame_close`：因 `dst_ptr` 与子帧内存零重叠且已对齐，**单趟**将存活字段直接 `memcpy` 到 `dst_ptr + closed_off[i]` 并清零 padding -> `pop_frame()`；
  - 返回 `PointerLayout{dst_ptr, actual_shape, dst.is_mut}`。
- **`dst.dst_ptr == nullptr`（动态父帧）**：
  - `finish_frame_break`：先 `pop_frame()` -> `frames.back().allocate_val(break_val.shape_addr, bytes(break_val), dst.is_mut)`；
  - `finish_frame_close` / `finish_static_frame_close`：执行 **§2.3 两阶段原地闭合** -> 弹栈设水位 `end` -> `parent.register_live_slot(dst, closed_shape_addr, dst.is_mut)` -> 返回 `PointerLayout{dst, closed_shape_addr, dst.is_mut}`。

#### AotBridge C ABI（`AotBridge.{h,cpp}` — 干净 breaking change）

直接替换旧版 `lang_rt_block` / `lang_rt_block_fn`，不保留兼容壳：

```cpp
// 静态帧压栈与统一弹栈
uint8_t* lang_rt_push_static_frame(
    LangRtCtx* ctx, uint64_t body_size, uint64_t align, const ShapeLayout* open_shape);
void lang_rt_pop_frame(LangRtCtx* ctx);

// 静态子帧退出收尾（共用 FrameReturnDst）
Value lang_rt_finish_frame_break(
    LangRtCtx* ctx, Value break_val, uint8_t is_mut, uint8_t* dst_ptr, uint64_t expected_shape);
Value lang_rt_finish_static_frame_close(
    LangRtCtx* ctx, const ShapeLayout* closed_shape,
    uint32_t field_count, const uint64_t* src_offsets,
    uint8_t is_mut, uint8_t* dst_ptr, uint64_t expected_shape);

// 动态子帧执行与收尾（直接替换旧签名）
Value lang_rt_block(
    LangRtCtx* ctx, Value proto_val, uint8_t is_mut,
    uint32_t seed_count, const uint64_t* seed_syms, const Value* seed_vals, const uint8_t* seed_muts,
    uint8_t* dst_ptr, uint64_t expected_shape);

Value lang_rt_block_fn(
    LangRtCtx* ctx, LangAotProtoFn fn, uint8_t is_mut,
    uint32_t seed_count, const uint64_t* seed_syms, const Value* seed_vals, const uint8_t* seed_muts,
    uint8_t* dst_ptr, uint64_t expected_shape);
```

#### LLVM 后端 Lowering（2 + 2 正交，无 4 种组合特判）

1. **父帧侧（只看当前父帧）**：`resolve_block_return_dst(block_expr, bind_sym_opt)`：
   - 若 `fn_ctx_.cur_sf_id > 0`（静态父帧）：找到该 `#block` 对应的预留槽（命名槽或匿名 `#block` 槽），得到 `{slot_place, dst_ptr, expected_shape}`；
   - 若 `fn_ctx_.cur_sf_id == 0`（动态父帧）：得到 `{std::nullopt, nullptr, 0}`。
2. **子帧侧（只看目标子帧）**：
   - **子帧是静态帧**：
     1. 调 `lang_rt_push_static_frame(ctx, body_size, max_align, open_shape_gv)` 得 `this_sf`；
     2. 写入 seeds，调用 `@lang_sf_proto_<N>(ctx, sub_brk, [sret], this_sf)`；
     3. `#break` 分支：
        - 若 `dst_ptr != nullptr`（静态父帧）：直接 `emit_store_lowered_to_ptr(dst_ptr, expected_shape_id, break_val)` + `lang_rt_pop_frame(ctx)`；
        - 若 `dst_ptr == nullptr`（动态父帧）：调 `lang_rt_finish_frame_break(ctx, materialize_dyn(break_val), is_mut, nullptr, 0)`；
     4. fallthrough 分支：
        - 若 `dst_ptr != nullptr`：直接把 `StaticFallthroughPlan` 存活字段拷贝到 `dst_ptr` + `lang_rt_pop_frame(ctx)`；
        - 若 `dst_ptr == nullptr`：调 `lang_rt_finish_static_frame_close(ctx, closed_shape_gv, n, src_offsets_rodata, is_mut, nullptr, 0)`（原地两阶段闭合，零 `scratch_stack`）；
     5. 统一返回 fatptr：静态父帧返回 `StaticPlace`（对应 `slot_place`），动态父帧返回 `DynVal`（`PointerLayout`）。
   - **子帧是动态帧**：
     - 直接调新版 `lang_rt_block` 或 `lang_rt_block_fn(ctx, ..., is_mut, seeds..., dst_ptr, expected_shape)`；
     - 静态父帧返回 `StaticPlace`（对应 `slot_place`），动态父帧返回 `DynVal`。
3. **`#deref` 零特判**：
   - 彻底删除 `LlvmBackend.cpp` 中 `lower_memory_builtin` 对 `#deref(#block(...))` 的特判；`#deref` 统一消费 `#block` 返回的 `StaticPlace` 或 `DynVal`。

---

## 3. 改动文件清单

- **设计文档**：
  - `std/design/rfcs/002-unified-frame-stack-and-return-protocol.md`（本 RFC）
  - `std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`（PR 3 完成后更新状态为 Accepted）
- **Runtime & Bridge**：
  - `compiler/runtime/FrameStack.{h,cpp}`
  - `compiler/runtime/AotBridge.{h,cpp}`
- **Static Analysis**：
  - `compiler/analysis/static_analysis.dl`
  - `compiler/analysis/StaticAnalysis.{h,cpp}`
- **LLVM Backend**：
  - `compiler/backend/LlvmLowerer.h`
  - `compiler/backend/LlvmConstTable.cpp`
  - `compiler/backend/LlvmStaticFrame.cpp`
  - `compiler/backend/LlvmBackend.cpp`
- **Tests**：
  - `compiler/tests/test_step3.cpp`（两阶段原地闭合单测：未对齐 `base_ptr`、`raw1+raw8` 交错、ZST、空块、过对齐类型）
  - `compiler/tests/test_llvm_backend.cpp`（静态父帧 + 动态子帧 `always_breaks` / 静态闭合 fallthrough、跨 `__parent` 读写静态父帧、动态子帧 `#drop` 父帧触发退化、`open_shape.size == 0` 断言、零 `unwrap_deref` 路径验证）

---

## 4. 验证标准

1. `scripts/check_arch.py` 4/4 通过。
2. 全部 C++ 单测（含新增两阶段原地闭合与动/静混合边界单测）通过。
3. 8/8 Layer 1 端到端测试通过。
4. AOT `-O2` 测试（`test_pack_exe`、`test_raii_mem` 及混合动/静 E2E）全部通过。
5. 实测记录 `bench_loop` / `bench_calls` 的静态帧数量变化、`-O2` IR 与运行耗时对比。
