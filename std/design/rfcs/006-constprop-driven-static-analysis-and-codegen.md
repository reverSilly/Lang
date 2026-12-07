# RFC-006: `AstConstProp` 驱动的 Soufflé 静态分析与 LLVM Codegen 统一架构（Breaking Change）

- **状态**：Implemented（PR #94 / #95 / #96）
- **日期**：2026-12-06
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/rfcs/002-unified-frame-stack-and-return-protocol.md`、`std/design/rfcs/004-core-ast-constant-propagation.md`、`std/design/rfcs/005-unified-eval-substrate-and-module-architecture.md`
- **关联 Issue / PR**：#54（放宽 `#bind` 与静态帧统一）、#75（`#block` Body Cloning，PR #93）、#76（`AstConstProp`）、#82（LLVM `-O2` 常量传播与查表折叠）

---

## 1. 背景与核心问题

在 RFC-004（PR #91 / #92）与 PR #93 完成后，编译器中实际同时存在**两套平行的静态值/形状/指针推导引擎**，同时 `AstConstProp` 与运行期动态帧也在各自维护一套开放帧布局逻辑：

1. **`compiler/opt/AstConstProp`**：流敏感、支持全 6 类 Intrinsic 求值、支持 `SymbolicAddr` 与稀疏 `ShapedValue`，已经在单趟分析中精确推导出每个表达式的值、布局 `ShapeLayout*` 和帧槽指针 `SymbolicSlot`（包括把 `h_smart_bind` 的 `#bind(count, #deref(__bv_count))` 全程维持在静态帧条件内）。
2. **`compiler/analysis/static_analysis.dl`（768 行）**：其中超过一半（约 380 行）在用 0-CFA 流不敏感、不能求值 Intrinsic 的 Datalog 规则**重复做常量传播、Shape 推导与指针槽传播**。

这带来五个直接问题：
- **性能与维护双重浪费**：同一份 AST 在 `AstConstProp` 算完一遍值/Shape/指针后，退出即丢弃，再让 Soufflé 用更弱的规则重算一遍；任何 Core 语义演进都要同时维护两套推导。
- **漏项与硬编码白名单**：`static_analysis.dl:301–304` 追踪了 4 种 `slot_ptr_*` 却漏掉了 `alloc`/`block` 指针，并用 L341 / L676 写死的 `#bind` 语法白名单兜底，导致 `bench_loop` / `bench_calls` / `bench_mem_struct` 中 **100% 的动态帧（118/118、135/135、110/110）** 全部被 `frame_has_bad_bind` 否决。
- **匿名槽与命名槽割裂**：`LlvmStaticFrame` 维护了 `sym_id_to_idx` 和 `anon_expr_to_idx` 两套索引，迫使 `#bind` 必须语法上直接包裹 `#allocate`/`#allocate_val`/`#block`。
- **开放帧操作逻辑重复 & `#this` 只读快照语义未统一**：动态帧在 `#this` 返回可变 `&d->open_shape`（违反 `Shape` 只读不可变语义）；静态帧只在入帧时传单张固定 `open_shape`，无法正确表达 `#drop` 与同名重绑；且 `AstConstProp::FrameEnv` 与 `DynamicFrame` 对开放帧的 `#allocate`/`#bind`/`#drop`/`#field`/`#touch`/`#this`/闭合语义完全一致，应共享同一份形状维护实现。
- **`ShapeArena` 去重表存在多余拷贝与序敏感缺陷**：`ShapeArena::intern_table_` 以按值持有 `std::vector<FieldEntry>` 的 `ShapeKey` 为 key（每次命中仍做 1~2 次堆分配与整数组拷贝，且与 `FieldMapArena` 保存双份副本），同时 `ShapeKey::operator==` / `ShapeKeyHash` 错误地按 `entries` 下标序敏感比较。

本 RFC 通过一次干净的 **Breaking Change** 彻底消除重复推导，确立 **SSOT 单向流水线**：

```text
Core AST
   │
   ▼
[AstConstProp (analyze_only)]   ── 复用 runtime::DynamicFrame，单一值 / Shape / 开放帧布局 / #this 快照源
   │                                              │
   │ (direct C++ dependency: analysis -> opt)     │ (direct codegen consumption: backend -> opt)
   ▼                                              │
[Soufflé static_analysis.dl]    ── 仅做调用图 / 必 #break / 逃逸 / 跨帧 #drop / 静态帧准入
   │                                              │
   ▼                                              ▼
[LlvmBackend / HybridLowerer]   ◄─────────────────┘
   — 消费 ConstPropResult 做常量/Shape/开放实体寻址与 #this 按需物化，消费 AnalysisResult 做结构判定
```

---

## 2. 核心设计决策（Breaking Changes）

### 决策 0（前置基础设施）：`ShapeArena` 零拷贝序无关 intern + 复用 `DynamicFrame` + 动态 `#this` 只读快照

1. **`ShapeArena` 零拷贝 + 序无关去重（`Shape.{h,cpp}`、`FieldMap.{h,cpp}`、`Runtime.cpp`）**：
   - 废弃按值持有 `std::vector<FieldEntry>` 的 `ShapeKey`，将 `intern_table_` 改为：
     ```cpp
     std::unordered_set<const ShapeLayout*, ShapeLayoutHash, ShapeLayoutEq> intern_table_;
     ```
     利用 `ShapeArena` 内所有已注册 `.rodata` 与已分配 `ShapeLayout*` 及其 `fields.entries_begin()` 指针永久稳定的性质，配合 C++20 `using is_transparent = void;` 异构查找（直接同时接受 `const ShapeLayout*` 与 `const ShapeLayout&`，不引入额外 wrapper 类型）：
     - **序无关语义（修正现有 bug）**：相等判定为外层 `size`、`align`、`fields.count` 相等，且 `entries` 作为多重集在完整 5 元组 `(offset, sym, state, sub_shape_addr, mutability)` 上完全一致；`ShapeLayoutHash` 对每项 64-bit 混合后做交换律聚合（O(N) 零分配）；`ShapeLayoutEq` 先走 O(N) 顺序快路径，不匹配再走序无关多重集比对；
     - **Hit 路径**：原地 hash + 比较（不碰 `buckets_ptr`/`bucket_mask`，无需建临时哈希桶），**0 次堆分配、0 次拷贝**；
     - **Miss 路径**：仅由 `ShapeArena` 自持的 `field_maps.build(std::span<const FieldEntry>)` **原样保留传入 `entries` 顺序**分配一次不可变 `FieldEntry[]` / `buckets[]` 与 `ShapeLayout`，存入 `shapes_` 并将指针插入 `intern_table_`（消除双份 `FieldEntry` 内存冗余）；
     - `register_static_shape(const ShapeLayout*)` 直接插入指针，同样 0 拷贝。
   - `ShapeArena` 直接提供原样 intern 接口：
     ```cpp
     uint64_t intern_shape(const ShapeLayout& sl); // 原样保留 offset/size/align，hit 0 拷贝 0 分配
     uint64_t intern_struct(std::span<const FieldEntry> entries, uint64_t size, uint64_t align); // 栈上填 40B ShapeLayout 转调 intern_shape
     ```
   - `RuntimeContext::intern_shape(const ShapeLayout& sl)`（`capabilities` 暴露的 `shapes.intern_shape`）保留安全校验，校验通过后直接转调 `shapes.intern_shape(sl)`，消除中间 `std::vector<FieldEntry>` 拷贝。
2. **直接复用 `DynamicFrame`（`compiler/runtime/FrameStack.{h,cpp}`，零额外抽象层）**：
   - 不新造 `OpenFrameLayout` 包装层，直接让现有的 `Runtime::DynamicFrame` 成为运行期与 `AstConstProp` 共用的开放帧形状维护器：
     1. **按 5-3-0 规则完整实现 4 个特殊成员函数**（拷贝构造、拷贝赋值、移动构造、移动赋值；析构 `= default`），通过 `rebind_views()` 重绑 `open_shape.fields.entries_ptr` / `buckets_ptr`，并在移动后清空源对象的 `open_shape.fields`；
     2. **按相对 `offset` 索引 + 无栈模式（`frame_stack == nullptr`）**：将 `addr_to_idx` 改为按帧内相对 `offset` 索引（运行期传 `addr - frame_addr()`），`allocate`（状态为 `SlotState::Uninitialized`，不保证清零）/ `allocate_val` / `bind` / `drop_direct` / `field` / `touch` / `mark_slot_live` / `intern_open_shape(ShapeArena&)` / `intern_closed_shape(ShapeArena&)` 直接作为 `DynamicFrame` 成员，`FrameDesc` 仅做薄转发；无栈时按 `align_up(open_shape.size, align)` + ZST `+1` 推进偏移（遇到未知 `Shape` 的占位分配按 `+1` 推进以保持 `offset` 作为唯一槽位 ID）；
     3. **均摊 O(1) Tail-Reclaim + 实现细节解耦**：`DynamicFrame` 内置单调 `(offset, end)` 栈 `alloc_order`（与 `peak_size` 高水位线），在 `!has_active_child` 时随 `drop_direct` 均摊 O(1) 回退 `open_shape.size` 与 `VirtualStack` 栈顶，使动态循环 `frame_stack` O(1) 复用且 `#this` 在 `ShapeArena` 100% 命中去重；对外仅暴露稳定的 `offset`，不泄漏内部删除策略。
   - **动态帧 `#this` 只读不可变快照**：运行期动态帧维持现有父帧可变 `&dyn->open_shape` 引用不变，仅在 `#this`（`frame_pointer(ShapeArena& shapes)`）处调用 `d->intern_open_shape(shapes)`：中间 `#allocate`/`#bind`/`#drop` 不进入 `ShapeArena`（零膨胀），热路径 `#this` 命中时 **0 拷贝 0 分配**，且存入普通 `fatptr` 后永不被后续修改污染。

---

### 决策 1：调整模块依赖 DAG——`analysis` 直接依赖 `opt`（零中间适配层）

修改 `scripts/check_arch.py` 与 `compiler/CMakeLists.txt`：

```python
ALLOWED_DEPS = {
    ...
    "opt":      {"ast", "runtime", "utility"},
    "analysis": {"ast", "opt", "runtime", "utility"},  # Breaking: 直接消费 ConstPropResult
    "backend":  {"analysis", "aot", "ast", "opt", "runtime", "utility"},
}
```

- 依赖图依然严格无环（`opt` 不依赖 `analysis`）。
- **彻底取消**额外的 `ExternalFacts` 翻译/拷贝适配层与 `ShapeLayout* <-> AstShape` 往返转换。
- `Analysis::analyze_ast` 签名直接改为：
  ```cpp
  AnalysisResult analyze_ast(const Ast::ExprPtr& root, const Opt::ConstPropResult& cp);
  ```
  不保留无 `cp` 的双轨旧推导路径；`test_static_analysis` 等单测直接先调用 `Opt::const_propagation(root, {.analyze_only = true})` 再传入 `analyze_ast`。

---

### 决策 2：`DynamicFrame` 复用 + 封闭世界退化模型 + `#this` 惰性 intern（动/静统一、零膨胀）

#### 2.1 `AstConstProp::FrameEnv` 核心不变量与精细退化规则
- `AstConstProp::FrameEnv` 嵌入 `Runtime::DynamicFrame dyn;`（`frame_stack = nullptr`）与按公开 `offset` 索引的 `std::unordered_map<uint64_t, AbstractSlot> slot_vals`（含单调递增 `alloc_id` 与 `AbstractValue`；`SymbolicSlot` 携带 `(frame_id, offset, alloc_id)`，在 Tail-Reclaim 复用尾部 `offset` 时防悬垂指针误别名与分支合流冲突，已 `#drop` 槽位立刻 `erase`）。
- **核心不变量（永远成立）**：`dyn` 与 `slot_vals` 中**现存的每一个槽（`sub_shape`、`state`、`mut`、`sym`、`AbstractValue`）永远是 100% 可信的**；任何变不可信的槽直接从 `dyn`/`slot_vals` 移除，绝不留在其中。
- **两个正交封闭世界标记**（仅刻画 `dyn` 之外是否存在未追踪的隐藏状态，不否定 `dyn` 内现存槽的可信性）：
  - **`has_untracked_layout`**（初始 `false`）：帧内是否存在 `dyn` 未完整刻画的布局变化 → 为 `true` 时仅禁止依赖“整帧物理布局完整”的操作（`#this` 静态 `open_shape`、物理 `offset` 导出、静态闭合、静态帧准入），**`dyn` 中新旧槽位照常精确分析**；
  - **`has_untracked_binds`**（初始 `false`）：帧内是否存在 `dyn` 未追踪的隐藏符号绑定 → 为 `true` 时仅影响**后续新 `#bind(sym, ptr)`**（不往 `dyn` 写新绑定；已知已绑定则返回 `false`，否则保守返回 `ShapedValue(raw1)`），**`dyn` 中已有绑定槽的 `#field` 以及之后新分配槽的直接指针 `#deref`/`#write`/`#touch`/`#drop` 依然 100% 可信、照常分析**。
  - **静态帧布局准入条件**：`!has_untracked_layout && !has_untracked_binds`。
- **各类动态操作的最小退化规则**：
  1. **`#allocate(unknown_shape)` / `#block(unknown_proto)`**：`has_untracked_layout = true`，游标 `+1` 占位（`has_untracked_binds` 不变，已有槽与后续已知 `Shape` 槽含新 `#bind` 均照常精确分析）；
  2. **`#write(unknown_ptr, val)`**：对帧链中每一帧弱化所有可变槽的 `slot_vals[off]` 为 `ShapedValue(sl)`；**若该帧存在任意 `is_mut && state == Uninitialized` 的槽位**，由于 `#write(unknown_ptr)` 可能将其翻转为 `Live` 进而改变 `#this` 的 `open_shape` 与闭合后的 `closed_shape`，置 **`has_untracked_layout = true`**；若所有可变槽均已为 `Live`，两位均不受影响；
  3. **`#bind(unknown_sym, known_ptr)`** / **`#bind(known_sym, unknown_ptr)`**（`known_sym` 未在 `dyn` 绑定时；若已绑定则必返回 `false`、无副作用不退化）：`has_untracked_layout = true; has_untracked_binds = true;`（已有绑定槽继续有效，后续新 `#bind` 不写入 `dyn`）；
  4. **静态 `#drop(known_ptr)`**：仅移除该槽（`dyn.drop_by_offset(off); slot_vals.erase(off);`），两位不变，其余槽与后续新槽照常分析；
  5. **动态 `#drop(unknown_ptr)`**：`clobber_all_frames()` 清空当前帧及所有祖先帧的旧槽与 `slot_vals`（保留游标 `open_shape.size` 不回退），并置 `has_untracked_layout = true; has_untracked_binds = true;`；**之后新分配的槽位依然正常进入 `dyn` 与 `slot_vals`，通过直接指针继续精确分析**。
- **`#branch` 合流规则（按 `offset` 对齐）**：
  - 记分支前 `pre_size = dst.dyn.open_shape.size`；`out.dyn.open_shape.size = std::max(tf, ef)`（防分支后新分配撞旧 `offset`）；
  - 遍历 `tf.dyn.entries` 按 `off = fe.offset()` 在 `ef.dyn` 查对侧：仅当两侧均存在且 `FieldEntry`（`sym`/`state`/`sub_shape`/`mut`）完全一致时，写入 `out.dyn` 并将 `join_values(tf.slot_vals[off], ef.slot_vals[off])` 写入 `out.slot_vals[off]`；
  - 任何单侧缺失或 `FieldEntry` 不一致均置 `has_untracked_layout = true; has_untracked_binds = true;`，并对 `off >= pre_size` 记录 `bad_new_slots`（合流后调一次 `rebuild_fields()`）；
  - 闭合不变量：满足 `!has_untracked_layout && !has_untracked_binds` 的帧按 `offset` 升序闭合（`dyn.intern_closed_shape`），天然满足 RFC-002 `dst_off[i] <= src_off[i]` 两阶段原地闭合；同名 `#drop` 后换类型重绑自然分到不同 `offset`，`SymbolicSlot{frame_id, offset, field_path, target_shape, mutability}` 直接按物理 `offset` 寻址。

#### 2.2 `#this` 观测语义与父帧 `entries` 维护
Core 语义中不存在 `#parent` 原语（`__parent` 只是通过 `#this` 作为 seed 传入子块），因此 **`#this` 是静态帧开放 `Shape` 的唯一直接观测点**：
- **静态开放帧的父帧 `entries` 维护**：
  - **静态父帧**：运行时不维护动态 `d->entries`（`FrameDesc::push_child_entry` 对静态帧为 no-op）；静态父帧仅在自身求值 `#this` 时物化此刻的 `.rodata` 带洞 `ShapeLayout`（此时子帧要么尚未入栈，要么已闭合出栈）。
  - **动态父帧 + 静态子帧**：**不需要**在 `.rodata` 生成“开放并集 `open_shape`”；`push_static_frame(body_size, align)` 入栈仅按 `(body_size, align)` 分配栈空间（传 `nullptr` 或省略 `open_shape` 参数，整个 `FrameStack` 入栈/闭合/出栈从不解引用静态帧 `open_shape`），**每次 `#bind`/`#drop`/`#allocate`/`#block` 零更新，绝不维护动态可变 shape**。
  - **协程挂起反射守卫**：唯一能在子帧活跃期间顺着父帧 `entries` 观察子帧 `open_shape` 的途径是协程挂起后的 `#coro_root_frame`。Soufflé 将 `frame_has_coro_or_unknown_write`（含 `#resume`）沿 `frame_ancestor` 向上传递，凡自身或任意子树可能挂起协程的帧直接否决静态化（走动态帧；因此静态子树本身也不可能挂起协程），从而从根上保证**任何静态帧在活跃期间绝不会被父帧 `entries` 观测到中间状态**。
- **静态帧 `#this` 惰性 intern 与物化（零膨胀、动静完全一致）**：
  - 静态可确定的 `#drop` **完全不影响帧静态性**，也**不需要** `lang_rt_set_static_frame_shape` 或修改 `AotBridge`。
  - `AstConstProp` 在 `#allocate`/`#bind`/`#drop` 时**绝不**写入 `ShapeArena`（零膨胀）。
  - **仅在访问 `#this` 节点且 `!has_untracked_layout && !has_untracked_binds` 时**，`AstConstProp` 直接调用 `frame.dyn.intern_open_shape(rt.shapes)`（与动态帧 `#this` 完全相同的调用）得到去重后的完整 `const ShapeLayout*`，直接写入 `expr_summaries[this_e]` 的 `SymbolicFrame::open_shape`（自动通过 `ExprSummary` join 处理共享 `#evaluate` 多调用点冲突，并顺带支持 `#field(#this, .shape_ptr)` 常量折叠）。
  - `LlvmBackend` **仅在物化裸 `#this` 时**，直接读取 `cp_.expr_summaries[this_e]` 中的 `const ShapeLayout*` 并复用现有 `emit_static_shape_gv(*sh)` 发射去重 `.rodata` 常量，拼出 `PointerLayout{this_sf, @.shape.<id>, 1}`，**不在后端重建任何 Shape**。
  - 无裸 `#this` 物化的静态帧，**生成 0 张开放 `.rodata` 表、零运行时开销**。

#### 2.3 `AstConstProp` 导出模型（`compiler/opt/AstConstProp.h`）

因为 `SymbolicSlot` 直接携带帧内物理 `offset`，`FrameSummary` 无需保存已 `#drop` 槽位的历史实体数组：

```cpp
struct FrameSummary {
    const Ast::Expr* block_expr = nullptr;          // 对应 #block 表达式（根帧为 nullptr）
    uint32_t frame_id = 0;
    bool is_static_layout = false;                  // 全程满足 !has_untracked_layout && !has_untracked_binds
    uint64_t body_size = 0;                         // 静态帧总栈空间字节数（供 push_static_frame）
    uint64_t body_align = 1;                        // 静态帧栈对齐（供 push_static_frame）
    const Runtime::ShapeLayout* closed_shape = nullptr; // fallthrough 闭合 ShapeLayout*（若确定）
    std::vector<uint64_t> closed_src_offsets;       // 存活具名字段按闭合顺序对应的源偏移（供两阶段闭合）
};
```

`ConstPropResult` 增加：
```cpp
std::unordered_map<const Ast::Expr*, FrameSummary> frame_summaries; // #block Expr* -> 静态帧布局与闭合信息
std::unordered_map<const Ast::Expr*, bool> expr_is_pure;            // 供 codegen 判断常量直出是否安全
```
（每个 `#this` 节点的完整只读 `const ShapeLayout*` 直接存在已有 `expr_summaries[this_e]` 的 `SymbolicFrame::open_shape` 中，无需额外 map。）

---

### 决策 3：大瘦身 `static_analysis.dl`——删除全部重复值/形状/指针推导

删除 `static_analysis.dl` 中 ~400 行冗余规则，Soufflé 仅接收极简结构 EDB + 来自 `ConstPropResult` 的事实 EDB，**总行数从 768 行压到 ~220 行**：

#### 删除的冗余规则（全部由 `AstConstProp` 单一事实源取代）
- 删除 EDB：`expr_const_val`、`val_type_shape`、`val_sym`、`val_proto`、`val_shape`、`val_raw1`、`struct_field`、`shape_field`、`proto_return_shape`、`intrinsic_reads_slot`。
- 删除 Stratum 1 推导：`expr_val`、`slot_val`、`expr_type_shape`、`slot_type_shape`、`expr_shape_val`、`slot_shape_val`、`ptr_const_val`、`ptr_field_shape`、`ptr_alloc_val`、`ptr_alloc_shape`、`slot_ptr_*`、`proto_result_val`、`proto_result_shape`、`proto_result_shape_val`、`frame_break_val`、`frame_break_shape`、`bind_alloc_val`、`deref_slot`、`deref_block`。
- 删除 Stratum 2/3 冗余汇总与白名单：`expr_const_sym`、`expr_const_raw1`、`expr_static_shape`、`expr_const_shape_val`、`frame_slot_unique_shape`、`frame_has_bad_bind`（L671–681 写死语法白名单）、`frame_has_bad_intrinsic`、`frame_has_non_const_bind_mut`。

#### 保留在 `static_analysis.dl` 的核心规则（~220 行，纯关系不动点与全局安全）
1. **新增来自 `ConstPropResult` 的精简 EDB 输入**：
   - `cp_eval_target(ev_e, callee_p)` / `cp_eval_unknown(ev_e)`
   - `cp_block_target(blk_e, callee_p)` / `cp_block_unknown(blk_e)`
   - `cp_branch_target(br_e, idx, callee_p)` / `cp_branch_unknown(br_e, idx)`
   - `cp_frame_layout_ok(f)`（对应 `FrameSummary::is_static_layout == true`）
   - `cp_expr_ptr_frame(e, target_f)`（表达式指向帧 `target_f`）
   - `cp_expr_ptr_slot(e, target_f, slot_off)`（表达式指向帧 `target_f` 的偏移槽位 `slot_off`）
   - `cp_expr_ptr_unknown(e)`（指针目标未知）
2. **调用图与帧层级**：`proto_runs_in`、`frame_parent`、`frame_ancestor`、`is_block_frame`、`monomorphic_eval`/`block`/`branch`。
3. **控制流最大不动点**：`expr_may_fallthrough` / `proto_may_fallthrough` → `frame_always_breaks`、`frame_has_break`、`proto_runs_in_branch` → `frame_has_conditional_bind_or_drop`。
4. **逃逸、协程挂起传播与跨帧 `#drop` 守卫**：
   - `frame_escapes`（`#resume` 传入帧/槽指针，或 `proto_may_escape_this`）；
   - `frame_has_coro_or_unknown_write`（含沿 `frame_ancestor` 向上传播，禁止任何可能挂起协程的祖先帧静态化）；
   - 跨帧 `#drop` 守卫：直接基于 `cp_expr_ptr_slot(ptr_e, target_f, _)`（`target_f != f`）和 `cp_expr_ptr_unknown(ptr_e)` 否决祖先帧（本帧静态 `#drop` **绝不**否决静态帧）。
5. **静态帧总判定**：
   ```prolog
   frame_disqualified(f) :- !cp_frame_layout_ok(f).
   frame_disqualified(f) :- frame_escapes(f).
   frame_disqualified(f) :- frame_has_coro_or_unknown_write(f).
   frame_disqualified(f) :- frame_has_non_mono_call(f).
   frame_disqualified(f) :- is_block_frame(f), !frame_always_breaks(f), frame_has_conditional_bind_or_drop(f).
   frame_disqualified(f) :- is_block_frame(f), !monomorphic_block(f, _).
   frame_disqualified(f) :- is_block_frame(f), monomorphic_block(f, bp), !is_ast_proto(bp).
   // + 跨帧 #drop 守卫
   static_frame(f) :- is_block_frame(f), !frame_disqualified(f).
   ```

---

### 决策 4：`LlvmBackend` / `LlvmStaticFrame` 直接消费 `cp_` 进行 Codegen

`HybridLowerer` 直接持有 `const Opt::ConstPropResult& cp_` 与 `const Analysis::AnalysisResult& analysis_`：

1. **统一开放帧布局与 `#this` 惰性物化（`LlvmStaticFrame.cpp`）**：
   - 废弃 `sym_id_to_idx` 与 `anon_expr_to_idx` 双轨，入帧直接按 `cp_.frame_summaries.at(block_expr)` 的 `body_size`/`body_align` 调用 `push_static_frame`，fallthrough 闭合直接传 `closed_shape` 与 `closed_src_offsets`，完全兼容 RFC-002 统一 `frame_stack` ABI 与两阶段原地闭合。
   - `#allocate` / `#allocate_val` / `#block`：直接查 `cp_.expr_summaries[expr]` 得到 `SymbolicSlot(cur_sf_id, offset)`，原地处理对应偏移并返回 `StaticPlace(offset)`（`#allocate` 不清零）。
   - `#bind(sym_e, ptr_e)`：直接 `#allocate`/`#allocate_val`/`#block` 初始化对应偏移；间接表达式（如 `#deref(#field(#this, __bv_count))`）求值 `sym_e` 与 `ptr_e`（保副作用/break）后直接返回 `true`。
   - `#drop(ptr_e)`（本帧静态槽）：求值 `ptr_e` 后返回 `unit`（零运行时开销）。
   - `#this` 物化：直接从 `cp_.expr_summaries[this_e]` 取完整 `const ShapeLayout*`，复用 `emit_static_shape_gv(*sh)` 拼出 `PointerLayout{this_sf, gv, 1}`。
   - `#field` / `#deref` / `#write`：直接按 `SymbolicSlot{frame_id, offset, field_path}` 发射静态 `GEP`。
2. **Codegen 直接消费 `cp_` 常量与 Shape**：
   - 表达式 Shape 与 `sret` 直接读 `cp_.expr_summaries[e].shape_layout(cp_.rt->shapes)`；
   - 对 `cp_.expr_is_pure[e] == true` 且 `cp_.expr_summaries[e].is_const()` 的表达式（含不可变槽 `#deref`、`#shape(x)`、静态 `#field` 常量），`lower_expr` 直接发射 LLVM 常量 / `.rodata` 全局指针（零 `load`、零 `lang_bc_shape_field_of`）；
   - 对非纯表达式但结果布局静态已知的，直接走 `TypedVal` 无装箱路径。

---

## 3. 实施路线图与净代码估计

| 阶段 | 范围 | 涉及文件 | 预估净改动 | 验收标准 |
|---|---|---|---|---|
| **Phase 0（PR 0）：`ShapeArena` 零拷贝序无关 intern + 复用 `DynamicFrame` + 动态 `#this` 只读快照** | 1. `ShapeArena::intern_table_` 改为 `unordered_set<const ShapeLayout*>` + C++20 异构查找 + 序无关多重集比对（miss 原样保序），新增零拷贝 `intern_shape(const ShapeLayout&)`，`FieldMapArena::build` 改收 `std::span<const FieldEntry>`<br>2. 让 `DynamicFrame` 完整实现 5-3-0 拷贝/移动、按相对 `offset` 索引、无栈模式（`frame_stack == nullptr`）及 `intern_open_shape`/`intern_closed_shape`；动态帧 `#this` 改调 `d->intern_open_shape(shapes)` | `compiler/runtime/Shape.{h,cpp}`<br>`compiler/runtime/FieldMap.{h,cpp}`<br>`compiler/runtime/Runtime.cpp`<br>`compiler/runtime/FrameStack.{h,cpp}`<br>`compiler/eval/Evaluator.cpp`<br>`compiler/aot/AotBridge.cpp`<br>`compiler/tests/` | **+80 / -50 行** | 单测验证：`intern_shape` 命中去重、序无关去重、不重排偏移、`DynamicFrame` 5-3-0 拷贝/移动与无栈模式、`p := #this` 不被后续 `#bind`/`#drop` 污染、全量 runtime / eval / AOT 测试全绿 |
| **Phase 1（PR 1）：`AstConstProp` 复用 `DynamicFrame` + 封闭世界退化与 `FrameSummary` 导出** | `FrameEnv` 嵌入 `Runtime::DynamicFrame` + 按 `offset` 索引的 `slot_vals` + `has_untracked_layout`/`has_untracked_binds`；`ConstPropResult` 增加 `frame_summaries` 与 `expr_is_pure`；`#this` 直接调 `dyn.intern_open_shape(rt.shapes)` 存入 `SymbolicFrame::open_shape` | `compiler/opt/AstConstProp.{h,cpp}`<br>`compiler/tests/test_ast_const_prop.cpp` | **+90 / -50 行** | 单测验证 `h_smart_bind` 展开片段、同名 `#drop` 换类型重绑、`#write(unknown_ptr)` 对含 `Uninit` 可变槽帧的退化、动态 `#allocate`/`#bind`/`#drop` 后的局部槽分析、每处 `#this` 的 `ShapeLayout` 与动态求值一致 |
| **Phase 2（PR 2）：Breaking Change——`analysis -> opt` 与 Soufflé 大瘦身** | 1. `check_arch.py` / `CMakeLists.txt` 允许 `analysis -> opt`<br>2. 删除 `static_analysis.dl` 中 ~400 行重复值/形状/指针推导与 `#bind` 语法白名单<br>3. `StaticAnalysis.{h,cpp}` 直接读取 `ConstPropResult` 填 EDB；`frame_has_coro_or_unknown_write` 沿 `frame_ancestor` 向上传递 | `scripts/check_arch.py`<br>`compiler/CMakeLists.txt`<br>`compiler/analysis/static_analysis.dl`<br>`compiler/analysis/StaticAnalysis.{h,cpp}`<br>`compiler/tests/test_static_analysis.cpp` | **净删 ~280 行** | `check_arch.py` + `test_static_analysis` 全绿；3 个 benchmark 静态帧率大幅跃升、Soufflé 耗时明显下降 |
| **Phase 3（PR 3）：`LlvmBackend` / `LlvmStaticFrame` 直接消费 `cp_`** | 1. `LlvmStaticFrame` 直接用 `FrameSummary` 布局 + `SymbolicSlot::offset` + `#this` 复用 `expr_summaries[this_e]` 的 `ShapeLayout*` 发射 `.rodata`<br>2. `HybridLowerer` 直接读 `cp_` 做常量直出、Shape 查询与 `GEP` 寻址<br>3. 同步更新 `std/design/STATIC_ANALYSIS.md` | `compiler/backend/LlvmLowerer.h`<br>`compiler/backend/LlvmBackend.cpp`<br>`compiler/backend/LlvmStaticFrame.cpp`<br>`std/design/STATIC_ANALYSIS.md` | **+110 / -130 行** | 全量单测 + 6 个 Layer 1 AOT + `test_pack_exe` + 新增 `#drop`/重绑/`#this` 快照 AOT 测试 + 3 个 AOT Benchmark 前后实测 |

---

## 4. 非目标与架构边界
- **保持 RFC-002 统一 `frame_stack` ABI**：不引入 C 栈 `alloca` 静态帧，不破坏静态/动态帧统一内存模型。
- **不修改 `lib/std/` 标准库**：所有静态化收益完全来自编译器分析与降级统一，不靠改写标准库语法糖绕路。
- **不保留兼容旧路径**：彻底删除 `static_analysis.dl` 中被 `AstConstProp` 取代的重复推导，保证单一事实源（SSOT）。

---

## 5. 实施记录与验收实测

- **PR #94（Phase 0）**：`ShapeArena` 零拷贝序无关 `intern_shape`、`DynamicFrame` 5-3-0 拷贝/移动与纯形状状态机解耦、动态帧 `#this` 只读快照。
- **PR #95（Phase 1）**：`AstConstProp` 引入 `AbstractFrameShape = {DynamicFrame dyn, has_untracked_layout, has_untracked_binds}` 统一表达完整/部分帧快照，完全消除 `frame_version`。
- **PR #96（Phase 2 + Phase 3 合并）**：
  - `analysis -> opt` 单向依赖生效，`static_analysis.dl` 从 768 行精简至 ~235 行，仅保留 5 张 `.output` 关系（`static_frame`、`frame_always_breaks`、`monomorphic_block`、`monomorphic_eval`、`monomorphic_branch`）；
  - 演进调整：
    - 移除冗余的 `frame_has_conditional_bind_or_drop`（分支布局分歧已由 `AstConstProp::merge_branch_stacks` 置 `has_untracked_layout` 精确捕获），将 `frame_has_coro_or_unknown_write` 收敛为 `frame_may_suspend`（仅 `#resume` 沿 `frame_ancestor` 向上传播）；
    - 将 `AstConstProp.cpp` 拆分为 `AstConstPropInternal.h` / `AstConstPropLattice.cpp` / `AstConstPropRewriter.cpp` / `AstConstProp.cpp`；
    - 保持 `AstConstProp` 与 Soufflé 干净的 `Expr*` 索引，由 `AstInline` 负责拆分共享零参 Builtin（`#this`/`#caller`/`#in`）并隔离嵌套 `AstProtoVal` 的 `clone_map`；
    - 新增 `cp_branch_dead(br_e, idx)` 将 `AstConstProp` 常量 `#branch` 条件接入 Soufflé 与 `LlvmBackend`，移除后端 `|| !fsum.closed_shape` 补丁；
    - 在 `AstConstProp` 中实现递归不动点迭代与 widening（`join_loop_stacks` / `frame_stacks_equal` / `ActiveProto` + 递归 `#block` 种子 widening），彻底删除 `scan_expr` / `self_rec_protos_` 与 `sc.has_drop -> clobber_all_frames()`；
    - `StaticPlace` 直接持有 `const Opt::AbstractFrameShape*` 支持部分快照静态步进与惰性 `#this` `.rodata` 物化。
  - **Soufflé 2.5 + LLVM 19 全量验证**：`ctest` 22/22、`check_arch.py` 5/5、6 个 Layer 1 AOT E2E（`test_literals` / `test_ops` / `test_blocks_and_bindings` / `test_functions` / `test_tuples` / `test_raii_mem`）与 `test_pack_exe` AOT 全绿。
  - **AOT Benchmark 实测（Soufflé 2.5 + LLVM 19 `-O2`）**：
    - `bench_loop`：`static_blocks = 19`（`dyn_block_fn = 23`），中位运行 3.61s（min 3.26s）；
    - `bench_calls`：`static_blocks = 41`（`dyn_block_fn = 42`），中位运行 14.90s（min 14.15s）；
    - `bench_mem_struct`：`static_blocks = 15`（`dyn_block_fn = 15`），中位运行 6.75s（min 6.71s）；
    - **实测暴露的标准库瓶颈**：`lib/std/syntax/ops.lang` 中 `p_if_bool` 将 `if`/`while` 包装成 `#evaluate(${ __p := __if_t if __if_c.__raw else __if_e ; #drop(__parent.__if_*); #break($.__p) })`，一方面跨帧 `#drop` 否决父帧静态化，另一方面把两个分支原型 join 成未知 `Prototype` 后再 `#evaluate`，导致所有非常量条件 `if`/`while` 退化为 `@lang_rt_eval_proto` 间接调用（无法进入 `AstConstProp` 递归不动点）；此外被多个 `#block` 共享的运算符原型尚未按调用点克隆，共享 `#this` 导致跨帧冲突。这两项属于 Layer 1 标准库与 `#block` 克隆的后续优化方向。
