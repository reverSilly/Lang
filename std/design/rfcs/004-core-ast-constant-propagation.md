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
              ├─▶ (可选) 1 遍只读 const_propagation 产出 expr_summaries + shapes + symbols
              ├─▶ Analysis::analyze_ast(ast, expr_summaries)  (Soufflé 0-CFA / static_frame 判定)
              └─▶ LLVM IR Emit + PureOps.bc + LLVM -O2
```

### 三条铁律
1. **严格只处理 Core 层且严格遵守 `check_arch.py` 分层（`opt -> {"ast", "utility"}`）**：直接复用 `compiler/ast/Ast.h`、`compiler/ast/AstInterner.h`（`Ast::ShapeInterner`）、`compiler/utility/SymbolPool.h`（`Utility::SymbolPool` / `SymbolId`）与 `compiler/utility/ScalarOps.h`（从 `PureOps.cpp` 下沉的纯标量计算核心）；**零 Layer 1 语法特判、零魔术符号名、零 `analysis/`/`runtime/`/`AotBridge` 依赖**。
2. **分工明确，不造第二套指向分析、不做克隆膨胀**：
   - `AstConstProp` 只处理局部数据流与直接嵌套 `#block` 帧栈中可直接追踪的常量与已知 `Shape`；对共享 `const Expr*` 只做单调汇合、**绝不克隆节点**；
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

## 2. 独立抽象值系统：复用现有基础设施 + 3 层 `AbstractValue`

Phase 1 内部**完全与语法层 `Ast::AstValue` 脱钩**（仅在 Pass 入口 `ValueExpr` 提升与 Phase 2 出口 `try_reify_ast_value` 落盘做边界转换），直接对齐 Core 的 `(Shape, data)` 内存模型与现有编译期工具：

### 2.1 直接复用的现有组件（零新造轮子）
1. **`Ast::ShapeInterner`（`compiler/ast/AstInterner.h`）**：
   - 直接复用 `int32_t ShapeId`（1-based，`SH_UNIT = 1 .. SH_HANDLE = 9`），避免重复造 `ShapeInterner`；
   - `ShapeArena` 多出的 3 个反射布局（`field_map_shape`、`shape_meta`、`field_entry_shape`）在 Pass 启动时通过 `shapes.intern(...)` 缓存为对应 `ShapeId`（后续将 `ShapeInterner` 9 个内置与 `ShapeArena` 12 个内置对齐后可无缝替换）。
2. **`Utility::SymbolPool` & `Utility::SymbolId`（`compiler/utility/SymbolPool.h`）**：
   - Core 中 `SH_SYMBOL = { __raw: raw8, __sym_tag: unit }`，其 `__raw` 本身就是确定性 64 位内容哈希 `Utility::hash_symbol(name)`；
   - `Symbol` 直接以 `Shaped(SH_SYMBOL, { Bytes(8B hash), Unit })` 表示，不再设单独的 `Symbol` 变体；仅在 `Symbol*` 反射和 Phase 2 还原 `SymbolVal` 时走冷路径 `symbols.name(sym_id)`；
   - `FrameEnv::field_map` 直接以 `Utility::SymbolId` 为键，对齐 `Runtime::FieldMapInline`。
3. **`Ast::AstProtoVal` / `IntrinsicVal` / `FfiExternVal` / `FfiBindPtrVal`（`compiler/ast/Ast.h`）**：直接复用，不重复定义原型结构。

### 2.2 `AbstractValue` 3 层结构格（`Bottom` / `Shaped` / `Top`）

在 Core 中，`ShapeLayout::is_leaf()` 的定义是 `fields.is_empty()`，即**任意 `{ size, align, fields = {} }` 的原始字节块（`RawBytes`）**都是平权叶子（`unit`/`raw1`/`raw2`/`raw4`/`raw8` 只是预置的 5 个常见宽度，`raw8` 无任何特殊叶子地位）；所有 `!is_leaf()` 的内置与用户复合类型（`SH_SYMBOL`、`SH_PROTOTYPE`、`SH_POINTER`、`SH_HANDLE`、`shape_meta`、`field_map_shape`、`StructVal`）全部统一为 `Shaped`：

```text
Top                                          (连 Shape 都未知)
 ▲
Shaped(shape_id, is_const, payload)          (Shape 确定；payload 覆盖未知 / 叶子字节 / 内存符号地址 / 原型值 / 结构体字段)
 ▲
Bottom                                       (不可达 / 未初始化 / #break 或发散后)
```

```cpp
struct AbstractValue;

// 纯粹的编译期内存符号地址（仅出现在 SH_POINTER.addr / shape_ptr 与 FieldMap.entries_ptr）：
// - Frame:      开放帧基址（base_ptr）
// - Slot:       帧内槽或槽内嵌套字段的相对坐标（对应 base_ptr + slot_offset + field_offset），
//               随 FrameStack 值拷贝自然有效，#deref 时实时读取，零脏快照、零裸指针悬空
// - Shape:      驻留 ShapeLayout 地址
// - ShapeField: 只读 .rodata ShapeLayout 的 size(0) / align(1) / fields(2) 字段地址
struct SymbolicAddress {
    struct Frame      { uint32_t frame_id; };
    struct Slot       { uint32_t frame_id; uint32_t slot_id; std::vector<uint32_t> field_path; };
    struct Shape      { int32_t shape_id; };
    struct ShapeField { int32_t shape_id; uint8_t field_index; };

    std::variant<Frame, Slot, Shape, ShapeField> data;
};

// 可执行原型值（直接复用 Ast.h 的 4 种 *ProtoVal，不混入内存地址）：
using PrototypeValue = std::variant<
    Ast::AstProtoVal,
    Ast::IntrinsicVal,
    Ast::FfiExternVal,
    Ast::FfiBindPtrVal>;

struct Shaped {
    int32_t shape_id = 0;   // Ast::ShapeInterner ID
    bool is_const = false;  // O(1) 缓存：能否经 try_reify_ast_value 落盘为 AstValue

    // 5 种 payload 直接对应 Core (Shape, data) 模型：
    // - monostate:       仅知 Shape，内容未知（零堆分配快路径；SH_UNIT 因 0B 唯一值自动 is_const = true）
    // - Bytes:           is_leaf() 的具体字节（任意 width/align，涵盖 raw1/2/4/8、字符串、Symbol.__raw 哈希）
    // - SymbolicAddress: 内存符号地址（Frame / Slot / Shape / ShapeField）
    // - PrototypeValue:  SH_PROTOTYPE 专用（零 Fields 堆分配；field_at(0) 退化为 monostate(SH_RAW8)）
    // - Fields:          !is_leaf() 复合结构体按字段顺序展开（SH_SYMBOL/SH_POINTER/FieldMap/用户 Struct 全统一在此）
    std::variant<
        std::monostate,
        std::vector<uint8_t>,
        SymbolicAddress,
        PrototypeValue,
        std::vector<AbstractValue>
    > payload;

    // 统一字段访问（完全隐藏 monostate / PrototypeValue 惰性快路径）
    AbstractValue field_at(size_t index, const Ast::ShapeInterner& shapes) const;
};

struct AbstractValue {
    struct Bottom {};
    struct Top {};
    std::variant<Bottom, Shaped, Top> data;

    bool is_const() const noexcept;
    std::optional<int32_t> shape_id() const noexcept;
};
```

**`is_const` 缓存规则（O(1) 判定是否可落盘为 `AstValue`）**：
1. `shape_id == SH_UNIT`（0 字节 ZST，唯一居民）→ `is_const = true`；
2. `payload` 为 `Bytes`（任意宽度具体字节）或 `PrototypeValue`（`SH_PROTOTYPE`）→ `is_const = true`；
3. `payload` 为 `SymbolicAddress` → `is_const = false`（防止裸 8B 地址被误落盘为 `RawBytes`）；
4. `shape_id == SH_POINTER` 且 `field_at(0) == SymbolicAddress::Shape(sh) && field_at(1) == SymbolicAddress::Shape(shape_meta) && field_at(2) == Bytes{0}` → `is_const = true`（Phase 2 落盘为 `ShapeVal`）；
5. 其余 `Fields` 结构体：全部子字段 `is_const == true` 时 `is_const = true`（Phase 2 递归落盘为 `StructVal`）；
6. 其余（非 `SH_UNIT` 的 `monostate`、`SH_HANDLE`、含帧/槽地址的指针或结构体）→ `is_const = false`。

**规范化与复杂度硬兜底**：
- 构造 `Fields` 时若所有子字段均退化为 `monostate`（且非 `SH_UNIT`），自动塌缩回 `monostate`（零堆分配）；
- 若结构体字段数 `> opts.max_struct_fields` 或嵌套深度 `> opts.max_struct_depth`，直接塌缩为 `monostate`。

### 2.3 `PointerLayout` 与 `ShapeVal` 的统一表示

按 `Evaluator.cpp:259–262` 与 `Shape.cpp:60–68`，`ShapeVal(sh)` 在运行时就是普通的只读 24B `PointerLayout`：

```cpp
AbstractValue make_shape_pointer(int32_t target_shape_id, int32_t shape_meta_id) {
    return AbstractValue::shaped(Ast::SH_POINTER, /*is_const=*/true, std::vector<AbstractValue>{
        AbstractValue::symbolic_addr(Ast::SH_RAW8, SymbolicAddress::Shape{target_shape_id}), // [0] addr: raw8
        AbstractValue::symbolic_addr(Ast::SH_RAW8, SymbolicAddress::Shape{shape_meta_id}),   // [1] shape_ptr: raw8
        AbstractValue::raw1(0),                                                              // [2] mutability: raw1
        AbstractValue::unit(),                                                               // [3] __ptr_tag: unit
    });
}
```

### 2.4 极简汇合规则 `join(left, right)`

因全部复合类型与叶子均统一在 `Shaped` 下，`join` 仅 3 条规则（满足交换律、结合律、幂等律）：

1. **边界元素**：`Bottom ⊔ x = x`、`Top ⊔ x = Top`。
2. **异 `shape_id` 升 `Top`**：`left.shape_id != right.shape_id` → `Top`（O(1) 整数比较）。
3. **同 `shape_id` 按 `payload` 汇合**：
   - 任一方为 `monostate` → `Shaped{ shape_id, shape_id == SH_UNIT, std::monostate{} }`（O(1) 零分配快路径）；
   - 同为 `Bytes`、`SymbolicAddress` 或 `PrototypeValue` 且相等 → 保持；
   - 同为 `Fields` → 逐索引 `i` 做 `join(f1[i], f2[i])` 并规范化（两个不同 `make_shape_pointer` 自动汇合为 `{ monostate(SH_RAW8), Shape(shape_meta), raw1(0), unit }`）；
   - 其余异值或跨 `payload` 组合（如空指针 `Bytes(8B 0)` ⊔ `SymbolicAddress::Slot`）→ `Shaped{ shape_id, false, std::monostate{} }`。

### 2.5 镜像 `Runtime::FrameDesc` / `DynamicFrame` 的帧模型（`Static` vs `Dynamic`）与 `FlowState`

直接镜像 `compiler/runtime/FieldMap.h` 与 `FrameStack.h` 的静态帧 / 动态帧二分与 `FieldEntry` 槽存储，**零 tombstone、零三态 `mutability`、零 `MaybeInit`**：

```cpp
enum class FlowState : uint8_t {
    Normal,    // 存在可正常落入下一位置的路径
    Broke,     // 必然已执行 #break：在 #block 边界被拦截，父帧保持 Normal
    Diverged,  // 必然已命中 trap 或不返回回边：若 break_acc == Bottom 则穿透 #block 向上传播
};

// 镜像 Runtime::FieldEntry（sym + state + mutability）+ 槽内抽象值
struct SlotEntry {
    Utility::SymbolId sym = 0;               // 0 = 匿名未绑定槽
    bool is_live = false;                    // false = Uninitialized, true = Live
    bool is_mut = false;                     // false = 不可变, true = 可变
    AbstractValue value = AbstractValue::bottom();
};

struct FrameEnv {
    enum class Mode : uint8_t { Static, Dynamic }; // Static = 完备静态帧视图；Dynamic = 动态帧部分视图

    uint32_t frame_id = 0;
    uint32_t next_slot_id = 0;
    Mode mode = Mode::Static;
    std::map<uint32_t, SlotEntry> slots;     // 活槽表（#drop 直接 erase）；Static 下完备，Dynamic 下仅存仍确定一致的槽
    std::unordered_map<Utility::SymbolId, uint32_t> field_map; // 镜像 FieldMapInline（SymbolId -> slot_id）
    FlowState flow = FlowState::Normal;
    AbstractValue break_acc = AbstractValue::bottom();
};

struct FrameStack {
    std::vector<FrameEnv> active_frames;     // back() 为当前帧，前面为所有活跃祖先帧
    uint32_t next_frame_id = 1;

    FrameEnv& current() { return active_frames.back(); }
    FrameEnv* find(uint32_t frame_id);
};
```

**`Static` 与 `Dynamic` 帧的行为边界**：
- **`Static`（静态帧）**：`slots` 与 `field_map` 完备——`#field(#this, sym)` 未命中返回确定空指针，`#deref`/`#write` 查不到 `slot_id` 判必然 trap，`#block` fallthrough 按 `slot_id` 递增顺序静态闭合出 `Shaped(closed_shape, values)`。
- **`Dynamic`（动态帧）**：一旦出现动态 `#allocate`（动态 `Shape` 或动态 `is_mut`）、动态 `#bind`、动态 `#drop`、或 `#branch` 两侧某槽状态不一致（单侧 `#drop`、`is_live` 不一致、`is_mut` 不一致、或新绑定集合/顺序不一致），即切入 `Mode::Dynamic`：
  - 局部单槽不一致时，仅将该槽从 `slots` 与 `field_map` 移出，**同帧内其他未受影响的静态槽（如 `N = 10`）继续保留**；
  - 未知 `#drop` 或未知 `#evaluate` 时，清空 `slots` 与 `field_map`（`clobber_frame_all`）；
  - `Dynamic` 帧上：`field_map` 未命中退化为未知 `Shaped(SH_POINTER)`（不判空指针），`slots` 缺失退化为未知（不判必然 trap），`#block` fallthrough 不静态闭合（返回 `Top`）。

**`#block` 退出时 `(flow, break_acc)` 的 5 种完备组合**：

| `#block` 结束时的 `(flow, break_acc)` | 语义 | `#block` 退出结果 |
| :--- | :--- | :--- |
| `(Normal, Bottom)` | 必然 fallthrough | `fallthrough_val`，父帧 `Normal` |
| `(Normal, 非 Bottom)` | 可能 `#break`，也可能 fallthrough | `join(break_acc, fallthrough_val)`，父帧 `Normal` |
| `(Broke, 非 Bottom)` | 必然 `#break`（无 fallthrough） | `break_acc`，父帧 `Normal` |
| `(Diverged, 非 Bottom)` | 未 `#break` 路径必然发散，但此前有路径 `#break` | `break_acc`，父帧 `Normal` |
| `(Diverged, Bottom)` | 所有路径必然发散 | 父帧置 `Diverged`，返回 `Bottom` |

**`weaken_mut_slots_keep_shape(frame)`**：Core 规定 `#write` 绝不能改变槽位 `Shape`，因此未知 `#write`、外部 FFI、`#resume` 或自递归预退化时，仅将 `slot.is_mut == true` 且 `shape_id` 已知的槽降级为 `Shaped{ shape_id, shape_id == SH_UNIT, monostate }`，保留全部不可变常量、`Shape` 与 `field_map`。

---

## 3. Core AST 节点传输函数（3 种 `Expr`）与根帧 / 独立原型覆盖

1. **`ValueExpr(v)`（唯一入口提升 `AstValue -> AbstractValue`）**：
   - `RawBytes{align, bytes}` → `Shaped{ shapes.intern({bytes.size(), align, {}}), true, bytes }`（`SH_UNIT` 统一为 `monostate`）；
   - `SymbolVal{name}` → `sym_id = symbols.intern(name)`，`Shaped{ SH_SYMBOL, true, Fields{ Bytes(sym_id_8B), Unit } }`；
   - `ShapeVal{sh}` → `make_shape_pointer(shapes.intern(sh), shape_meta_id)`；
   - `AstProtoVal` / `IntrinsicVal` / `FfiExternVal` / `FfiBindPtrVal` → `Shaped{ SH_PROTOTYPE, true, PrototypeValue{v} }`；
   - `StructVal{...}` → 递归提升各字段后构造 `Shaped{ shapes.intern(shape), all_const, Fields{...} }`。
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
| `#this` | `Shaped(SH_POINTER, false, Fields{ SymbolicAddress::Frame{cur_frame_id}, monostate(SH_RAW8), raw1(1), Unit })` |
| `#caller` | `Shaped(SH_HANDLE, false, monostate)` |
| `#in` | `Shaped(SH_POINTER, false, monostate)` |

### 4.2 分配与槽状态机（5 个）

| Builtin | 分析规则 |
| :--- | :--- |
| `#allocate(shape_expr, mut_expr)` | 若 `shape_expr` 为 `make_shape_pointer(sh)` 且 `mut_expr` 为常量 `Bytes{b}`（`SH_RAW1`）：分配 `slot_id = cur_frame.next_slot_id++`，写入 `slots[slot_id] = SlotEntry{sym=0, is_live=false, is_mut=(b!=0), Shaped(sh, monostate)}`，返回 `Shaped(SH_POINTER, false, Fields{ Slot{cur_frame_id, slot_id, {}}, Shape{sh}, raw1(b!=0), Unit })`；否则置 `cur_frame.mode = Mode::Dynamic`，返回 `Shaped(SH_POINTER)`（若 `sh` 已知仍保留 `shape_ptr = Shape{sh}`）。 |
| `#allocate_val(val_expr, mut_expr)` | 若 `val_expr` 有已知 `ShapeId sh` 且 `mut_expr` 为常量 `Bytes{b}`（`SH_RAW1`）：分配 `slot_id = cur_frame.next_slot_id++`，写入 `slots[slot_id] = SlotEntry{sym=0, is_live=true, is_mut=(b!=0), val_expr}`，返回对应 `Shaped(SH_POINTER)`；否则置 `cur_frame.mode = Mode::Dynamic`，返回 `Shaped(SH_POINTER)`（`sh` 已知时保留 `shape_ptr = Shape{sh}`）。 |
| `#touch(ptr_expr)` | 若 `ptr_expr.field_at(0) == Slot{frame_id, slot_id, field_path}`：<br>1. `frame_id != cur_frame_id` 或 `!field_path.empty()` → 触发第 6 节必然 trap（非 `#this` 直接子槽）；<br>2. 查 `cur_frame.slots.find(slot_id)`：找到且 `!is_live` → 置 `is_live = true`（不提升 `value`）；找到且 `is_live` → 触发第 6 节必然 trap（`FrameStack.cpp:227` 禁止重复 `#touch`）；未找到且 `Static` → 触发必然 trap，`Dynamic` 则保守跳过；<br>其他未知 `ptr_expr` → 保守跳过。返回 `Unit`。 |
| `#bind(sym_expr, ptr_expr)` | 若 `sym_expr` 为 `SH_SYMBOL` 且 `field_at(0)` 为 8B `Bytes(sym_id)`，且 `ptr_expr.field_at(0) == Slot{target_fid, slot_id, {}}`：<br>1. `target_fid != cur_frame_id` 或槽不存在/已绑定，或 `sym_id` 已在 `field_map` → `Static` 下返回 `raw1(0)`，`Dynamic` 下保守返回 `Shaped(SH_RAW1)`；<br>2. 否则写入 `field_map[sym_id] = slot_id`、`slots[slot_id].sym = sym_id`，返回 `raw1(1)`；<br>若 `sym_expr` 或 `ptr_expr` 动态未知 → 置 `cur_frame.mode = Mode::Dynamic`（`sym_expr` 非常量时清空可能被覆盖的 `field_map`），返回 `Shaped(SH_RAW1)`。 |
| `#drop(ptr_expr)` | 若 `ptr_expr.field_at(0) == Slot{frame_id, slot_id, field_path}`：<br>1. `!field_path.empty()`（子字段指针）：按 `CORE_SPEC.md` §3.2 与 `FrameStack.cpp:238` 属非法操作，触发第 6 节必然 trap；<br>2. `field_path.empty()`：查目标帧 `slots.find(slot_id)`：找到则移除 `field_map` 项并 **`slots.erase(slot_id)`**；未找到且 `Static` → 触发第 6 节必然 trap（`FrameStack.cpp:505` 禁止重复 `#drop`），`Dynamic` 则保守跳过；<br>若 `addr` 未知：对当前协程活跃链中所有可达帧置 `Mode::Dynamic` 并清空 `slots`/`field_map`。返回 `Unit`。 |

### 4.3 原始内存读写（2 个）

| Builtin | 分析规则 |
| :--- | :--- |
| `#deref(ptr_expr)` | 若 `ptr_expr` 为 `Shaped(SH_POINTER)`，取 `addr = ptr_expr.field_at(0)`、`shape_ptr = ptr_expr.field_at(1)`：<br>1. `addr == Slot{frame_id, slot_id, field_path}`：查目标帧 `slots.find(slot_id)`：<br>　- 找到且 `is_live == true` → 从 `slot.value` 出发沿 `field_path` 逐层 `field_at(idx)` 实时返回字段值（可变与不可变槽统一，零脏快照）；<br>　- 找到且 `is_live == false` → 触发第 6 节必然 trap（`DerefUninitOrDropped`）；<br>　- 未找到且 `frame->mode == Mode::Static` → 触发第 6 节必然 trap（`DerefUninitOrDropped`）；<br>　- 未找到且 `frame->mode == Mode::Dynamic` → 落入规则 3 保守退化；<br>2. `addr == ShapeField{sh, idx}`：<br>　- `idx == 0` → `raw8(layout->size)`；`idx == 1` → `raw8(layout->align)`；<br>　- `idx == 2` → `Shaped(field_map_shape, false, Fields{ ShapeField{sh, 2}, raw4(layout->fields.size()), monostate(SH_RAW4), monostate(SH_RAW8), Unit })`；<br>3. `shape_ptr == Shape{sh}` → 返回 `Shaped(sh, sh == SH_UNIT, monostate)`（对 `make_shape_pointer` 自然返回 `Shaped(shape_meta)`）；<br>4. `addr == Bytes(8B 0)`（明确空指针）→ 触发第 6 节必然 trap（`DerefNullPtr`）；<br>5. 其他 → `Top`。 |
| `#write(ptr_expr, val_expr)` | 1. 若确定 `ptr_expr` 目标 `ShapeId` 与 `val_expr` 已知 `ShapeId` 冲突 → 触发第 6 节 `WriteShapeMismatch`；<br>2. 若 `ptr_expr.field_at(0) == Slot{frame_id, slot_id, field_path}`：查目标帧 `slots.find(slot_id)`：<br>　- 未找到：`Static` 下触发必然 trap；`Dynamic` 下落入规则 3 保守退化；<br>　- **`field_path.empty()`（整槽写）**：<br>　　- `!is_live`：按 `CORE_SPEC.md` §3.2 **允许写入（即使 `!is_mut`）**，置 `is_live = true` 并更新 `value = val_expr`；<br>　　- `is_live && !is_mut` → 触发第 6 节 `WriteToImmutable`；<br>　　- `is_live && is_mut`：更新 `value = val_expr`（若 `val_expr == Top` 且原槽 `ShapeId` 已知，保留为 `Shaped(old_shape, monostate)`）；<br>　- **`!field_path.empty()`（槽内子字段写）**：<br>　　- `!is_live` → 触发必然 trap；`ptr_expr.field_at(2) == raw1(0)` → 触发 `WriteToImmutable`；<br>　　- 否则沿 `field_path` 更新 `slot.value` 对应子字段（若超展开深度/字段上限则将 `slot.value` 降级为 `Shaped(old_shape, monostate)`）；<br>3. 否则（未知目标指针或 `Dynamic` 缺失槽）：对当前帧及暴露给外部的祖先帧调用 `weaken_mut_slots_keep_shape`；<br>返回 `Unit`。 |

### 4.4 导航与反射（2 个）

> **`eff_mut` 统一公式**（与 `Shape.h:39` `shape_field_of` 完全一致）：无论是开放帧查槽还是结构体字段投影，一律为 `eff_mut = ptr_mut && field.mutability`（`ptr_mut` 为常量 `raw1(0)` 或 `!field.mutability` 则为 `raw1(0)`，均为真则为 `raw1(1)`，否则 `Shaped(SH_RAW1)`）。

| Builtin | 分析规则 |
| :--- | :--- |
| `#field(ptr_expr, sym_expr)` | 当 `sym_expr` 为 `SH_SYMBOL` 且 `field_at(0)` 为 8B `Bytes(sym_id)`，且 `ptr_expr` 为 `Shaped(SH_POINTER)`，取 `addr = ptr_expr.field_at(0)`、`shape_ptr = ptr_expr.field_at(1)`：<br>1. **`addr == Frame{frame_id}`（开放帧查找）**：查 `frame->field_map[sym_id]`：<br>　- 命中 → 返回 `Shaped(SH_POINTER, false, Fields{ Slot{frame_id, slot_id, {}}, Shape{shape_of(slot.value)}, eff_mut, Unit })`；<br>　- 未命中且 `frame->mode == Static` → 返回空指针 `Shaped(SH_POINTER, false, Fields{ raw8(0), raw8(0), raw1(0), Unit })`；<br>　- 未命中且 `frame->mode == Dynamic` → 返回未知 `Shaped(SH_POINTER)`；<br>2. **`addr == Shape{sh}`（只读 `.rodata` `Pointer(Shape)` 字段访问）**：`size`/`align`/`fields` 分别返回 `ShapeField{sh, 0/1/2}`（对应 `SH_RAW8` / `SH_RAW8` / `field_map_shape`、`raw1(0)`）；否则落入规则 4 查 `shape_meta` 字段；<br>3. **`addr == Slot{frame_id, slot_id, field_path}` 且 `shape_ptr == Shape{sh}`（槽内字段投影，可变与不可变统一）**：在 `shapes.layout(sh)->fields` 中按 `hash_symbol(f.name) == sym_id` 找索引 `idx`；命中返回 `Shaped(SH_POINTER, false, Fields{ Slot{frame_id, slot_id, field_path + [idx]}, Shape{sub_sh}, eff_mut, Unit })`，未命中返回空指针；<br>4. **`shape_ptr == Shape{sh}`（未知基址的已知布局投影）**：查索引 `idx`，命中返回 `Shaped(SH_POINTER, false, Fields{ monostate(SH_RAW8), Shape{sub_sh}, eff_mut, Unit })`，未命中返回空指针；<br>其他情况 → `Shaped(SH_POINTER)`。 |
| `#shape(val_expr)` | 若 `val_expr` 有已知 `ShapeId sh` → 返回 **`make_shape_pointer(sh, shape_meta_id)`**；否则 → **`Shaped(SH_POINTER, false, Fields{ monostate(SH_RAW8), Shape{shape_meta_id}, raw1(0), Unit })`**。 |

### 4.5 控制流与协程切换（3 个）

| Builtin | 分析与重写规则 |
| :--- | :--- |
| `#branch(cond_expr, then_expr, else_expr)` | 1. `cond_expr` 为 `SH_RAW1` `Bytes{b != 0}`：仅分析 `then_expr`，记录 `FoldToThen`；<br>2. `cond_expr` 为 `SH_RAW1` `Bytes{0}`：仅分析 `else_expr`，记录 `FoldToElse`；<br>3. 否则：`branch_depth + 1`，克隆 `FrameStack` 分别分析 `then_expr` 与 `else_expr`：<br>　- **始终合并 `break_acc = join(then_frame.break_acc, else_frame.break_acc)`**；<br>　- 仅一侧 `Normal`：采用该侧 `FrameStack`（保留合并后 `break_acc`），返回该侧结果；<br>　- 两侧均 `Normal`（对齐 `Static` vs `Dynamic` 帧模型，**零三态、零槽位重映射**）：<br>　　a. `merged.next_slot_id = std::max(then.next_slot_id, else.next_slot_id)`，`merged.mode = (then.mode == Dynamic \|\| else.mode == Dynamic) ? Dynamic : Static`；<br>　　b. **分支前既有槽（`slot_id < pre_branch_next_slot_id`）**：两帧均存活且 `is_live`、`is_mut`、`sym` 完全一致 → 保留该槽并 `value = join(v1, v2)`；否则置 `merged.mode = Mode::Dynamic` 并移除该槽（同帧其他一致槽照常保留）；<br>　　c. **分支内新分配槽（`slot_id >= pre_branch_next_slot_id`）**：仅当两侧新绑定集合、顺序、`is_live` 与 `is_mut` 完全一致且同 `slot_id` 时按同名槽合并 `value = join(v1, v2)`；其余不一致情况置 `merged.mode = Mode::Dynamic`、丢弃不匹配新槽，并将返回值中指向新槽的 `Slot` 地址退化为 `monostate(SH_RAW8)`；<br>　- 两侧均非 `Normal`：任一侧 `Broke` → `flow = Broke`，两侧均 `Diverged` → `flow = Diverged`，返回 `Bottom`。 |
| `#break(val_expr)` | `cur_frame.break_acc = join(cur_frame.break_acc, val_expr)`，置 `cur_frame.flow = FlowState::Broke`，返回 `Bottom`。 |
| `#resume(coro_expr, val_expr)` | `CORE_SPEC.md` §3.2 保证 `#drop` 仅作用于当前协程活跃链，且 `ResumeAwaiter::await_resume` 恒返回 `Unit`；仅对活跃帧调 `weaken_mut_slots_keep_shape`，返回 `Unit`。 |

### 4.6 求值、单遍自递归预退化与协程生命周期（5 个）

| Builtin | 分析与重写规则 |
| :--- | :--- |
| `#evaluate(proto_expr)` | 若 `proto_expr` 为 `Shaped(SH_PROTOTYPE)` 且 `payload` 为 `PrototypeValue`：<br>1. `IntrinsicVal(spec)` → 转第 5 节 Intrinsic 求值；<br>2. `AstProtoVal(body)`：<br>　- **命中 `active_stack`（自递归回边）**：直接置 `cur_frame.flow = FlowState::Diverged`，返回 `Bottom`；<br>　- **首次进入 `body`**：若节点数 `<= opts.max_eval_nodes`：<br>　　- 非自递归：直接单遍求值并记录重写决策；<br>　　- **含自递归（纯单遍预退化，零重跑）**：<br>　　　1. 入口对 `active_frames` 全部活跃帧执行 `weaken_mut_slots_keep_shape`（保留全部不可变常量与所有槽位 `Shape`）；<br>　　　2. 若 `body` 自身（不含子 `#block` 内部）包含 `#bind`，置 `cur_frame.mode = Mode::Dynamic`；`#drop` 按正常传输函数执行；<br>　　　3. 单遍求值 `body` 并记录重写决策；<br>　- 超预算：置 `cur_frame.mode = Mode::Dynamic` 并 `clobber_frame_all`，返回 `Top`；<br>3. `FfiExternVal{ret}` / `FfiBindPtrVal{ret}` → `weaken_mut_slots_keep_shape`，返回 `Shaped(shapes.intern(ret), monostate)`；<br>4. 未知 `proto_expr` → `clobber_frame_all(cur_frame)`，返回 `Top`。 |
| `#block(proto_expr, is_mut_expr, [sym_i, val_i, mut_i]...)` | 1. 先在父帧按序求值全部参数（任意参数非 `Normal` 即短路返回 `Bottom`）；<br>2. 若 `proto_expr` 为 `Shaped(SH_PROTOTYPE, PrototypeValue{AstProtoVal(body)})` 且未递归超限：压入新子帧，按序播种 `(sym_i, val_i, mut_i)`（任一 `mut_i` 非常量 `raw1` 则子帧置 `Mode::Dynamic`），在子帧运行抽象求值：<br>　- **穿透发散检查**：若 `child_frame.flow == Diverged && child_frame.break_acc == Bottom`，弹出子帧并置 `parent_frame.flow = Diverged`，返回 `Bottom`；<br>　- **静态 fallthrough 闭合**（仅当 `child_frame.flow == Normal && child_frame.mode == Static`）：若 `child_frame.slots` 中全部 `is_live && sym != 0` 的槽均有已知 `ShapeId`，按 `slot_id` 递增顺序算闭合 `AstShape` 并 `shapes.intern(...)` 构造 `Shaped(closed_shape, Fields{...})`；否则 fallthrough 结果为 `Top`；<br>　- **拦截 `Broke`**：`res = join(child_frame.break_acc, fallthrough_val)`，弹出子帧（父帧保持 `Normal`）；<br>　- 若 `res` 有已知 `ShapeId` 且 `is_mut_expr` 为常量 `raw1`：在父帧建匿名槽并返回 `Shaped(SH_POINTER, false, Fields{ Slot{parent_fid, sid, {}}, Shape{res_shape}, raw1(b!=0), Unit })`；否则父帧置 `Mode::Dynamic` 返回 `Shaped(SH_POINTER)`（`res_shape` 已知时保留 `shape_ptr`）；<br>3. 未知 `proto_expr` → 父帧置 `Mode::Dynamic` 并降级，返回 `Shaped(SH_POINTER)`。 |
| `#new(proto_expr, frame_bytes, scratch_bytes)` | 仅创建挂起态隔离协程，对当前 `FrameStack` 零副作用，返回 `Shaped(SH_HANDLE)`；`body` 由第 3 节独立根帧（`branch_depth = 1`）处理。 |
| `#destroy(coro_expr)` | 销毁目标协程，对当前 `FrameStack` 零副作用，返回 `Shaped(SH_RAW1)`。 |
| `#coro_root_frame(coro_expr)` | 返回目标协程根帧指针 `Shaped(SH_POINTER)`，对当前 `FrameStack` 零副作用。 |

---

## 5. 全部 6 类 Core Intrinsic 的求值规则与求值器来源

### 5.1 求值器分层来源（严格遵守 `check_arch.py`：`opt -> {"ast", "utility"}`）
- **5 类纯标量运算（`AstIntBinOp` / `IntUnary` / `FloatBinOp` / `CastOp` / `CmpOp`）**：从 `PureOps.cpp` 下沉零外部依赖的 **`compiler/utility/ScalarOps.h`**，供 `opt/AstConstProp` 与 `runtime/PureOps.cpp` 共同复用（见 #85）。
- **其余 `AstRuntimeOp`**：直接在 `AbstractValue`、`Ast::ShapeInterner` 与 `Utility::SymbolPool` 上操作，零 `ShapeArena` / `AotBridge` 依赖。

### 5.2 求值规则
Core Intrinsic 通过 `#evaluate(IntrinsicVal(spec))` 读取当前帧约定符号槽（如 `lhs`/`rhs`/`src`）：

1. **`AstIntBinOp`（13 种） / `AstIntUnaryOp`（`BitNot`） / `AstFloatBinOp`（4 种） / `AstCastOp`（9 种）**：
   - 返回 `ShapeId ret_shape` 由 `spec` 静态唯一确定；
   - 操作数全为匹配宽度的 `Bytes`：若命中 `ScalarOps` 的 C++ UB 防护边界（除 0、`SDiv` 的 `INT_MIN / -1`、移位量 `>= width`；注：`SRem` 的 `INT_MIN % -1` 返回 `0` 不 trap）→ 保守不折叠，返回 `Shaped(ret_shape, monostate)`（按需发 `Warning`）；否则调 `Utility::ScalarOps` 返回 `Shaped(ret_shape, true, Bytes)`；
   - 其他情况 → `Shaped(ret_shape, monostate)`。
2. **`AstCmpOp`（8 种：`EqBytes`、`SLt`、`ULt`、`SLe`、`ULe`、`FEq`、`FLt`、`FLe`）**：
   - 返回 `ShapeId` 恒为 `SH_RAW1`；
   - **`EqBytes`**：严格按 `Evaluator.cpp:37` `read_slot_bytes` 校验宽度匹配后折叠：
     - `op.width == 24` 且两侧均为 `make_shape_pointer(s1/s2)` → O(1) 比较 `s1 == s2`，返回 `raw1(0/1)`；
     - `op.width == 8` 且两侧均为 `SH_SYMBOL`（`field_at(0)` 为 8B `Bytes`）→ 直接比较 8B 哈希字节，返回 `raw1(0/1)`；
     - 两侧均为 `Bytes` 且 `bytes.size() == op.width` → 按字节比较，返回 `raw1(0/1)`；
     - 宽度不匹配时保守不折叠；
   - 其余数值比较操作数全为 `Bytes` 时调 `Utility::ScalarOps` 折叠，否则返回 `Shaped(SH_RAW1, monostate)`。
3. **`AstRuntimeOp`（15 种）**：
   - **`FieldMapPtrShape`**：若入参 `ptr` 为 `Shaped(SH_POINTER)` 且 `ptr.field_at(1) == Shape{sh}` → 返回 `make_shape_pointer(sh, shape_meta_id)`；否则返回 `Shaped(SH_POINTER, false, Fields{ monostate(SH_RAW8), Shape{shape_meta_id}, raw1(0), Unit })`；
   - **`FieldMapEmpty` / `FieldMapIsEmpty` / `FieldMapCount` / `FieldMapGet` / `FieldMapAt`**：
     - `FieldMapEmpty` 返回 `{ raw8(0), raw4(0), raw4(0), raw8(0), Unit }`；
     - `FieldMapIsEmpty` / `FieldMapCount` 直接读 `map.field_at(1)`（`count: raw4`）；
     - `FieldMapGet` / `FieldMapAt` 读 `map.field_at(0)`（`raw8(0)` 为空表，`ShapeField{sh, 2}` 直接查 `shapes.layout(sh)->fields`，确定越界触发第 6 节必然 trap）；
   - **`SymbolByteLen` / `SymbolByteAt` / `SymbolToBytes` / `SymbolInternBytes` 与 `BytesAt` / `BytesSlice` / `BytesConcat`**：输入全为常量且不越界时直接通过 `Utility::SymbolPool` 与 `Bytes` 编译期求值（确定越界触发第 6 节必然 trap），否则返回对应固定 `Shaped(ret_shape, monostate)`；
   - **`FieldMapInsert` / `InternShape`**：保守返回对应 `Shaped(field_map_shape)` / `Shaped(SH_POINTER, { monostate(SH_RAW8), Shape{shape_meta_id}, raw1(0), Unit })`。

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

### Phase 2 总原则：实参求值与运行期校验分离
任意原语改写必须同时满足两条，缺一不可：
1. **校验可折叠**：该原语隐含的全部运行期前置校验（参数 `Shape` 校验、非空校验、存活校验、无 UB/OOB）已在全部可达访问点**静态证明必过**；否则校验不能折叠，保留原语。
2. **求值可消除或可保序保留**：被丢弃或被替换的实参只有自身纯（`is_pure`）才可消除求值；非纯实参必须按原从左到右顺序保留求值，若在 Core AST 中无法保序（如 `#branch` 的 `then_expr` 与 `else_expr` 均非纯），则保留原语。

### 3 条具体重写规则
1. **常量 `#branch` 死分支剪枝**（以汇合后为 `FoldToThen` 为例，`FoldToElse` 对称）：
   - 前置校验：`cond` 已确认为 `SH_RAW1`，`then_expr` 的 `SH_PROTOTYPE` 校验由 `#evaluate(then_expr)` 接管；**只有静态确认 `shape_id(else_expr) == SH_PROTOTYPE` 时**，`else_expr` 的校验才可折叠（否则无法折叠校验，保留 `#branch`）；
   - 实参求值：
     - 若 `is_pure(cond) && is_pure(else_expr)` → 直接重写为 `BuiltinExpr{Evaluate, {rewritten_then_expr}}`；
     - 若 `else_expr` 非纯但 `is_pure(then_expr)`（或仅 `cond` 非纯）→ 按原顺序将非纯的 `cond` / `else_expr` 留在 `SequenceExpr` 前置项中求值，末尾接 `BuiltinExpr{Evaluate, {rewritten_then_expr}}`；
     - 若 `then_expr` 与 `else_expr` 均非纯 → 无法在 `SequenceExpr` 中保持 `then_expr → else_expr` 求值序，保留 `#branch`。
2. **纯表达式常量落盘（`try_reify_ast_value`）**：
   - 仅当 `expr_summaries[expr].is_const()`（O(1)）且该节点满足总原则（所有运行期前置校验静态必过 + 全部实参 `is_pure`；排除原本就是 `ValueExpr` 的节点）时，调用 `try_reify_ast_value(summary, shapes, symbols)` 递归还原为 `ValueExpr(v)`：
     - `SH_UNIT` → `RawBytes{1, {}}`；`Bytes` → `RawBytes{align, bytes}`；
     - `SH_SYMBOL` → `SymbolVal{symbols.name(sym_id)}`；
     - `SH_PROTOTYPE`（`PrototypeValue`）→ 对应 `AstProtoVal` / `IntrinsicVal` / `FfiExternVal` / `FfiBindPtrVal`；
     - `make_shape_pointer(sh)` → `ShapeVal{*shapes.layout(sh)}`；
     - 其余全常量 `Fields` → 递归还原为 `StructVal`。
   - 各内置原语的静态校验前提：`#this`/`#caller`/`#in`/`#shape` 无额外校验；`#field(ptr, sym)` 需确认 `shape_id(ptr) == SH_POINTER && shape_id(sym) == SH_SYMBOL`；`#deref(ptr)` 需确认 `SH_POINTER`、非空且目标槽 `is_live`；`#evaluate(IntrinsicVal)` 需确认操作数槽存在、宽度匹配且无 UB/OOB；其余原语均为非纯。
3. **`#evaluate` / `#block` 目标常量化（防成环守卫）**：
   - 若 `#evaluate(target)` 或 `#block(target, ...)` 的 `target` 非字面 `ValueExpr`、满足 `is_pure(target)` 且终轮 `expr_summaries[target]` 为 `Shaped(SH_PROTOTYPE, PrototypeValue{AstProtoVal(body)})`，**且 `body` 不在当前重写祖先栈上（严禁自递归替换造出 `shared_ptr` 环）**，则将 `target` 替换为 `ValueExpr(AstProtoVal(body))`。

---

## 8. 输出摘要 `expr_summaries`、与 Soufflé 的解耦边界及 `capabilities.opt` 集成

### 8.1 `ConstPropResult`

```cpp
struct ConstPropResult {
    Ast::ExprPtr root;
    bool changed = false;
    ConstPropStats stats;
    std::vector<Diagnostic> diagnostics;
    Ast::ShapeInterner shapes;       // 复用 Ast::ShapeInterner，归属 expr_summaries 中全部 ShapeId
    Utility::SymbolPool symbols;     // 复用 Utility::SymbolPool，归属 SymbolId 反向符号名表
    // Key 严格为 Phase 2 重写后 `root` 中的 `const Ast::Expr*`（CoW 重建同步重映射；
    // analyze_only == true 时直接对应输入 `ast`）。
    std::unordered_map<const Ast::Expr*, AbstractValue> expr_summaries;
};
```

### 8.2 与 Soufflé 的解耦边界（Soufflé 留在 `LlvmBackend` 内部）
- **`opt/` 侧**：只产出分析器无关的 `shapes` + `symbols` + `expr_summaries`，零 `analysis/` 依赖；
- **`analysis/` 侧（`StaticAnalysis.cpp`）**：按需接收可选的 `const ConstPropResult*`，将 `result.shapes` 映射到 `AstIndex::shapes()`，再在 `extract_facts` 时按 `expr_summaries` 注入 `pre_known_expr_shape` 及未替换非纯常量的 EDB 种子。

### 8.3 编译期脚本 `capabilities.opt` 与 `LlvmBackend` 内部只读摘要
1. **向编译期脚本暴露无状态 `Ast -> Ast` 优化原语（`capabilities.opt`）**：
   - `capabilities.opt.inline_small_protos({ ast, [options] }) -> { ast: Handle, changed: raw1 }`
   - `capabilities.opt.const_propagation({ ast, [options] }) -> { ast: Handle, changed: raw1 }`
   - 编译脚本用普通 `while` 编排内循环，随时用 `capabilities.ast.to_text({ ast })` 调试中间 Core AST，支持毫秒级 `eval(ast) == eval(opt(ast))` 等价性 Oracle 校验（`scripts/check_arch.py` 允许单向 `eval -> opt`）。
2. **`LlvmBackend` 内部 emit 流程**：调用 `Analysis::analyze_ast` 前按需跑 1 遍只读 `Opt::const_propagation(ast, {.analyze_only = true})` 现算 `expr_summaries`，无需跨 `capabilities` 传递摘要句柄。

### 8.4 改动文件清单
- `compiler/utility/ScalarOps.h`：从 `compiler/runtime/PureOps.cpp` 下沉纯标量运算核心（零外部依赖，供 `opt/` 与 `runtime/PureOps.cpp` 共用）。
- `compiler/opt/AstConstProp.h` / `compiler/opt/AstConstProp.cpp`：复用 `Ast::ShapeInterner` 与 `Utility::SymbolPool`、3 层 `AbstractValue`（`Bottom` / `Shaped` / `Top` + `SymbolicAddress` + `PrototypeValue`）、镜像 `FrameDesc`/`DynamicFrame` 的 `Static`/`Dynamic` 帧模型、单遍自递归预退化、`Diagnostic` + `TrapPolicy`、Phase 2 求值/校验分离零克隆 CoW 重写与 `expr_summaries` 重映射。
- `compiler/eval/CompilerCaps.cpp`：暴露 `capabilities.opt.inline_small_protos` 与 `capabilities.opt.const_propagation`（同步 `scripts/check_arch.py` 允许 `eval -> opt`）。
- `compiler/backend/LlvmBackend.{h,cpp}` & `compiler/analysis/StaticAnalysis.{h,cpp}`（可选增强）：内部只读 `const_propagation` 产出 `expr_summaries` 喂给 Soufflé。
- `compiler/tests/test_ast_const_prop.cpp`：覆盖全部 20 个 Builtin、6 类 Intrinsic（含 `FieldMapEmpty/IsEmpty/Count/Get/At/PtrShape`）、`Shaped` + `SymbolicAddress`（含 `Slot::field_path` 与 `ShapeField`）+ `PrototypeValue` 与 `is_const`、`Static`/`Dynamic` 帧切换（单槽不一致不误伤同帧静态槽）、求值与校验分离重写守卫、单遍自递归预退化、`#new` 独立根帧（`branch_depth = 1`）、`TrapPolicy`、`analyze_only` 与 `expr_summaries` 指针一致性。

### 8.5 验收标准
1. `scripts/check_arch.py` 通过（`compiler/opt/` 仅依赖 `ast/` 与 `utility/`）；
2. 全部 C++ 单测 + `eval(ast) == eval(opt(ast))` 解释器等价性回归 + Layer 1 LLVM AOT E2E 100% 通过；
3. `bench_loop` / `bench_calls` / `bench_mem_struct` 实测记录 `frame_has_bad_bind` 降幅、`static_frame` 比例与 Soufflé / AOT 耗时变化至 Issue #76。
