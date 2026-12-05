# RFC-004: Core AST 常量传播与死分支剪枝 Pass（`AstConstProp`）

- **状态**：Finalized（设计定稿，待实现）
- **日期**：2026-12-05
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0003-static-shape-rodata-and-embedded-bc.md`、`std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`、`std/design/rfcs/002-unified-frame-stack-and-return-protocol.md`
- **关联 Issue**：#76（主跟踪）、#82（LLVM -O2 常量传播）、#75（后续 1-CFA / 特化）、#85（`ScalarOps`/`PureOps`/`AotBridge` 三层重构）

---

## 1. 设计目标与严格边界

本 Pass（`Opt::const_propagation`）是一个纯 **`Core AST -> Core AST`** 的局部抽象解释与化简 Pass，与 `Opt::inline_small_protos` 组成 Soufflé 静态分析之前的**廉价内循环**：

```text
Core AST
  └─▶ [廉价内循环: inline_small_protos ↔ const_propagation]  (收敛即停，可由编译脚本编排)
        └─▶ LlvmBackend 内部：
              ├─▶ (可选) 1 遍只读 const_propagation 产出 expr_summaries
              ├─▶ Analysis::analyze_ast(ast, expr_summaries)  (Soufflé 0-CFA / static_frame 判定)
              └─▶ LLVM IR Emit + PureOps.bc + LLVM -O2
```

### 三条铁律
1. **严格只处理 Core 层且严格遵守 `check_arch.py` 分层（`opt -> {"ast", "utility"}`）**：仅依赖 `compiler/ast/Ast.h`、`compiler/utility/ScalarOps.h`（从 `PureOps.cpp` 下沉的无依赖纯标量计算核心）与 `compiler/utility/SymbolHash.h`；**零 Layer 1 语法特判、零魔术符号名、零 `analysis/`/`runtime/`/`AotBridge` 依赖**。
2. **分工明确，不造第二套指向分析、不做克隆膨胀**：
   - `AstConstProp` 只处理局部数据流与直接嵌套 `#block` 帧栈中可直接追踪的常量与已知 Shape；对共享 `const Expr*` 只做单调汇合、**绝不克隆节点**；
   - 小原型按调用点克隆分离交给 `inline_small_protos`，跨函数间接 `Prototype` 的全局单态性与逃逸分析交给 Soufflé（留在 `LlvmBackend` 内部）。
3. **Soundness-First（绝不破坏可观测语义）**：
   - 任何不确定路径、未知间接调用、跨帧逃逸或可能触发 trap 的操作一律保守退回或按第 6 节策略诊断；
   - 绝不丢弃可能产生副作用或 trap 的子表达式，绝不在 `ExprPtr` DAG 中制造循环引用。

### 可配置选项（`ConstPropOptions`）

所有复杂度与预算阈值均收口在 `ConstPropOptions`（对齐 `InlineOptions` 风格，禁止在实现中写死魔数）：

```cpp
enum class TrapPolicy : uint8_t {
    PreserveRuntimeTrap,   // 静默保留运行期 trap（用于严格等价性测试）
    WarnOnGuaranteedTrap,  // 默认：对必然路径（及高置信缺陷）输出 Warning，保留运行期 trap
    RejectUnconditional,   // 严格模式：必然执行路径（branch_depth == 0）直接静态报错拒绝编译
};

struct ConstPropOptions {
    bool enabled = true;
    bool analyze_only = false;         // 仅执行 Phase 1 产出 expr_summaries，跳过 Phase 2 AST 重写
    size_t max_struct_fields = 32;     // Shaped 字段级展开与 join(Const, Const) 的最大字段数
    size_t max_struct_depth = 3;       // Shaped 嵌套展开最大深度
    size_t max_eval_nodes = 64;        // #evaluate 抽象求值原型节点上限
    size_t max_loop_eval_nodes = 128;  // 自递归循环原型节点上限
    size_t max_fixpoint_iters = 8;     // 自递归入口不动点防御性迭代上限
    size_t max_opt_rounds = 4;         // inline_small_protos ↔ const_propagation 内循环上限
    TrapPolicy trap_policy = TrapPolicy::WarnOnGuaranteedTrap;
};
```

---

## 2. 统一抽象域：4 层 `AbstractValue` 结构格（零指针 / `ShapeVal` 特判）

### 2.1 `AbstractValue` 统一结构格

不另起平行的指针抽象通道，也不把 `KnownShape`、`PartialStruct` 或 `ShapeVal` 拆成特殊分支，全部统一收口到唯一的 `Shaped`：

```text
Top                                       (连 Shape 都未知)
 ▲
Shaped(shape, [lazy fields])              (布局 Shape 确定；对外统一按字段访问)
 ▲
Const(AstValue)  |  SymbolicAddr(...)     (编译期唯一常量 [不含 ShapeVal]，或编译期符号地址)
 ▲
Bottom                                    (不可达 / 未初始化 / #break 或 trap 后)
```

```cpp
class Shaped {
public:
    Ast::AstShape shape;

    explicit Shaped(Ast::AstShape shape_in) : shape(std::move(shape_in)) {}
    Shaped(Ast::AstShape shape_in, std::vector<AbstractValue> field_values); // 内部自动规范化

    // 统一对外访问接口：完全隐藏内部惰性展开，外部绝不判断 fields_.empty()
    size_t field_count() const noexcept { return shape.fields.size(); }

    AbstractValue field_at(size_t index) const {
        return index < fields_.size()
            ? fields_[index]
            : AbstractValue::shaped(shape.fields[index].shape);
    }

    std::optional<AbstractValue> field_by_name(std::string_view name) const {
        for (size_t index = 0; index < shape.fields.size(); ++index) {
            if (shape.fields[index].name == name) return field_at(index);
        }
        return std::nullopt;
    }

private:
    // 内部惰性存储（仅构造与 join 快路径可见）：
    // 不变量：fields_.empty() || fields_.size() == shape.fields.size()
    // 非空时 fields_[i] 严格按顺序一一对应 shape.fields[i]（即 FieldMap entries[i]）；
    // 为空时等价于每个字段 i 为 Shaped(shape.fields[i].shape)（零堆分配快路径）。
    std::vector<AbstractValue> fields_;

    friend AbstractValue join(
        const AbstractValue& left, const AbstractValue& right, const ConstPropOptions& opts);
};
```

**规范化不变量（内部格精度恒不低于外部格）**：
1. **自动收拢为 `Const`**：构造 `Shaped` 时若所有 `fields_[i]` 均为可落盘的 `Const(AstValue)`（不含 `SymbolicAddr`），规范化为 `Const(StructVal)`；
2. **自动退化为空 `fields_`**：若所有 `fields_[i]` 均已退化为无常量信息的 `Shaped(shape.fields[i].shape)`，内部执行 `fields_.clear()` 回归零分配形态（对外 `field_at(i)` 行为完全不变）；
3. **复杂度硬兜底**：若 `shape.fields.size() > opts.max_struct_fields` 或嵌套展开深度 `> opts.max_struct_depth`，构造时直接令 `fields_.clear()`，保证拷贝、`join` 与内存开销均有常数上界；
4. **有限格高与停机保证**：Core 的 `AstShape` 是有限无环树（递归类型只能经由 `Pointer`，其 `shape_ptr` 字段为叶子 `SymbolicAddr::ShapeAddr`）。单叶高度为 3，含 $k$ 个叶子的结构体乘积格高度严格有限（$\le 3k + 1$），不动点必然停机。

### 2.2 `PointerLayout` 与 `ShapeVal` 的彻底统一（Phase 1 零 `Const(ShapeVal)`）

按 `Evaluator.cpp:259–262`，`Ast::ShapeVal(sh)` 在运行时就是一个普通的只读 24B `PointerLayout{addr = shape_addr, shape_ptr = shape_meta, mutability = 0}`。因此在 Phase 1 抽象格中**不出现 `Const(ShapeVal)`**，所有 `ValueExpr(ShapeVal(sh))`、`#shape(x)`、`FieldMapPtrShape` 全部统一表示为 `Shaped(pointer_shape)`：

```cpp
// 任意只读 Pointer(Shape) 统一构造：
AbstractValue make_shape_pointer(Ast::AstShape target_shape) {
    return AbstractValue::shaped(pointer_shape, {
        SymbolicAddr::ShapeAddr(std::move(target_shape)), // [0] addr: raw8
        SymbolicAddr::ShapeAddr(shape_meta_shape),        // [1] shape_ptr: raw8
        AbstractValue::constant(raw1(0)),                 // [2] mutability: raw1
        AbstractValue::constant(Unit),                    // [3] __ptr_tag: unit
    });
}
```

`lang_builtin_shape_pointer`（`compiler/runtime/Shape.cpp:60–68`）的 4 个字段与 `field_at(0..3)` 一一对应，且严格满足 `shape_of(field_at(i)) == shape.fields[i].shape`：

| 索引 | `shape.fields[i].name` | 字段类型 | `field_at(i)` 取值 |
| :--- | :--- | :--- | :--- |
| `0` | `"addr"` | `raw8` | `SymbolicAddr`（`Frame(frame_id)` / `Slot(frame_id, slot_id)` / `ConstData(AstValue)` / `ShapeAddr(AstShape)`）或 `Shaped(raw8)` |
| `1` | `"shape_ptr"` | `raw8` | `SymbolicAddr::ShapeAddr(target_shape)` 或 `Shaped(raw8)`（开放帧指针为 `Shaped(raw8)`） |
| `2` | `"mutability"` | `raw1` | `Const(RawBytes{1B, 0/1})` 或 `Shaped(raw1)` |
| `3` | `"__ptr_tag"` | `unit` | `Const(Unit)`（0 字节 ZST tag） |

> **收益**：`join`、`#field`、`#deref`、`#allocate`、`EqBytes`、`FieldMapPtrShape` **全部零 `ShapeVal` 特判**；仅在 Phase 2 写回 Core AST 时，由 `try_reify_ast_value(val)` 统一把 `Shaped(pointer_shape)` 中满足 `field_at(0) == ShapeAddr(sh) && field_at(1) == ShapeAddr(shape_meta_shape) && field_at(2) == Const(raw1(0))` 的值还原为 `ValueExpr(ShapeVal(sh))`。

### 2.3 完整汇合规则 `join(left, right)`（含全部跨类组合）

去掉单位元 `Bottom` 和吸收元 `Top` 后，其余三类 `{Const, SymbolicAddr, Shaped}` 均具有唯一确定的 `shape_of(x)`（`SymbolicAddr` 的 `Shape` 恒为 `raw8`）。

**统一 4 步总规则**（覆盖全部同类与跨类组合，满足交换律、结合律与幂等律）：
1. **边界元素**：`Bottom ⊔ x = x`、`Top ⊔ x = Top`。
2. **异 Shape 直接升 `Top`**：若 `shape_of(left) != shape_of(right)` → `Top`。
3. **完全相等保持不变**：同为 `Const` 且 `ast_value_equal(v1, v2)` → `Const(v1)`；同为 `SymbolicAddr` 且地址相同 → `SymbolicAddr(a1)`。
4. **同 Shape 异值（同类与跨类统一处理）**：
   - **`Const(StructVal)` ⊔ `Const(StructVal)`**：若字段数 `<= opts.max_struct_fields`，逐索引 `i` 做 `join(Const(f1[i]), Const(f2[i]))` 构造 `Shaped` 并规范化；否则返回 `Shaped(shape)`。
   - **`Const(StructVal)` ⊔ `Shaped(s)`（跨类保留共同常量字段，不粗暴降级）**：若 `!s.fields_.empty()` 且字段数 `<= opts.max_struct_fields`，将 `Const(StructVal)` 视为全常量展开的 `Shaped`，逐索引 `i` 做 `join(Const(v.fields[i].value), s.field_at(i))` 并规范化；若 `s.fields_.empty()` 直接返回 `Shaped(s.shape)`。
   - **`Shaped(s1)` ⊔ `Shaped(s2)`**：若任一方 `fields_.empty()` 直接返回 `Shaped(s1.shape)`（O(1) 零分配快路径，与逐项 `join` 数学完全等价）；否则逐索引 `i` 做 `join(s1.field_at(i), s2.field_at(i))` 并规范化（注意：两个不同的 `make_shape_pointer(s1)` 与 `make_shape_pointer(s2)` 经此自动汇合为 `{ Shaped(raw8), ShapeAddr(shape_meta_shape), Const(raw1(0)), Const(Unit) }`，零特判！）。
   - **其余所有同 Shape 异值组合**：
     - `Const(raw8)` ⊔ `SymbolicAddr`（如空指针 `Const(raw8(0))` 与槽地址汇合）→ `Shaped(raw8)`；
     - `SymbolicAddr` ⊔ `Shaped(raw8)` / 不同 `SymbolicAddr` 互汇 → `Shaped(raw8)`；
     - `Const(leaf)` ⊔ `Const(leaf)` / `Const(leaf)` ⊔ `Shaped(leaf)` → `Shaped(shape_of(left))`。

### 2.4 活跃帧栈 `FrameStack`（无 tombstone）与控制流状态 `FlowState`

分析期维护值语义的活跃帧栈 `FrameStack`；每个 `FrameEnv` 用按单调递增 `slot_id` 索引的有序 `std::map<uint32_t, SlotState>` 存储活槽，**按真实语义在 `#drop` 时直接删除槽实体（零 tombstone）**：

```cpp
enum class FlowState : uint8_t {
    Normal,   // 存在可正常落入下一位置的路径
    Broke,    // 必然已执行 #break：当前块内后续不可达，在 #block 边界被拦截，父帧保持 Normal
    Trapped,  // 必然已命中 trap：当前块内后续不可达；若 break_acc == Bottom 则穿透 #block 向上传播至父帧
};

struct SlotState {
    enum class Status : uint8_t { Uninit, Live };      // 无 Dropped tombstone；#drop 直接从 slots map 中 erase
    Status status = Status::Uninit;
    std::optional<bool> mutability;                    // 三态：false(确定不可变) / true(确定可变) / nullopt(动态未知)
    AbstractValue value = AbstractValue::bottom();     // 槽位 Shape 直接由 shape_of(value) 唯一给出
    std::optional<std::string> bound_symbol;

    bool may_be_mutable() const noexcept { return !mutability.has_value() || *mutability; }
};

struct FrameEnv {
    uint32_t frame_id = 0;
    uint32_t next_slot_id = 0;                         // 单调递增，保证活槽 slot_id 稳定不偏移
    std::map<uint32_t, SlotState> slots;               // 按分配/偏移递增有序；闭合时顺序扫描 Live && bound_symbol
    std::unordered_map<std::string, uint32_t> symbol_to_slot;
    bool has_dynamic_layout = false;                   // 发生动态 #bind/#drop/#allocate 时置位
    FlowState flow = FlowState::Normal;
    AbstractValue break_acc = AbstractValue::bottom(); // 汇合当前 #block 内所有 #break(val) 的返回值
};

struct FrameStack {
    std::vector<FrameEnv> active_frames;               // 栈式活跃帧：back() 为当前帧，前面为所有活跃祖先帧
    uint32_t next_frame_id = 1;                        // 单调递增，保证每个 #block 实例拥有唯一 frame_id

    FrameEnv& current() { return active_frames.back(); }
    const FrameEnv& current() const { return active_frames.back(); }

    FrameEnv* find(uint32_t frame_id) {
        for (auto it = active_frames.rbegin(); it != active_frames.rend(); ++it) {
            if (it->frame_id == frame_id) return &*it;
        }
        return nullptr;
    }
};
```

> **删除 tombstone 的直接收益**：① 悬空指针 `#deref` 时 `slots.find(slot_id) == end()` 照样精确触发 `DerefDropped` 诊断；② 循环体内临时槽在回边前被 `#drop` 后直接从 `slots` 消失，回边 `slots` 集合自动与循环入口一致，入口不动点天然收敛、无需任何尾部裁剪特判。

**`#block` 退出时 `(flow, break_acc)` 的 5 种完备组合**（无需额外 `MayBreak` 态）：

| `#block` 结束时的 `(flow, break_acc)` | 语义 | `#block` 退出结果 |
| :--- | :--- | :--- |
| `(Normal, Bottom)` | 必然 fallthrough | `fallthrough_val`，父帧 `Normal` |
| `(Normal, 非 Bottom)` | 可能 `#break`，也可能 fallthrough | `join(break_acc, fallthrough_val)`，父帧 `Normal` |
| `(Broke, 非 Bottom)` | 必然 `#break`（无 fallthrough） | `break_acc`，父帧 `Normal` |
| `(Trapped, 非 Bottom)` | 未 `#break` 路径必然 trap，但此前有路径 `#break` | `break_acc`，父帧 `Normal` |
| `(Trapped, Bottom)` | 所有路径必然 trap | 父帧置 `Trapped`，返回 `Bottom` |

**利用 Core 语义不变量的降级原语**：
- **`weaken_mut_slots_keep_shape(frame)`**：Core 规定 `#write(ptr, val)` 必须满足 `val.shape == ptr.shape`，**`#write` 绝不能改变槽位 `Shape`**。因此遇到未知 `#write` 或只可能写入外部指针的调用时，仅将 `slot.may_be_mutable()`（`true` 或 `nullopt`）且 `shape_of(slot.value)` 已知的槽位降级为 `Shaped(shape_of(slot.value))`（保留 `Shape`、`symbol_to_slot` 与确定不可变槽）。
- **`clobber_frame_all(frame)`**：遇到裸 `#evaluate(unknown)` 或未知 `#drop` 时，置 `has_dynamic_layout = true`，所有槽位 `value` 降为 `Top` 并清空 `symbol_to_slot`。

---

## 3. Core AST 节点传输函数（3 种 `Expr`）与根帧 / 独立原型覆盖

1. **`ValueExpr(v)`**：
   - 若 `v` 为 `ShapeVal(sh)` → 返回 `make_shape_pointer(sh)`（统一为 `Shaped(pointer_shape)`）；
   - 否则 → 返回 `AbstractValue::constant(v)`。
   - **协程根帧与独立原型覆盖**：
     - 程序顶层主根帧以全新 `FrameStack{ { FrameEnv{frame_id=0} } }`、初始 **`branch_depth = 0`** 启动分析；
     - 对整份 AST 中所有未在调用点被直接求值的 `AstProtoVal(body)`（包括 `#new` 的协程体、挂在 `StructVal` 里的闭包函数体、未内联的大原型），Phase 1 额外以全新独立根帧 `FrameStack{ { FrameEnv{frame_id=0} } }`、初始 **`branch_depth = 1`**（视作条件可达上下文，避免 `RejectUnconditional` 误杀从未被 `#resume` 或调用的协程/函数）各跑一遍抽象解释；
     - 根帧内 `#break(val)` 与 `FlowState` 100% 复用普通 `#block` 规则；结束时因无父帧，不做父帧匿名槽物化与 `Trapped` 向上传播，记录完终轮重写决策与 `expr_summaries` 后直接收尾丢弃临时 `FrameStack`。
2. **`SequenceExpr(items)`**：
   - 若 `items.empty()`：原样保留（Phase 2 永不构造空 `SequenceExpr`），保守返回 `Top`；
   - 按序求值 `items[0 .. n-1]`：每求值完一项若 `cur_frame.flow != FlowState::Normal`，**立刻短路停止**求值后续项并返回 **`Bottom`**；
   - 全部项正常走完且 `cur_frame.flow == FlowState::Normal` 时，返回最后一项 `items.back()` 的 `AbstractValue`。
3. **`BuiltinExpr(kind, args)`**：
   - 严格从左到右按序求值 `args[0 .. k-1]`：任意实参 `args[i]` 求值后若 `cur_frame.flow != FlowState::Normal`（例如 `#write(ptr, #break(42))`、`#allocate_val(#break(1), F)`），**立刻短路停止**求值剩余实参且**不执行该 Builtin 本体**，直接返回 **`Bottom`**；
   - 全部实参正常求值完毕后再按第 4 节分派。

---

## 4. 全部 20 个 Core Builtin 的分析规则（严格对齐 `CORE_SPEC.md` 与 `Evaluator.cpp`）

> **`raw1` 布尔判定统一约定**：与 `Evaluator.cpp` 一致，所有 `raw1` 布尔参数（`#branch` 条件、`#allocate*`/`#block` 的 `is_mut`）均按 **`byte != 0` 为真、`byte == 0` 为假**解析（覆盖全部 `1..255` 非零字节）。

### 4.1 环境与协程游标（3 个）

| Builtin | 返回 `AbstractValue` |
| :--- | :--- |
| `#this` | `Shaped(pointer_shape, { SymbolicAddr::Frame(cur_frame_id), Shaped(raw8), Const(raw1(1)), Const(Unit) })` |
| `#caller` | `Shaped(handle_shape)`（唤醒当前协程的调用者句柄） |
| `#in` | `Shaped(pointer_shape)`（当前协程输入槽指针，内容未知） |

### 4.2 分配与槽状态机（5 个）

> **动态 `is_mut` 三态处理约定**：从 `mut_expr` 解析 `std::optional<bool> mut_opt`（`Const(raw1(0))` → `false`，`Const(raw1(b != 0))` → `true`，其他 `raw1` 动态值 → `std::nullopt`，对应 fatptr `field_at(2) = Shaped(raw1)`）。动态 `is_mut` **仍正常建槽并保留 `SymbolicAddr::Slot` 与目标 `Shape`**，仅在 `#write` / `weaken_mut_slots` / `#field` / fallthrough 闭合处按“可能可变”保守处理。

| Builtin | 分析规则 |
| :--- | :--- |
| `#allocate(shape_expr, mut_expr)` | 若 `shape_expr` 为 `Shaped(pointer_shape)` 且 `shape_expr.field_at(0) == SymbolicAddr::ShapeAddr(shape)`（且 `field_at(1) == ShapeAddr(shape_meta_shape)`）：分配 `slot_id = cur_frame.next_slot_id++`，写入 `cur_frame.slots[slot_id] = SlotState{Uninit, mut_opt, Shaped(shape)}`，返回 `Shaped(pointer_shape, { SymbolicAddr::Slot(cur_frame_id, slot_id), SymbolicAddr::ShapeAddr(shape), mut_field_val, Const(Unit) })`；否则置 `has_dynamic_layout = true`，返回 `Shaped(pointer_shape)`。 |
| `#allocate_val(val_expr, mut_expr)` | 若 `val_expr` 有已知 `shape`（`Const` 或 `Shaped`）：分配 `slot_id = cur_frame.next_slot_id++`，写入 `cur_frame.slots[slot_id] = SlotState{Live, mut_opt, val_expr}`，返回 `Shaped(pointer_shape, { SymbolicAddr::Slot(cur_frame_id, slot_id), SymbolicAddr::ShapeAddr(shape), mut_field_val, Const(Unit) })`；否则置 `has_dynamic_layout = true`，返回 `Shaped(pointer_shape)`。 |
| `#touch(ptr_expr)` | 若 `ptr_expr` 为 `Shaped(pointer_shape)` 且 `ptr_expr.field_at(0) == SymbolicAddr::Slot(cur_frame_id, slot_id)` 且槽存活：置 `status = Live`（不将 `value` 提升为 `Const`）；否则保守忽略。返回 `Const(Unit)`。 |
| `#bind(sym_expr, ptr_expr)` | 若 `sym_expr == Const(SymbolVal(name))` 且 `ptr_expr.field_at(0) == SymbolicAddr::Slot(target_fid, slot_id)`：<br>1. 若 `target_fid != cur_frame_id` 或槽不存在/已绑定，或 `name` 已在 `symbol_to_slot` → 绑定失败，不改帧状态，返回 `Const(raw1(0))`；<br>2. 否则建立 `symbol_to_slot[name] = slot_id` 与 `slots[slot_id].bound_symbol = name`，返回 `Const(raw1(1))`；<br>若 `sym_expr` 或 `ptr_expr` 动态未知 → 置 `has_dynamic_layout = true`（若 `sym_expr` 非常量则保守清空可能被覆盖的绑定映射），返回 `Shaped(raw1)`。 |
| `#drop(ptr_expr)` | 若 `ptr_expr.field_at(0) == SymbolicAddr::Slot(frame_id, slot_id)`：在 `frames.find(frame_id)` 中移除其 `symbol_to_slot` 映射并直接 **`slots.erase(slot_id)`**（零 tombstone）；若 `addr` 未知：对当前协程活跃链中所有可达帧执行 `clobber_frame_all`。返回 `Const(Unit)`。 |

### 4.3 原始内存读写（2 个）

| Builtin | 分析规则 |
| :--- | :--- |
| `#deref(ptr_expr)` | 若 `ptr_expr` 为 `Shaped(pointer_shape)`，统一通过 `addr = ptr_expr.field_at(0)` 与 `shape_ptr = ptr_expr.field_at(1)` 读取（零 `ShapeVal` 特判）：<br>1. `addr == SymbolicAddr::Slot(frame_id, slot_id)`：查 `frames.find(frame_id)->slots.find(slot_id)`：存活且 `status == Live` → 返回 `slot.value`；不存在（已 `#drop`）或 `status == Uninit` → 触发第 6 节必然 trap 逻辑；<br>2. `addr == SymbolicAddr::ConstData(v)` → 返回 `Const(v)`；<br>3. `shape_ptr == SymbolicAddr::ShapeAddr(shape)` → 返回 `Shaped(shape)`（对 `Pointer(Shape)` 自然返回 `Shaped(shape_meta_shape)`）；<br>4. 若 `addr == Const(raw8(0))`（明确空指针）→ 触发第 6 节必然 trap 逻辑；<br>5. 其他 → `Top`。 |
| `#write(ptr_expr, val_expr)` | 1. 若确定 `ptr_expr` 目标 `Shape` 与 `val_expr` 已知 `Shape` 冲突 → 触发第 6 节 `WriteShapeMismatch`；<br>2. 若 `ptr_expr.field_at(0) == SymbolicAddr::Slot(frame_id, slot_id)`：<br>　- 若槽不存在（已 `#drop`）→ 触发第 6 节必然 trap；<br>　- 若槽 `status == Uninit`：按 `CORE_SPEC.md` §3.2 **允许写入（即使 `mutability == false`）**，将 `status` 翻转为 `Live` 并更新 `value = val_expr`；<br>　- 若槽 `status == Live` 且 `mutability == false`（确定不可变）→ 触发第 6 节 `WriteToImmutable`；<br>　- 若槽 `status == Live` 且 `may_be_mutable()`（`true` 或 `nullopt`）：更新 `value = val_expr`（若 `val_expr == Top` 且原槽 `shape_of(slot.value)` 已知，降级保留为 `Shaped(old_shape)`）；<br>3. 否则（未知目标指针）：对当前帧及已通过可变指针暴露的祖先帧调用 `weaken_mut_slots_keep_shape`；<br>返回 `Const(Unit)`。 |

### 4.4 导航与反射（2 个）

| Builtin | 分析规则 |
| :--- | :--- |
| `#field(ptr_expr, sym_expr)` | 当 `sym_expr == Const(SymbolVal(name))` 且 `ptr_expr` 为 `Shaped(pointer_shape)`，读 `addr = ptr_expr.field_at(0)`、`shape_ptr = ptr_expr.field_at(1)`（零 `ShapeVal` 特判，因 `ShapeVal` 本身就是 `Shaped(pointer_shape)`）：<br>1. **`addr == SymbolicAddr::Frame(frame_id)`（任意开放帧查找，含 `#this` 与任意传入的开放帧指针）**：查 `frames.find(frame_id)->symbol_to_slot[name]`，命中 → 返回 `Shaped(pointer_shape, { SymbolicAddr::Slot(frame_id, slot_id), SymbolicAddr::ShapeAddr(shape_of(slot.value)), eff_mut, Const(Unit) })`；若 `!frame->has_dynamic_layout` 且确定不存在 → 返回空指针 `Shaped(pointer_shape, { Const(raw8(0)), Const(raw8(0)), Const(raw1(0)), Const(Unit) })`；<br>2. **`addr == SymbolicAddr::ShapeAddr(sh)`（只读 `Pointer(Shape)` 字段访问，如 `#field(#shape(x), size/align/fields)`）**：若 `name == "size"` / `"align"` 可直接通过 `ConstData(raw8(sh.size/sh.align))` 折叠；否则按规则 4 查 `shape_meta_shape.fields` 返回精确子字段布局；<br>3. **槽内值为确定不可变（`eff_mut == Const(raw1(0))`）的 `Const(StructVal)` 或 `Shaped`**：通过 `field_by_name(name)` 取得子值 `field_val`，若 `field_val` 为 `Const(c)` 则 `addr = SymbolicAddr::ConstData(c)`、`shape_ptr = SymbolicAddr::ShapeAddr(shape_of(c))`；<br>4. **`shape_ptr == SymbolicAddr::ShapeAddr(shape)`（已知目标布局）**：在 `shape.fields` 中查到索引 `i`，返回 `Shaped(pointer_shape, { Shaped(raw8), SymbolicAddr::ShapeAddr(shape.fields[i].shape), eff_mut, Const(Unit) })`；未命中返回空指针；<br>其他情况 → `Shaped(pointer_shape)`。 |
| `#shape(val_expr)` | 只要 `val_expr` 具有已知 `shape`（`Const` 或 `Shaped`）→ 返回 **`make_shape_pointer(shape)`**；否则 → **`Shaped(pointer_shape, { Shaped(raw8), SymbolicAddr::ShapeAddr(shape_meta_shape), Const(raw1(0)), Const(Unit) })`**。 |

### 4.5 控制流与协程切换（3 个）

| Builtin | 分析与重写规则 |
| :--- | :--- |
| `#branch(cond_expr, then_expr, else_expr)` | 1. `cond_expr == Const(RawBytes{1B, [b != 0]})`：仅分析 `then_expr`（`else_expr` 执行体不分析、保持 `Bottom`），终轮汇合重写决策 `FoldToThen`；<br>2. `cond_expr == Const(RawBytes{1B, [0]})`：仅分析 `else_expr`，终轮汇合重写决策 `FoldToElse`；<br>3. 否则：标记进入条件上下文（`branch_depth + 1`），记录进入前各活跃帧的 `pre_branch_next_slot_id`，克隆 `FrameStack` 分别分析 `then_expr` 与 `else_expr`：<br>　- **始终合并 `break_acc = join(then_frame.break_acc, else_frame.break_acc)`**；<br>　- 仅一侧为 `FlowState::Normal`：槽状态采用该侧 `FrameStack`（合并后 `break_acc` 已保留），返回该侧结果值；<br>　- 两侧均为 `Normal`（**支持新绑定槽按符号名匹配合并**）：<br>　　a. **分支前既有槽（`slot_id < pre_branch_next_slot_id`）**：两帧均存活则按 `slot_id` 逐项 `join`；仅单侧存活（另一侧被 `#drop`）则置 `has_dynamic_layout = true` 并从 `slots` 移除；<br>　　b. **分支内新分配槽（`slot_id >= pre_branch_next_slot_id`）**：若两帧均 `#bind` 了同名符号 `name`，则合并成一个新槽（`value = join(v1, v2)`、`mutability = join(m1, m2)`、`status = join(s1, s2)`）写入 `merged.symbol_to_slot[name]`（若两侧新绑定集合、顺序、Shape 与 `mutability` 完全一致，无需置 `has_dynamic_layout`）；仅单侧绑定的新符号或未对齐匿名槽则置 `has_dynamic_layout = true`、丢弃不匹配符号，并将返回值中指向此类新槽的 `SymbolicAddr::Slot` 退化为 `Shaped(raw8)`；<br>　- 两侧均非 `Normal`：任一侧为 `Broke` 则合为 `flow = Broke`，两侧均为 `Trapped` 则 `flow = Trapped`，返回 `Bottom`。 |
| `#break(val_expr)` | `cur_frame.break_acc = join(cur_frame.break_acc, val_expr)`，置 `cur_frame.flow = FlowState::Broke`，返回 `Bottom`。 |
| `#resume(coro_expr, val_expr)` | `CORE_SPEC.md` §3.2 保证 `#drop` 仅作用于当前协程活跃链、不可跨协程删除槽位，子协程最多通过可变指针 `#write` 修改调用者可变槽（不改 `Shape` 与布局）；且 `Evaluator::ResumeAwaiter::await_resume` 恒返回 `Unit`；因此仅需对活跃帧调用 **`weaken_mut_slots_keep_shape`**，返回 **`Const(Unit)`**。 |

### 4.6 求值、自递归不动点与协程生命周期（5 个）

| Builtin | 分析与重写规则 |
| :--- | :--- |
| `#evaluate(proto_expr)` | 1. `proto_expr == Const(IntrinsicVal(spec))` → 转第 5 节 Intrinsic 求值；<br>2. `proto_expr == Const(AstProtoVal(body))`：<br>　- **命中 `active_stack`（自递归回边，如 `while` / `loop_p`）**：将当前 `FrameStack` 汇入该 `body` 对应的 `backedge_stack = join(backedge_stack, cur_stack)`（因 `#drop` 直接 `erase`，循环内已清理的临时槽自动不在 `backedge_stack.slots` 中），标记 `saw_backedge = true`，置当前路径不继续向下落，返回 `Bottom`；<br>　- **首次进入 `body`**：若节点数在预算内（`opts.max_eval_nodes` / 自递归 `opts.max_loop_eval_nodes`），启动**入口不动点循环**（迭代上限 `opts.max_fixpoint_iters`）：<br>　　1. 令 `entry_stack = cur_stack`，`recording = false` 试探求值 `body`；<br>　　2. 若未触发回边：直接保留结果并在当前态记录重写；<br>　　3. 若触发回边：令 `next_entry = join(entry_stack, backedge_stack)`；若 `next_entry != entry_stack`，更新 `entry_stack = next_entry` 重跑（常规循环 2–3 轮必收敛；超上限则保守 `clobber_frame_all`）；<br>　　4. 收敛后用最终 `entry_stack` 以 `recording = true` 再跑一遍，**仅在终轮记录 Phase 2 重写决策**；<br>　- 注意：`body` 与调用方共享当前 `FrameEnv`，若 `body` 结束时 `cur_frame.flow != Normal`，该状态直接透传给外层；<br>　- 超大或超深：保守 `clobber_frame_all(cur_frame)` 返回 `Top`；<br>3. `proto_expr == Const(FfiExternVal{ret})` / `Const(FfiBindPtrVal{ret})` → `weaken_mut_slots_keep_shape`，返回 **`Shaped(ret)`**；<br>4. 未知 `proto_expr` → `clobber_frame_all(cur_frame)`，返回 `Top`。 |
| `#block(proto_expr, is_mut_expr, [sym_i, val_i, mut_i]...)` | 1. 先在父帧按序求值全部参数（任意参数非 `Normal` 即短路返回 `Bottom`）；<br>2. 若 `proto_expr == Const(AstProtoVal(body))` 且未递归超限：分配新 `child_frame_id` 压入 `FrameStack`，按序播种 `(sym_i, val_i, mut_i)`（所有参数一视同仁作为普通槽写入子帧，`mut_i` 复用三态 `std::optional<bool>`），在子帧运行抽象求值：<br>　- **穿透 trap 检查**：若子帧结束时 `child_frame.flow == FlowState::Trapped && child_frame.break_acc == Bottom`，弹出子帧并置 **`parent_frame.flow = FlowState::Trapped`**，直接返回 **`Bottom`**；<br>　- **确定性 fallthrough 闭合**（仅当 `child_frame.flow == FlowState::Normal`）：若 `!has_dynamic_layout`，且 `child_frame.slots`（有序 `std::map`）中所有 `status == Live && bound_symbol.has_value()` 的槽**均有已知 `shape_of(slot.value)` 且 `mutability.has_value()`**，则按 `slot_id` 递增顺序（对齐 RFC-002）算出闭合 `closed_shape` 并收集各槽 `value` 构造 `Shaped(closed_shape, field_values)`；否则 fallthrough 结果为 `Top`；<br>　- **拦截 `Broke` 合并结果**：综合 `res = join(child_frame.break_acc, fallthrough_val)`（`child_frame.flow == Broke` 在此被消费，父帧保持 `Normal`）；<br>　- 弹出子帧；父帧中被子帧写入/删除的槽位已通过 `FrameStack` 精确同步；<br>　- 若 `res` 有已知 `shape`，在父帧建匿名槽（`mutability` 复用 `is_mut_expr` 三态解析）并返回 `Shaped(pointer_shape, { SymbolicAddr::Slot(parent_frame_id, slot_id), SymbolicAddr::ShapeAddr(res_shape), is_mut_field_val, Const(Unit) })`；<br>3. 未知 `proto_expr` → 保守降级父帧并返回 `Shaped(pointer_shape)`。 |
| `#new(proto_expr, frame_bytes, scratch_bytes)` | 仅创建挂起态隔离协程，对当前 `FrameStack` **零副作用**，返回 `Shaped(handle_shape)`；`proto_expr` 内的 `AstProtoVal(body)` 由第 3 节独立根帧遍历处理（`branch_depth = 1`）。 |
| `#destroy(coro_expr)` | 销毁目标协程，对当前 `FrameStack` **零副作用**，返回 `Shaped(raw1)`（`1/0`）。 |
| `#coro_root_frame(coro_expr)` | 返回目标协程根帧指针 `Shaped(pointer_shape)`，对当前 `FrameStack` 无副作用。 |

---

## 5. 全部 6 类 Core Intrinsic 的求值规则与求值器来源

### 5.1 求值器分层来源（严格遵守 `check_arch.py`：`opt -> {"ast", "utility"}`）

LLVM Backend 目前将 Intrinsics 分为两路：纯标量运算与纯只读反射走 `PureOps.bc`（`lang_bc_*`），有状态 Arena/Symbol/Bytes 分配走 `AotBridge`（`lang_rt_*`）。常量传播位于 `compiler/opt/`，**严禁依赖 `compiler/runtime/`（含 `PureOps.h` 与 `AotBridge.h`）**：

- **5 类纯标量运算（`AstIntBinOp` / `IntUnary` / `FloatBinOp` / `CastOp` / `CmpOp`）**：将 `PureOps.cpp` 中零外部依赖的纯标量计算核心（仅依赖 `<cstdint>`/`<cstring>`）下沉为 **`compiler/utility/ScalarOps.h`**，供 **`opt/AstConstProp`** 与 **`runtime/PureOps.cpp`**（解释器 + Embedded `.bc`）共同复用，保证单一真相源且 100% 通过 `check_arch.py`（见 #85）。
- **其余 `AstRuntimeOp`（`Symbol*`、`Bytes*`、`FieldMapPtrShape` 等）**：在 `AstConstProp` 中直接操作纯 `AstValue`（`SymbolVal::name`、`RawBytes::bytes`、`AstShape`），无需 `SymbolPool` / `ShapeArena` / `AotBridge`。

### 5.2 求值规则

Core Intrinsic 通过 `#evaluate(IntrinsicVal(spec))` 读取当前帧约定符号槽（如 `lhs`/`rhs`/`src`）：

1. **`AstIntBinOp`（13 种） / `AstIntUnaryOp`（`BitNot`） / `AstFloatBinOp`（4 种） / `AstCastOp`（9 种）**：
   - 返回类型 `ret_shape`（`raw1/2/4/8`）由 `spec` 静态唯一确定；
   - 操作数全为匹配宽度的 `Const(RawBytes)`：
     - 若命中 `ScalarOps` 的 C++ UB 防护边界（除数为 0、`SDiv` 的 `INT_MIN / -1`、移位量 `>= width`；注：`SRem` 的 `INT_MIN % -1` 在 `PureOps.cpp:39` 返回 `0` 不 trap）→ **保守不折叠**，返回 `Shaped(ret_shape)`（保留运行期行为，不将 C++ UB 防护当成语言级静态拒绝，按需发 `Warning`）；
     - 否则直接调 `Utility::ScalarOps` 返回 `Const(RawBytes)`；
   - 其他情况 → 返回 **`Shaped(ret_shape)`**。
2. **`AstCmpOp`（8 种：`EqBytes`、`SLt`、`ULt`、`SLe`、`ULe`、`FEq`、`FLt`、`FLe`）**：
   - 返回类型恒为 `raw1_shape`；
   - **`EqBytes`**：严格按 `Evaluator.cpp:37` `read_slot_bytes` 校验宽度匹配后折叠：
     - `op.width == 24` 且两侧均为 `Shaped(pointer_shape)` 且 `field_at(0) == SymbolicAddr::ShapeAddr(s1/s2)` 且 `field_at(1) == ShapeAddr(shape_meta_shape)` 且 `field_at(2) == Const(raw1(0))` → 比较规范 `AstShape` 结构相等，返回 `Const(RawBytes{1B, 0/1})`；
     - `op.width == 8` 且两侧均为 `Const(SymbolVal)` → 比较字符串相等，返回 `Const(RawBytes{1B, 0/1})`；
     - 两侧均为 `Const(RawBytes)` 且 `bytes.size() == op.width` → 按字节比较，返回 `Const(RawBytes{1B, 0/1})`；
     - 宽度不匹配时保守不折叠（留给运行期 `read_slot_bytes` 报错）；
   - 其余数值比较操作数全 `Const` 时调 `Utility::ScalarOps` 折叠；否则返回 `Shaped(raw1_shape)`。
3. **`AstRuntimeOp`（15 种）**：
   - **`FieldMapPtrShape`**：若入参 `ptr` 为 `Shaped(pointer_shape)` 且 `ptr.field_at(1) == SymbolicAddr::ShapeAddr(shape)`，直接返回 **`make_shape_pointer(shape)`**；否则返回 **`Shaped(pointer_shape, { Shaped(raw8), SymbolicAddr::ShapeAddr(shape_meta_shape), Const(raw1(0)), Const(Unit) })`**；
   - **纯 `AstValue` 可折叠类**（`SymbolByteLen` / `SymbolByteAt` / `SymbolToBytes` / `SymbolInternBytes`、`BytesAt` / `BytesSlice` / `BytesConcat`、`FieldMapEmpty` / `IsEmpty` / `Count` / `Get` / `At`）：输入全 `Const` 且不越界时直接在 `AstValue` 上编译期求值（确定越界触发第 6 节必然 trap 逻辑），否则返回对应固定 `Shaped(ret_shape)`；
   - **Arena 构造类**（`FieldMapInsert` → `Shaped(field_map_shape)`、`InternShape` → `Shaped(pointer_shape, { Shaped(raw8), SymbolicAddr::ShapeAddr(shape_meta_shape), Const(raw1(0)), Const(Unit) })`）：首期保守返回固定输出 `Shaped`。

---

## 6. 静态非法操作诊断（`Diagnostic`）、Trap 策略与不可达收敛

Core 中大量合法程序会在条件分支内故意放置 trap（例如 `ok if $.cond else #deref(#field(#this, __assertion_failed__))` 作为断言失败路径），因此不能对任意静态检测到的非法操作一刀切静态拒绝。按**可达确定性**（是否位于动态 `#branch` 内部，`branch_depth == 0` vs `> 0`）分级处理：

### 6.1 诊断数据结构 `Diagnostic`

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
    const Ast::Expr* expr = nullptr; // 触发诊断的 AST 节点（供日志/报错定位）
    std::string message;
};
```

### 6.2 分级诊断策略（`TrapPolicy`）
- **必然执行路径（`branch_depth == 0`）**：在 `WarnOnGuaranteedTrap` 下写入 `ConstPropResult::diagnostics`（`Severity::Warning`），在 `RejectUnconditional` 下直接以 `Severity::Error` 拒绝编译；
- **条件分支内（`branch_depth > 0`，含独立分析的 `#new` 协程体与未直接求值的闭包体）**：**绝不静态拒绝**（避免误杀 `assert` 惯用法与未调用函数）；仅对高置信代码缺陷（`DivByZero`、`WriteToImmutable`、`WriteShapeMismatch`）发 `Warning`，对 `#deref` 缺字段等断言惯用法保持静默；
- **仅在终轮（`recording == true`）记录诊断**，避免自递归试探轮次产生重复告警。

### 6.3 不可达收敛优化红利（`FlowState::Trapped`）
- 无论采用哪种 `TrapPolicy`，只要某表达式在当前路径被静态证明必然 trap：
  1. **Phase 1**：置 `cur_frame.flow = FlowState::Trapped` 并返回 `Bottom`（且在 `#block` 边界若 `break_acc == Bottom` 则继续向上穿透至父帧）；
  2. **Phase 2**：**原样保留该 trap 表达式**（不删除，确保运行期真走到时照常 trap）。
- **收益**：在 `ok if $.cond else <必然 trap>` 的汇合点，`Const(ok) ⊔ Bottom == Const(ok)`，断言失败分支不会污染主路径的常量与 `Shape` 传播。

---

## 7. Phase 2 单遍不可变重写规则与安全守卫（零克隆、单调汇合）

Phase 1 仅在最终收敛态写入重写决策表，且对共享 `const Expr*` 的所有访问点采用**单调格汇合**（`Unvisited < FoldToThen | FoldToElse < KeepOriginal`；`expr_summaries[expr]` 同样跨全部访问点 `join`），**绝不克隆节点、绝不后写覆盖前写**。Phase 2 做一遍 CoW AST 重建，严格限制为 **3 条规则**：

1. **常量 `#branch` 死分支剪枝（严格保实参求值顺序与副作用）**：
   - 按 `Evaluator.cpp:768–778`，`#branch(cond, then_expr, else_expr)` 在进入分支前会先从左到右求值全部 3 个实参并校验 `then_expr`/`else_expr` 为 `prototype_shape`。
   - 命中汇合后仍为 `FoldToThen`（`FoldToElse` 对称）：
     - 若 `is_pure(cond)` 且 `is_pure(else_expr)` 且已知 `shape_of(else_expr) == prototype_shape`（字面 `AstProtoVal` 天然满足）→ 直接重写为 `BuiltinExpr{Evaluate, {rewritten_then_expr}}`；
     - 否则：按原顺序将非纯或未确认类型的 `cond` / `else_expr` 保留在 `SequenceExpr` 前置项中求值，末尾接 `BuiltinExpr{Evaluate, {rewritten_then_expr}}`（绝不吞掉实参副作用或类型检查，且永不生成空 `SequenceExpr`）。
2. **纯表达式常量替换（统一 `try_reify_ast_value` 还原 `ShapeVal`）**：
   - 定义 `try_reify_ast_value(val)`：
     - `Const(v)` → `v`；
     - `Shaped(pointer_shape)` 且 `field_at(0) == SymbolicAddr::ShapeAddr(sh)`、`field_at(1) == ShapeAddr(shape_meta_shape)`、`field_at(2) == Const(raw1(0))` → `AstValue(ShapeVal{sh})`；
     - 其余 → `std::nullopt`。
   - 仅当 `is_pure(expr)` 为真且 `try_reify_ast_value(expr_summaries[expr])` 返回 `v`（排除原本就是 `ValueExpr` 的节点）时，替换为 `ValueExpr(v)`。
   - **`is_pure(expr)` 保守判定**：`ValueExpr` 恒纯；`SequenceExpr` 全项纯则纯；`BuiltinExpr` 仅 `This` / `Caller` / `In` / `Shape` / `Field` / 静态确认非空可读的 `Deref` / 无 trap 的纯 `IntrinsicVal` 求值为纯；其余全部视为非纯。
3. **`#evaluate` / `#block` 目标常量化（防成环守卫）**：
   - 若 `#evaluate(target)` 或 `#block(target, ...)` 的 `target` 非字面 `ValueExpr`、`is_pure(target)` 且终轮 `expr_summaries[target]` 为 `Const(AstProtoVal(body))`，**且 `body` 不在当前重写祖先栈上（严禁自递归替换造出 `shared_ptr` 环）**，则将 `target` 替换为 `ValueExpr(AstProtoVal(body))`。

---

## 8. 输出摘要 `expr_summaries`、与 Soufflé 的解耦边界及 `capabilities.opt` 集成

### 8.1 `ConstPropResult` 与 `expr_summaries` 覆盖范围

```cpp
struct ConstPropResult {
    Ast::ExprPtr root;
    bool changed = false;
    ConstPropStats stats;
    std::vector<Diagnostic> diagnostics;
    // Key 严格为 Phase 2 重写后 `root` 中的 `const Ast::Expr*`（CoW 重建时同步重映射；
    // analyze_only == true 时直接对应输入 `ast` 中的 `const Ast::Expr*`）。
    // Value 为该节点在终轮所有可达访问点经统一 join 汇合后的 AbstractValue。
    std::unordered_map<const Ast::Expr*, AbstractValue> expr_summaries;
};
```

- **`expr_summaries` 包含的内容**：所有按 `const Expr*` 归属的值级与形状级最终结论——包括非量表达式的 `Shaped`（含 `#block` 闭合 `Shape` 与 fatptr 字段信息），以及因 `!is_pure` 或防成环守卫未能替换成 `ValueExpr` 的 `Const(SymbolVal / RawBytes{1B} / AstProtoVal)` 与 `make_shape_pointer(sh)`。
- **不包含的内部临时态**：`FrameStack` 帧栈快照、自递归试探轮次中间态、已执行完毕的 `#branch` 重写决策（已直接体现在 `root` 中）。

### 8.2 与 Soufflé 的解耦边界（Soufflé 留在 `LlvmBackend` 内部）

`compiler/opt/` **严禁**直接构造或导出 Soufflé 的 `ExtractedFacts`（`ExprId`/`ShapeId`/`ValueId` 稠密整数关系），避免 `opt/` 反向耦合 `analysis/` 与 `static_analysis.dl` 内部关系名；Soufflé 继续留在 `LlvmBackend` 内部（维持 `-DLANG_ENABLE_LLVM=OFF` 时零 Soufflé 依赖）：

- **`opt/` 侧**：只产出分析器无关的 `expr_summaries`（纯 `const Ast::Expr* -> AbstractValue`）；
- **`analysis/` 侧（`StaticAnalysis.cpp`）**：按需接收可选的 `const ExprSummaryMap*` 参数，在 `extract_facts` 时自行转译为 Soufflé EDB 种子：
  - `shape_of(summary)` 已知 → 注入 `pre_known_expr_shape(expr_id, shape_id)`（覆盖 `#block` 闭合 `Shape` 与流敏感 `Shaped`）；
  - 未替换的非纯 `try_reify_ast_value(summary)`（`SymbolVal` / `ShapeVal` / `RawBytes{1B}` / `AstProtoVal`）→ 补充对应常量值 EDB 种子。
- 实施分两步：先验证纯 `Core AST -> Core AST` 重写收益，再对比开启 `expr_summaries` EDB 种子前后的 `static_frame` 率与 Soufflé 耗时。

### 8.3 编译期脚本 `capabilities.opt` 与 `LlvmBackend` 内部只读摘要

1. **向编译期脚本暴露无状态 `Ast -> Ast` 优化原语（`capabilities.opt`）**：
   - `capabilities.opt.inline_small_protos({ ast, [options] }) -> { ast: Handle, changed: raw1 }`
   - `capabilities.opt.const_propagation({ ast, [options] }) -> { ast: Handle, changed: raw1 }`
   - 编译期脚本（`build.lang` / `build_llvm.lang` / 测试脚本）可直接用普通 `while` 编排 `inline_small_protos ↔ const_propagation` 内循环，随时穿插 `capabilities.ast.to_text({ ast })` 调试中间 Core AST；`run.lang` 一次性短脚本默认跳过；同时可做毫秒级 `eval(ast) == eval(opt(ast))` 语义等价性 Oracle 校验（`scripts/check_arch.py` 允许单向 `eval -> opt`）。
2. **`LlvmBackend` 内部 emit 流程（无需跨 `capabilities` 传递 `expr_summaries`）**：
   - `LlvmBackend::emit_*` 接收已经由编译脚本优化过的 `ast`（或保留默认内置循环作为兜底）；
   - 当启用 Soufflé EDB 种子时，在 `LlvmBackend` 内部调用 `Analysis::analyze_ast` 前直接跑 **1 遍只读分析** `Opt::const_propagation(ast, {.analyze_only = true})`（跳过 Phase 2 AST 重写，耗时 < 10 ms），现算 `expr_summaries` 并传给 `Analysis::analyze_ast(ast, &expr_summaries)`，彻底免去跨 `capabilities` 边界新增摘要 `Handle` 类型的复杂度。

### 8.4 预计改动文件（~650–750 LOC）
- `compiler/utility/ScalarOps.h`：从 `compiler/runtime/PureOps.cpp` 下沉纯标量运算核心（零外部依赖，同时供 `opt/` 与 `runtime/PureOps.cpp` 共用）。
- `compiler/opt/AstConstProp.h` / `compiler/opt/AstConstProp.cpp`：统一 4 层 `AbstractValue`（`Shaped` 封装 `field_at`/`field_by_name`、`SymbolicAddr` 含 `ShapeAddr`，Phase 1 零 `Const(ShapeVal)`）、`ConstPropOptions`（含 `analyze_only`）、无 tombstone `FrameStack` + `FlowState` + `break_acc`、三态 `SlotState::mutability`、动态 `#branch` 按符号名匹配合并、独立根帧覆盖（含 `#new` 协程体与闭包体）、自递归入口不动点、`Diagnostic` + `TrapPolicy`、Phase 2 零克隆单调汇合 CoW 重写与 `expr_summaries` 重映射。
- `compiler/eval/CompilerCaps.cpp`：暴露无状态 `capabilities.opt.inline_small_protos` 与 `capabilities.opt.const_propagation`（同步在 `scripts/check_arch.py` 允许 `eval -> opt`）。
- `compiler/backend/LlvmBackend.h` / `compiler/backend/LlvmBackend.cpp`：在 `emit_*` 内部支持只读 `const_propagation` 产出 `expr_summaries` 喂给 `Analysis::analyze_ast`。
- `compiler/analysis/StaticAnalysis.{h,cpp}` & `static_analysis.dl`（Phase 2 可选增强）：消费可选 `expr_summaries` 注入 EDB 种子。
- `compiler/tests/test_ast_const_prop.cpp`：覆盖全部 20 个 Builtin、6 类 Intrinsic、动态 `is_mut`（含 fallthrough 闭合退化）、统一 `make_shape_pointer` 与 `try_reify_ast_value`、非零 `raw1` 布尔判定、`#branch` 新绑定槽按符号名合并与非纯被丢弃实参守卫、跨帧开放帧指针传播、全部同类与跨类 `join`、实参内 `#break`/trap 短路、`FlowState::Trapped` 穿透 `#block`、有界 `while` 循环与循环内 `#drop` 临时槽不动点收敛、自递归 `AstProtoVal` 不成环、`#new` 协程体独立剪枝（`branch_depth = 1`）、`#write` 写 `Uninit` 槽翻转 `Live`、`TrapPolicy` 告警与拒绝策略、`analyze_only` 只读模式及 `expr_summaries` 指针一致性。

### 8.5 验收标准
1. `scripts/check_arch.py` 通过（`compiler/opt/` 仅依赖 `ast/` 与 `utility/`，零 `runtime/` 与 `analysis/` 依赖）；
2. 全部 C++ 单测 + `eval(ast) == eval(opt(ast))` 解释器等价性回归 + Layer 1 LLVM AOT E2E 100% 通过；
3. `bench_loop` / `bench_calls` / `bench_mem_struct` 实测记录 `frame_has_bad_bind` 降幅、`static_frame` 比例与 Soufflé / AOT 耗时变化至 Issue #76。
