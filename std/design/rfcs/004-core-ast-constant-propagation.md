# RFC-004: Core AST 常量传播与死分支剪枝 Pass（`AstConstProp`）

- **状态**：Finalized v2（已按 RFC-005 统一求值底座精简，待评审后开工）
- **日期**：2026-12-06
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0003-static-shape-rodata-and-embedded-bc.md`、`std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`、`std/design/rfcs/002-unified-frame-stack-and-return-protocol.md`、`std/design/rfcs/005-unified-eval-substrate-and-module-architecture.md`
- **关联 Issue**：#76（主跟踪）、#82（LLVM -O2 常量传播）、#89（非逃逸静态帧 `alloca` 提升）、#75（后续 1-CFA / 特化）

---

## 1. 设计目标与严格边界

本 Pass（`Opt::const_propagation`）是一个纯 **`Core AST -> Core AST`** 的局部部分求值与化简 Pass，与 `Opt::inline_small_protos` 组成 Soufflé 静态分析之前的**廉价内循环**：

```text
Core AST
  └─▶ [廉价内循环: inline_small_protos ↔ const_propagation]  (收敛即停，可由编译脚本编排)
        └─▶ LlvmBackend 内部：
              ├─▶ (可选) 1 遍只读 const_propagation 产出 expr_summaries + RuntimeContext
              ├─▶ Analysis::analyze_ast(ast, expr_summaries)  (Soufflé 0-CFA / static_frame 判定)
              └─▶ LLVM IR Emit + PureOps.bc + LLVM -O2
```

### 三条铁律
1. **严格只处理 Core 层且严格遵守 `check_arch.py` 分层（`opt -> {"ast", "runtime", "utility"}`）**：
   - 直接复用 `Runtime::RuntimeContext`（`ShapeArena`、`SymbolPool`、`FieldMapArena`、`PrototypeArena`、`VirtualStack`）、`Runtime::Value`、`Runtime::eval_intrinsic`、`Runtime::intern_ast_value` / `reify_ast_value` 与 `compiler/runtime/PureOps.h`；
   - **零平行轮子**（不重造 `ShapeInterner`、`PrototypeValue`、`ShapeField` 或 `try_reify_ast_value`）；
   - **零 Layer 1 语法特判、零魔术符号名、零 `analysis/`/`aot/`/`eval/`/`backend/`/`caps/` 依赖**。
2. **分工明确，不造第二套指向分析、不做克隆膨胀**：
   - `AstConstProp` 只处理局部数据流与直接嵌套 `#block` 帧栈中可直接追踪的常量与已知 `ShapeLayout*`；对共享 `const Expr*` 只做单调汇合、**绝不克隆节点**；
   - 小原型按调用点克隆分离交给 `inline_small_protos`，跨函数间接 `Prototype` 的全局单态性与逃逸分析交给 Soufflé（留在 `LlvmBackend` 内部）。
3. **Soundness-First（求值与校验分离，绝不破坏可观测语义）**：
   - 任何不确定路径、未知间接调用、跨帧逃逸或可能触发 trap 的操作一律保守退化或按第 6 节策略诊断；
   - Phase 2 改写严格分离**实参求值**与**运行期校验**，绝不丢弃可能产生副作用或运行期校验 trap 的子表达式，绝不在 `ExprPtr` DAG 中制造循环引用。

### 可配置选项（`ConstPropOptions`）

```cpp
enum class TrapPolicy : uint8_t {
    PreserveRuntimeTrap,   // 静默保留运行期 trap（用于严格等价性测试）
    WarnOnGuaranteedTrap,  // 默认：对必然路径（及高置信缺陷）输出 Warning，保留运行期 trap
    RejectUnconditional,   // 严格模式：必然执行路径（branch_depth == 0）直接静态报错拒绝编译
};

struct ConstPropOptions {
    bool enabled = true;
    bool analyze_only = false;       // 仅执行 Phase 1 产出 expr_summaries，跳过 Phase 2 AST 重写
    size_t max_struct_fields = 32;   // Shaped 字段级展开的最大字段数
    size_t max_struct_depth = 3;     // Shaped 嵌套展开最大深度
    size_t max_eval_nodes = 64;      // #evaluate 抽象求值原型节点上限
    size_t max_opt_rounds = 4;       // inline_small_protos ↔ const_propagation 内循环上限
    TrapPolicy trap_policy = TrapPolicy::WarnOnGuaranteedTrap;
};
```

---

## 2. 基于 `RuntimeContext` 的极简部分求值抽象值系统

依据 RFC-005 §5，Phase 1 直接持有轻量级 `Runtime::RuntimeContext`（按小栈配额初始化，例如 1MB scratch / 1MB frame），所有编译期完全已知的 Core 值**100% 是真实的 `Runtime::Value`**（其字节切片驻留在部分求值器私有的单调常量区或 `scratch_stack`，生命周期与 `ConstPropResult::rt` 一致）。

### 2.1 `AbstractValue` 结构格

```text
Top                                                    (连 ShapeLayout* 都未知)
 ▲
Shaped(const Runtime::ShapeLayout*, known_fields)      (已知布局，内容未知或部分字段已知)
 ▲
Runtime::Value | SymbolicFrame | SymbolicSlot (编译期精确值 / 开放帧或槽符号地址)
 ▲
Bottom                                                 (不可达 / #break 或发散后)
```

```cpp
struct AbstractValue;

// 仅用于尚未闭合的开放帧与帧内槽/嵌套字段相对坐标（随 FrameStack 拷贝自然有效，
// #deref 时实时读取槽内最新值，零脏快照、零裸指针悬空）。
struct SymbolicFrame {
    uint32_t frame_id = 0;
};

struct SymbolicSlot {
    uint32_t frame_id = 0;
    uint32_t slot_id = 0;
    std::vector<uint32_t> field_path;            // 槽内嵌套字段索引路径
    const Runtime::ShapeLayout* target_shape = nullptr;
    uint8_t mutability = 0;                      // 0 = 不可变, 1 = 可变
};

struct ShapedValue {
    const Runtime::ShapeLayout* layout = nullptr;
    // 按 field_idx 升序的稀疏表：仅存已知（非全未知）字段；
    // 空即“仅知 ShapeLayout*，内容全未知”（零堆分配；超 max_struct_fields / max_struct_depth 时直接留空）。
    std::vector<std::pair<uint32_t, AbstractValue>> known_fields;
};

struct AbstractValue {
    struct Bottom {};
    struct Top {};

    std::variant<
        Bottom,
        Runtime::Value,   // 编译期常量值：RawBytes / Symbol / Prototype / Pointer(Shape) / FieldMap / 闭合 Struct
        SymbolicFrame,    // 开放帧 Pointer(#this)
        SymbolicSlot,     // 开放帧槽/子字段 Pointer
        ShapedValue,      // 仅知 ShapeLayout* 或部分字段已知
        Top
    > data;

    bool is_const() const noexcept;                          // 能否直接经 Runtime::reify_ast_value 落盘
    const Runtime::ShapeLayout* shape_layout(const Runtime::ShapeArena& shapes) const noexcept;
};
```

**`is_const()` 判定（O(1)）**：
- `std::holds_alternative<Runtime::Value>(data)` 时为真（包括 `unit`、任意宽度 `RawBytes`、`Symbol`、`Prototype`、`.rodata` `Pointer(Shape)`、`FieldMap`、全常量闭合 `Struct`；其中任意 0B ZST（`sl->size == 0`，如 `unit` 及各类 tag 结构体）均保留各自 `ShapeLayout*` 类型信息，表示成 `Runtime::Value{addr(sl), nullptr}`（唯一居民、零字节分配、恒为 `is_const()`））；
- `SymbolicFrame`、`SymbolicSlot`、`ShapedValue`、`Top`、`Bottom` 一律为假（天然防止栈/帧地址或 `Handle` 被误落盘为 `AstValue`）。

**注**：`Runtime::Value` 常量值的字节存储须确保跨表达式不悬空——所有提升/计算产出的 `Runtime::Value` 常量写入 `ConstPropContext` 的单调 arena（或仅在 `eval_intrinsic` 临时边界使用 `rt.scratch()` 后拷贝至稳定字节池），保证 `Runtime::Value::ptr` 在整个 Pass 与 `ConstPropResult` 存活期间恒定有效。

### 2.2 极简汇合规则 `join(left, right)`

满足交换律、结合律、幂等律：
1. **边界元素**：`Bottom ⊔ x = x`、`Top ⊔ x = Top`。
2. **异布局升 `Top`**：比较 `left.shape_layout(shapes)` 与 `right.shape_layout(shapes)`（指针相等 O(1)）；不等或任一为空 → `Top`。
3. **同 `ShapeLayout*` 汇合**：
   - 同为 `Runtime::Value`（`v1`、`v2`）：字节完全相等（`memcmp == 0`）→ 保持 `v1`；否则若为非叶子结构体且未超深度/字段上限，仅将两方字节仍相同的子字段写入 `ShapedValue::known_fields`，否则退化为 `ShapedValue{layout, {}}`；
   - 同为 `SymbolicFrame` 且 `frame_id` 相同 → 保持；
   - 同为 `SymbolicSlot` 且 `(frame_id, slot_id, field_path, target_shape, mutability)` 全等 → 保持；
   - 涉及 `ShapedValue`：任一方 `known_fields.empty()` → `ShapedValue{layout, {}}`（O(1) 零分配快路径）；双方均非空 → 按 `field_idx` 有序双指针交集归并（仅保留归并后非全未知的字段，空即自动退化为全未知）；
   - 其余同布局不同变体（如 `Runtime::Value(null_ptr)` ⊔ `SymbolicSlot`）→ `ShapedValue{layout, {}}`。

### 2.3 镜像 `Runtime::FrameDesc` 的帧模型（`Static` vs `Dynamic`）与 `FlowState`

```cpp
enum class FlowState : uint8_t {
    Normal,    // 存在可正常落入下一位置的路径
    Broke,     // 必然已执行 #break：在 #block 边界被拦截，父帧保持 Normal
    Diverged,  // 必然已命中 trap 或不返回回边：若 break_acc == Bottom 则穿透 #block 向上传播
};

struct SlotEntry {
    uint32_t alloc_seq = 0;                  // 单调递增分配序号（镜像 DynamicFrame 的 FieldEntry::offset()）
    Utility::SymbolId sym = 0;               // 0 = 匿名未绑定槽
    bool is_live = false;                    // false = Uninitialized, true = Live
    bool is_mut = false;                     // false = 不可变, true = 可变
    AbstractValue value = AbstractValue::bottom();
};

struct FrameEnv {
    enum class Mode : uint8_t { Static, Dynamic };

    uint32_t frame_id = 0;
    uint32_t next_slot_id = 0;
    uint32_t next_alloc_seq = 0;
    Mode mode = Mode::Static;
    std::unordered_map<uint32_t, SlotEntry> slots; // 活槽表（#drop 直接 O(1) erase，零 tombstone）
    std::unordered_map<Utility::SymbolId, uint32_t> field_map;
    FlowState flow = FlowState::Normal;
    AbstractValue break_acc = AbstractValue::bottom();
};

struct FrameStack {
    std::vector<FrameEnv> active_frames;     // back() 为当前帧，前面为活跃祖先帧
    uint32_t next_frame_id = 1;

    FrameEnv& current() { return active_frames.back(); }
    FrameEnv* find(uint32_t frame_id);
};
```

**`Static` 与 `Dynamic` 帧的行为边界**：
- **`Static`**：`slots` 与 `field_map` 完备——`#field(#this, sym)` 未命中返回确定空指针 `Runtime::Value(PointerLayout{})`，`#deref`/`#write` 查不到 `slot_id` 判必然 trap，`#block` fallthrough 收集 `is_live && sym != 0` 的活槽并按 `SlotEntry::alloc_seq` 升序排序（与 runtime `Coroutine::finish_frame_close` 按 `FieldEntry::offset()` 排序对齐），通过 `rt.shapes.intern_struct_auto(specs)` 静态闭合出 `Runtime::Value` 或 `ShapedValue`。
- **`Dynamic`**：出现动态 `#allocate`（动态 `Shape` 或动态 `is_mut`）、动态 `#bind`、动态 `#drop`、或 `#branch` 两侧某槽状态不一致时切入 `Mode::Dynamic`：
  - 局部单槽不一致仅移除该槽，**同帧内其他静态槽继续保留**；
  - 未知 `#drop` 或未知 `#evaluate` 清空当前帧 `slots` 与 `field_map`（`clobber_frame_all`）；
  - `Dynamic` 帧上未命中不判空指针、不判必然 trap，`#block` fallthrough 返回 `Top`。

**`#block` 退出时 `(flow, break_acc)` 的 5 种完备组合**：

| `#block` 结束时的 `(flow, break_acc)` | 语义 | `#block` 退出结果 |
| :--- | :--- | :--- |
| `(Normal, Bottom)` | 必然 fallthrough | `fallthrough_val`，父帧 `Normal` |
| `(Normal, 非 Bottom)` | 可能 `#break`，也可能 fallthrough | `join(break_acc, fallthrough_val)`，父帧 `Normal` |
| `(Broke, 非 Bottom)` | 必然 `#break`（无 fallthrough） | `break_acc`，父帧 `Normal` |
| `(Diverged, 非 Bottom)` | 未 `#break` 路径必然发散，但此前有路径 `#break` | `break_acc`，父帧 `Normal` |
| `(Diverged, Bottom)` | 所有路径必然发散 | 父帧置 `Diverged`，返回 `Bottom` |

**`weaken_mut_slots_keep_shape(frame)`**：Core 规定 `#write` 绝不能改变槽位 `Shape`，因此未知 `#write`、外部 FFI、`#resume` 或自递归预退化时，仅将 `slot.is_mut == true` 且 `layout->size > 0` 的槽降级为 `ShapedValue{layout, {}}`（任意 0B ZST 保持自身 `Runtime::Value{addr(layout), nullptr}`），保留全部不可变常量、`ShapeLayout*` 与 `field_map`。

---

## 3. Core AST 节点传输函数（3 种 `Expr`）与根帧 / 独立原型覆盖

1. **`ValueExpr(v)`（唯一入口提升）**：
   - 直接调用 `Runtime::intern_ast_value(rt, v)`，将字节持久化后返回 **`Runtime::Value(val)`**。
   - **协程根帧与独立原型覆盖**：
     - 顶层主根帧以全新 `FrameStack{ { FrameEnv{frame_id=0} } }`、初始 **`branch_depth = 0`** 启动；
     - 整份 AST 中所有未在调用点直接求值的 `AstProtoVal(body)`（`#new` 协程体、闭包体、未内联大原型）额外以独立根帧、初始 **`branch_depth = 1`** 各跑一遍抽象解释（避免 `RejectUnconditional` 误杀未调用代码）。
2. **`SequenceExpr(items)`**：
   - `items.empty()` → 原样保留（Phase 2 永不构造空 `SequenceExpr`），保守返回 `Top`；
   - 按序求值 `items[0 .. n-1]`：任意项求值后若 `cur_frame.flow != FlowState::Normal`，**立刻短路停止**返回 **`Bottom`**；
   - 全部 `Normal` 时返回 `items.back()` 的 `AbstractValue`。
3. **`BuiltinExpr(kind, args)`**：
   - 严格从左到右按序求值 `args[0 .. k-1]`：任意实参求值后若 `cur_frame.flow != FlowState::Normal`，**立刻短路停止**且不执行 Builtin 本体，返回 **`Bottom`**；
   - 全部实参 `Normal` 后按第 4 节分派。

---

## 4. 全部 20 个 Core Builtin 的分析规则（严格对齐 `CORE_SPEC.md` 与 `Evaluator.cpp`）

> **`raw1` 布尔判定统一约定**：与 `Evaluator.cpp` 一致，所有 `raw1` 布尔参数（`#branch` 条件、`#allocate*`/`#block` 的 `is_mut`）均按 **`byte != 0` 为真、`byte == 0` 为假**解析。

### 4.1 环境与协程游标（3 个）

| Builtin | 返回 `AbstractValue` |
| :--- | :--- |
| `#this` | `SymbolicFrame{cur_frame_id}` |
| `#caller` | `ShapedValue{handle_shape, {}}` |
| `#in` | `ShapedValue{pointer_shape, {}}` |

### 4.2 分配与槽状态机（5 个）

| Builtin | 分析规则 |
| :--- | :--- |
| `#allocate(shape_expr, mut_expr)` | 若 `shape_expr` 为 `Runtime::Value(Pointer(Shape))`（`rt.shapes.is_valid_shape_ptr(p)`）且 `mut_expr` 为 `Runtime::Value(raw1(b))`：分配 `slot_id = cur_frame.next_slot_id++` 与 `alloc_seq = cur_frame.next_alloc_seq++`，写入 `slots[slot_id] = SlotEntry{alloc_seq, sym=0, is_live=false, is_mut=(b!=0), ShapedValue{target_sl}}`，返回 `SymbolicSlot{cur_frame_id, slot_id, {}, target_sl, b!=0}`；否则置 `cur_frame.mode = Mode::Dynamic`，返回 `ShapedValue{pointer_shape}`。 |
| `#allocate_val(val_expr, mut_expr)` | 若 `val_expr` 有已知 `ShapeLayout* sl` 且 `mut_expr` 为 `Runtime::Value(raw1(b))`：分配 `slot_id` 与 `alloc_seq = cur_frame.next_alloc_seq++`，写入 `slots[slot_id] = SlotEntry{alloc_seq, sym=0, is_live=true, is_mut=(b!=0), val_expr}`，返回 `SymbolicSlot{cur_frame_id, slot_id, {}, sl, b!=0}`；否则置 `cur_frame.mode = Mode::Dynamic`，返回 `ShapedValue{pointer_shape}`。 |
| `#touch(ptr_expr)` | 若 `ptr_expr` 为 `SymbolicSlot{frame_id, slot_id, field_path, ...}`：<br>1. `frame_id != cur_frame_id` 或 `!field_path.empty()` → 触发第 6 节必然 trap；<br>2. 查 `cur_frame.slots.find(slot_id)`：找到且 `!is_live` → 置 `is_live = true`；找到且 `is_live` → 触发必然 trap；未找到且 `Static` → 触发必然 trap，`Dynamic` 则保守跳过；<br>其他未知 `ptr_expr` → 保守跳过。返回 `Runtime::Value(unit)`。 |
| `#bind(sym_expr, ptr_expr)` | 若 `sym_expr` 为 `Runtime::Value(Symbol(sym_id))` 且 `ptr_expr` 为 `SymbolicSlot{target_fid, slot_id, {}, ...}`：<br>1. `target_fid != cur_frame_id` 或槽不存在/已绑定，或 `sym_id` 已在 `field_map` → `Static` 下返回 `Runtime::Value(raw1(0))`，`Dynamic` 下返回 `ShapedValue{raw1_shape}`；<br>2. 否则写入 `field_map[sym_id] = slot_id`、`slots[slot_id].sym = sym_id`，返回 `Runtime::Value(raw1(1))`；<br>若动态未知 → 置 `cur_frame.mode = Mode::Dynamic`（`sym_expr` 非常量时清空 `field_map`），返回 `ShapedValue{raw1_shape}`。 |
| `#drop(ptr_expr)` | 若 `ptr_expr` 为 `SymbolicSlot{frame_id, slot_id, field_path, ...}`：<br>1. `!field_path.empty()`（子字段指针）→ 触发第 6 节必然 trap；<br>2. 查目标帧 `slots.find(slot_id)`：找到则移除 `field_map` 并 `slots.erase(slot_id)`；未找到且 `Static` → 触发必然 trap，`Dynamic` 保守跳过；<br>若地址未知：对当前协程活跃链中所有可达帧置 `Mode::Dynamic` 并清空 `slots`/`field_map`。返回 `Runtime::Value(unit)`。 |

### 4.3 原始内存读写（2 个）

| Builtin | 分析规则 |
| :--- | :--- |
| `#deref(ptr_expr)` | 1. **`Runtime::Value(PointerLayout p)`**：若 `p.is_null()` → 触发第 6 节 `DerefNullPtr`；否则直接调 `rt.deref(p)`（自动原生支持 `.rodata` `ShapeLayout` 与 `ShapeField` 读取！）返回 `Runtime::Value(val)`；<br>2. **`SymbolicSlot{frame_id, slot_id, field_path, target_shape, ...}`**：查目标帧 `slots.find(slot_id)`：<br>　- 找到且 `is_live` → 从 `slot.value` 沿 `field_path` 实时读取（若 `slot.value` 为 `Runtime::Value`，直接按字段偏移切出子字段 `Runtime::Value`）；<br>　- 找到且 `!is_live`，或未找到且 `Static` → 触发 `DerefUninitOrDropped`；<br>　- 未找到且 `Dynamic` → 返回 `ShapedValue{target_shape}`；<br>3. 其他 `ShapedValue{pointer_shape}` → `Top`。 |
| `#write(ptr_expr, val_expr)` | 1. 若确定 `ptr_expr` 目标 `ShapeLayout*` 与 `val_expr` 已知 `ShapeLayout*` 不等 → 触发 `WriteShapeMismatch`；<br>2. **`SymbolicSlot{frame_id, slot_id, field_path, target_shape, mut}`**：查目标帧 `slots.find(slot_id)`：<br>　- 未找到：`Static` 触发必然 trap，`Dynamic` 落入规则 3；<br>　- **`field_path.empty()`**：`!is_live` 允许写入并置 `is_live = true`（即使 `!is_mut`）；`is_live && !is_mut` → 触发 `WriteToImmutable`；`is_live && is_mut` 更新 `slot.value = val_expr`（`val_expr == Top` 时保留 `ShapedValue{target_shape}`）；<br>　- **`!field_path.empty()`**：`!is_live` 触发必然 trap；`mut == 0` 触发 `WriteToImmutable`；否则沿 `field_path` 更新子字段（全为 `Runtime::Value` 时原地写新字节块保持 `Runtime::Value`）；<br>3. 否则（未知目标指针或 `Dynamic` 缺失槽）：对当前帧及暴露祖先帧调用 `weaken_mut_slots_keep_shape`；<br>返回 `Runtime::Value(unit)`。 |

### 4.4 导航与反射（2 个）

| Builtin | 分析规则 |
| :--- | :--- |
| `#field(ptr_expr, sym_expr)` | 当 `sym_expr` 为 `Runtime::Value(Symbol(sym_id))`：<br>1. **`Runtime::Value(PointerLayout p)`**：直接调 `Runtime::shape_field_of(p, sym_id)` 返回 `Runtime::Value(PointerLayout)`（原生覆盖 `.rodata` `ShapeLayout` 的 `size`/`align`/`fields` 与闭合结构体字段！）；<br>2. **`SymbolicFrame{frame_id}`**：查 `frame->field_map[sym_id]`：命中返回 `SymbolicSlot{frame_id, slot_id, {}, slot_shape, slot.is_mut}`；未命中且 `Static` 返回 `Runtime::Value(PointerLayout{})`（空指针）；未命中且 `Dynamic` 返回 `ShapedValue{pointer_shape}`；<br>3. **`SymbolicSlot{frame_id, slot_id, field_path, target_shape, mut}`**：在 `target_shape->fields` 查 `sym_id` 索引 `idx`；命中返回 `SymbolicSlot{frame_id, slot_id, field_path + [idx], sub_sl, mut && fe.mutability()}`，未命中返回 `Runtime::Value(PointerLayout{})`；<br>4. 其他 → `ShapedValue{pointer_shape}`。 |
| `#shape(val_expr)` | 若 `val_expr` 有已知 `ShapeLayout* sl` → 返回 **`Runtime::Value(PointerLayout{addr(sl), shapes.shape_meta, 0})`**；否则返回 `ShapedValue{pointer_shape}`。 |

### 4.5 控制流与协程切换（3 个）

| Builtin | 分析与重写规则 |
| :--- | :--- |
| `#branch(cond_expr, then_expr, else_expr)` | 1. `cond_expr` 为 `Runtime::Value(raw1(b != 0))`：仅分析 `then_expr`，记录 `FoldToThen`；<br>2. `cond_expr` 为 `Runtime::Value(raw1(0))`：仅分析 `else_expr`，记录 `FoldToElse`；<br>3. 否则：`branch_depth + 1`，克隆 `FrameStack` 分别分析 `then_expr` 与 `else_expr`：<br>　- 始终合并 `break_acc = join(then_frame.break_acc, else_frame.break_acc)`；<br>　- 仅一侧 `Normal`：采用该侧 `FrameStack`（保留合并后 `break_acc`），返回该侧结果；<br>　- 两侧均 `Normal`：分支前既有槽仅当两帧存活且 `(is_live, is_mut, sym)` 全等时保留并 `join` 值，否则切 `Dynamic` 移除该槽；分支内新槽仅当两侧集合/顺序/状态全等时合并，否则切 `Dynamic` 并退化指向新槽的 `SymbolicSlot` 为 `ShapedValue{pointer_shape}`；<br>　- 两侧均非 `Normal`：任一侧 `Broke` → `flow = Broke`，两侧均 `Diverged` → `flow = Diverged`，返回 `Bottom`。 |
| `#break(val_expr)` | `cur_frame.break_acc = join(cur_frame.break_acc, val_expr)`，置 `cur_frame.flow = FlowState::Broke`，返回 `Bottom`。 |
| `#resume(coro_expr, val_expr)` | 仅对活跃帧调 `weaken_mut_slots_keep_shape`，返回 `Runtime::Value(unit)`。 |

### 4.6 求值、单遍自递归预退化与协程生命周期（5 个）

| Builtin | 分析与重写规则 |
| :--- | :--- |
| `#evaluate(proto_expr)` | 若 `proto_expr` 为 `Runtime::Value(Prototype(pid))`（查 `rt.prototypes.get(pid)`）：<br>1. `IntrinsicProto{spec}` → 转第 5 节直接复用 `Runtime::eval_intrinsic`；<br>2. `AstProto{body}`：<br>　- **命中 `active_stack`（自递归回边）**：置 `cur_frame.flow = FlowState::Diverged`，返回 `Bottom`；<br>　- **首次进入 `body`** 且节点数 `<= opts.max_eval_nodes`：非自递归直接单遍求值；**含自递归（单遍预退化）**则在入口对 `active_frames` 调 `weaken_mut_slots_keep_shape`，若 `body`（不含子 `#block`）含 `#bind` 则置 `cur_frame.mode = Mode::Dynamic`，再单遍求值；<br>　- 超预算：置 `cur_frame.mode = Mode::Dynamic` 并 `clobber_frame_all`，返回 `Top`；<br>3. `FfiProto{b}` / `FfiBindPtrProto{s}` → `weaken_mut_slots_keep_shape`，返回 `ShapedValue{ret_sl}`；<br>4. 未知 `proto_expr` → `clobber_frame_all(cur_frame)`，返回 `Top`。 |
| `#block(proto_expr, is_mut_expr, [sym_i, val_i, mut_i]...)` | 1. 先在父帧按序求值全部参数（任意参数非 `Normal` 即短路返回 `Bottom`）；<br>2. 若 `proto_expr` 为 `Runtime::Value(AstProto{body})` 且未递归超限：压入新子帧，按序播种 `(sym_i, val_i, mut_i)`，在子帧运行抽象求值：<br>　- **穿透发散**：`child.flow == Diverged && child.break_acc == Bottom` → 弹出子帧，父帧置 `Diverged`，返回 `Bottom`；<br>　- **静态 fallthrough 闭合**（`child.flow == Normal && child.mode == Static`）：收集 `is_live && sym != 0` 的槽并按 `alloc_seq` 升序排序，若均有已知 `ShapeLayout*`，直接调用 `rt.shapes.intern_struct_auto(specs)` 构造闭合布局（全为 `Runtime::Value` 时拼装字节返回 `Runtime::Value`，否则返回 `ShapedValue`）；<br>　- **拦截 `Broke`**：`res = join(child.break_acc, fallthrough_val)`，弹出子帧，父帧保持 `Normal`；<br>　- 若 `res` 有已知 `ShapeLayout*` 且 `is_mut_expr` 为 `Runtime::Value(raw1(b))`：在父帧建匿名槽并返回 `SymbolicSlot`；否则父帧置 `Mode::Dynamic`，返回 `ShapedValue{pointer_shape}`；<br>3. 未知 `proto_expr` → 父帧置 `Mode::Dynamic` 并降级，返回 `ShapedValue{pointer_shape}`。 |
| `#new(proto_expr, frame_bytes, scratch_bytes)` | 不修改当前帧槽位，返回 `ShapedValue{handle_shape}`（非纯：分配协程表项）；`body` 由第 3 节独立根帧（`branch_depth = 1`）处理。 |
| `#destroy(coro_expr)` | 不修改当前帧槽位，返回 `ShapedValue{raw1_shape}`（非纯：销毁协程表项/可 trap）。 |
| `#coro_root_frame(coro_expr)` | 不修改当前帧槽位，返回 `ShapedValue{pointer_shape}`（非纯：无效句柄可 trap）。 |

---

## 5. 全部 6 类 Core Intrinsic 求值（100% 复用 `Runtime::eval_intrinsic`）

依托 RFC-005 落地后的 `Runtime::eval_intrinsic(RuntimeContext&, const IntrinsicSpec&)` 与 `compiler/runtime/PureOps.h` 独立 `*_ok` 谓词，**不再手写任何平行 Intrinsic 模拟器**：

1. **检查输入槽**：按 `spec` 需要的槽名（如 `lhs`/`rhs`/`src`/`map`/`sym`/`bytes`/`shape` 等）读取当前帧 `FrameEnv` 中对应的 `AbstractValue`；
2. **全常量（`is_const()`）快路径**：
   - 将各 `Runtime::Value` 临时播种进 `rt` 的隔离临时帧（`Runtime::BlockScope`）；
   - 调用 `Runtime::eval_intrinsic(rt, spec)`（内部已含 `compiler/runtime/PureOps.h` 的 `scalar_*` 除零/移位 UB 门禁与越界异常）；
   - 若执行成功：将返回的 `Runtime::Value` 拷贝入稳定字节池，返回 **`Runtime::Value(result)`**；
   - 若抛出异常（除零、移位越界、索引越界、槽宽度不匹配等）：按第 6 节触发对应 `Diagnostic`，置 `cur_frame.flow = FlowState::Diverged` 返回 `Bottom`（或保守退化为 `ShapedValue{ret_sl}`）；
3. **非全常量退化路径**：
   - **原生覆盖全部 15 种 `AstRuntimeOp`**（含 `FieldMapInsert` 与 `InternShape`！只要输入全常量即可直接编译期求值，无需特殊跳过）；
   - 输入不完全已知时，根据 `spec` 静态返回固定的 `ShapedValue{ret_sl}`（例如 `IntBinOp/FloatBinOp/CastOp` 返回对应宽度 `rawN`，`CmpOp` 返回 `raw1_shape`，`FieldMapCount`/`SymbolByteLen` 返回 `raw8_shape`，`FieldMapPtrShape`/`InternShape` 返回 `pointer_shape`；变长 `BytesSlice`/`BytesConcat`/`SymbolToBytes` 返回 `Top`）。

---

## 6. 静态非法操作诊断（`Diagnostic`）、Trap 策略与发散收敛

```cpp
struct Diagnostic {
    enum class Severity : uint8_t { Warning, Error };
    enum class Kind : uint8_t {
        DivByZero,
        ShiftOutOfRange,
        IndexOutOfBounds,
        WriteToImmutable,
        WriteShapeMismatch,
        DerefNullPtr,
        DerefUninitOrDropped,
        InvalidBuiltinArgShape,
    };

    Severity severity = Severity::Warning;
    Kind kind = Kind::DivByZero;
    const Ast::Expr* expr = nullptr;
    std::string message;
};
```

- **必然执行路径（`branch_depth == 0`）**：`WarnOnGuaranteedTrap` 发 `Warning`，`RejectUnconditional` 发 `Error` 拒绝编译；
- **条件分支内（`branch_depth > 0`，含独立分析的 `#new` 协程体与未调用闭包体）**：绝不静态拒绝；仅对高置信缺陷（`DivByZero`、`WriteToImmutable`、`WriteShapeMismatch`）发 `Warning`，对 `#deref` 缺字段等断言惯用法保持静默；
- **发散收敛红利（`FlowState::Diverged`）**：必然 trap 路径在 Phase 1 置 `cur_frame.flow = FlowState::Diverged` 返回 `Bottom`，Phase 2 原样保留该 trap 表达式；在 `ok if $.cond else <trap>` 汇合点 `ok ⊔ Bottom == ok`，断言分支不污染主路径。

---

## 7. Phase 2 单遍不可变重写规则（求值与校验分离、零克隆单调汇合）

对共享 `const Expr*` 的全部可达访问点采用**单调汇合**（重写决策 `Unvisited < FoldToThen | FoldToElse < KeepOriginal`、`expr_summaries[expr]` 跨访问点 `join`、`is_pure` 与校验通过标记跨访问点取合取 `&&`），**绝不克隆节点**。

### `is_pure(expr)` 的正式定义
`is_pure(expr)` 表示**消除该表达式的求值不改变任何可观测语义**（无状态修改、无 `#break`/`#resume` 控制流转移、必然正常终止且全部运行期前置校验静态必过）。Phase 1 在每次访问时自底向上计算单次纯度，对共享 `const Expr*` 的全部可达访问点取合取 `&&`：
- **`ValueExpr`**：恒为 `true`。
- **`SequenceExpr(items)`**：非空且全部 `items[i]` 均 `is_pure == true`（且未发生短路）。
- **`BuiltinExpr(kind, args)`**：先要求全部实参 `args[i]` 均 `is_pure == true`，再按 `kind` 判定：
  - **恒纯**：`#this`、`#caller`、`#in`、`#shape`；
  - **条件纯（只读查询，且该次访问全部运行期前置校验静态必过）**：
    - `#field(ptr, sym)`：`ptr` 为 `pointer_shape` 且 `sym` 为 `symbol_shape`；
    - `#deref(ptr)`：`ptr` 为 `pointer_shape`、非空，且目标槽 `is_live`（或为有效 `.rodata` 常量指针）；
    - `#evaluate(proto)`：`IntrinsicProto{spec}`（输入槽存在、宽度/Shape 匹配且无除零/移位 UB/越界）或非自递归、未超预算的 `AstProto{body}` 且 `body` 为 `is_pure`；
    - `#branch(cond, then_expr, else_expr)`：`cond` 为 `raw1_shape`、`then_expr`/`else_expr` 均为 `prototype_shape`，且可达分支体均 `is_pure`；
  - **恒非纯（`false`）**：
    - 帧/内存修改：`#allocate`、`#allocate_val`、`#touch`、`#bind`、`#drop`、`#write`、`#block`（在父帧分配匿名槽）；
    - 控制流：`#break`、`#resume`；
    - 协程生命周期/可 trap：`#new`、`#destroy`、`#coro_root_frame`；
    - 外部/未知：`#evaluate` 目标为 `FfiProto`、`FfiBindPtrProto`、未知 `proto_expr`、超预算或自递归。

### Phase 2 总原则：实参求值与运行期校验分离
任意原语改写必须同时满足两条，缺一不可：
1. **校验可折叠**：该原语隐含的全部运行期前置校验（参数 `Shape` 校验、非空校验、存活校验、无 UB/OOB）已在全部可达访问点**静态证明必过**；否则保留原语。
2. **求值可消除或可保序保留**：被丢弃或被替换的实参只有自身 `is_pure` 才可消除求值；非纯实参必须按原从左到右顺序保留求值，若在 Core AST 中无法保序（如 `#branch` 的 `then_expr` 与 `else_expr` 均非纯），则保留原语。

### 3 条具体重写规则
1. **常量 `#branch` 死分支剪枝**（以汇合后为 `FoldToThen` 为例，`FoldToElse` 对称）：
   - 前置校验：`cond` 已确认为 `raw1_shape`，`then_expr` 的 `prototype_shape` 校验由 `#evaluate(then_expr)` 接管；**只有静态确认 `shape_layout(else_expr) == prototype_shape` 时**，`else_expr` 的校验才可折叠；
   - 实参求值：
     - `is_pure(cond) && is_pure(else_expr)` → 重写为 `BuiltinExpr{Evaluate, {rewritten_then_expr}}`；
     - `else_expr` 非纯但 `is_pure(then_expr)`（或仅 `cond` 非纯）→ 按原顺序将非纯的 `cond` / `else_expr` 留在 `SequenceExpr` 前置项，末尾接 `BuiltinExpr{Evaluate, {rewritten_then_expr}}`；
     - `then_expr` 与 `else_expr` 均非纯 → 无法保序，保留 `#branch`。
2. **纯表达式常量落盘（直接调用 `Runtime::reify_ast_value`）**：
   - 仅当 `expr_summaries[expr].is_const()`（O(1)）且该节点自身 `is_pure == true`（排除原本就是 `ValueExpr` 的节点）时，直接调用 **`Runtime::reify_ast_value(*rt, val)`** 还原为 `ValueExpr(v)`（若 `reify_ast_value` 拒绝，如 `FieldMap` 含不可序列化内部指针，则跳过落盘保留原节点）。
3. **`#evaluate` / `#block` 目标常量化（防成环守卫）**：
   - 若 `#evaluate(target)` 或 `#block(target, ...)` 的 `target` 非字面 `ValueExpr`、满足 `is_pure(target)` 且终轮 `expr_summaries[target]` 为 `Runtime::Value(AstProto{body})`，**且 `body` 不在当前重写祖先栈上（严禁自递归替换造出 `shared_ptr` 环）**，则将 `target` 替换为 `ValueExpr(AstProtoVal{body})`。

---

## 8. 输出摘要 `expr_summaries`、与 Soufflé 的解耦边界及 `capabilities.opt` 集成

### 8.1 `ConstPropResult`

```cpp
struct ConstPropResult {
    Ast::ExprPtr root;
    bool changed = false;
    ConstPropStats stats;
    std::vector<Diagnostic> diagnostics;
    std::shared_ptr<Runtime::RuntimeContext> rt; // 归属全部 ShapeLayout* / SymbolPool / PrototypeArena
    // Key 严格为 Phase 2 重写后 `root` 中的 `const Ast::Expr*`（CoW 重建同步重映射；
    // analyze_only == true 时直接对应输入 `ast`）。
    std::unordered_map<const Ast::Expr*, AbstractValue> expr_summaries;
};
```

### 8.2 与 Soufflé 的解耦边界（Soufflé 留在 `LlvmBackend` 内部）
- **`opt/` 侧**：只产出分析器无关的 `rt` + `expr_summaries`，零 `analysis/` 依赖；
- **`analysis/` 侧（`StaticAnalysis.cpp`）**：按需接收可选的 `const ConstPropResult*`，通过 `Runtime::reify_shape` / `AstIndex::intern_shape` 将 `ShapeLayout*` 映射进 `AstIndex`，再在 `extract_facts` 时按 `expr_summaries` 注入 `pre_known_expr_shape` 及未替换非纯常量的 EDB 种子。

### 8.3 编译期脚本 `capabilities.opt` 与 `LlvmBackend` 内部只读摘要
1. **向编译期脚本暴露无状态 `Ast -> Ast` 优化原语（`capabilities.opt`，位于 `compiler/caps/CompilerCaps.cpp`）**：
   - `capabilities.opt.inline_small_protos({ ast, [options] }) -> { ast: Handle, changed: raw1 }`
   - `capabilities.opt.const_propagation({ ast, [options] }) -> { ast: Handle, changed: raw1 }`
2. **`LlvmBackend` 内部 emit 流程**：调用 `Analysis::analyze_ast` 前按需跑 1 遍只读 `Opt::const_propagation(ast, {.analyze_only = true})` 现算 `expr_summaries`，无需跨 `capabilities` 传递摘要句柄。

### 8.4 改动文件清单
- `compiler/opt/AstConstProp.h` / `compiler/opt/AstConstProp.cpp`：基于 `Runtime::RuntimeContext` + `Runtime::Value` 的部分求值器、`Static`/`Dynamic` 帧模型、单遍自递归预退化、全 6 类 Intrinsic 直接复用 `Runtime::eval_intrinsic`、`Diagnostic` + `TrapPolicy`、Phase 2 求值/校验分离零克隆 CoW 重写（`Runtime::reify_ast_value`）与 `expr_summaries` 重映射。
- `compiler/caps/CompilerCaps.cpp`：暴露 `capabilities.opt.inline_small_protos` 与 `capabilities.opt.const_propagation`。
- `compiler/backend/LlvmBackend.{h,cpp}` & `compiler/analysis/StaticAnalysis.{h,cpp}`（可选增强）：内部只读 `const_propagation` 产出 `expr_summaries` 喂给 Soufflé。
- `compiler/tests/test_ast_const_prop.cpp`：覆盖全部 20 个 Builtin、6 类 Intrinsic（含 `FieldMapInsert` / `InternShape`）、`Runtime::Value` / `SymbolicFrame` / `SymbolicSlot` / `ShapedValue` 汇合、`Static`/`Dynamic` 帧切换、求值与校验分离重写守卫、单遍自递归预退化、`#new` 独立根帧、`TrapPolicy`、`analyze_only` 与 `expr_summaries` 指针一致性。

### 8.5 验收标准
1. `scripts/check_arch.py` 通过（`compiler/opt/` 仅依赖 `{ast, runtime, utility}`）；
2. 全部 C++ 单测 + `eval(ast) == eval(opt(ast))` 解释器等价性回归 + Layer 1 LLVM AOT E2E 100% 通过；
3. `bench_loop` / `bench_calls` / `bench_mem_struct` 实测记录 `frame_has_bad_bind` 降幅、`static_frame` 比例与 Soufflé / AOT 耗时变化至 Issue #76。
