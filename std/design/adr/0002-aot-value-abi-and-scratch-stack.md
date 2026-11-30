# ADR-0002: AOT 透明值 ABI、协程线性临时栈与控制流边界

- **状态**：Accepted（已定稿）
- **日期**：2026-11-30
- **关联文档**：`std/design/adr/0001-phase2-llvm-aot.md`、`std/design/CORE_SPEC.md`
- **适用范围**：Phase 2 Slice 0 起的所有 LLVM AOT 代码生成与 `lang_runtime` 协作边界

---

## 1. 背景与问题

在 Phase 2 Slice 0 初期尝试将 `LangVal` 定义为不透明堆指针（`struct LangVal { Runtime::Value v; }`）后，暴露出三个结构性问题：

1. **中间层膨胀**：LLVM IR 无法直接读取 `LangVal` 内部字节，被迫在 `AotBridge` 中堆砌大量装箱/拆箱/释放函数（`make_raw1/2/4/8`、`val_as_bool`、`read_slot_scalar`、`val_free`），在 C++ Runtime 之外又维护了一层脆弱抽象。
2. **所有权与异常耦合**：每个表达式临时值都需要堆分配与配对 `free`；用 C++ 异常跨 `extern "C"` 传递 `#break` 或运行时错误（`std::runtime_error`）既不符合原生 AOT 惯例，也容易在未生成 `invoke`/`landingpad` 的 LLVM 帧上造成泄漏或 UB。
3. **过早优化倾向**：在尚无 Soufflé 静态分析前尝试局部特化（如标量 FFI 直调、字面 `#branch` 特殊分支），反而增加了 ABI 复杂度。

本 ADR 确立 Phase 2 LLVM AOT 与 `lang_runtime` 之间**最薄、最透明、零多余抽象层**的内存模型、值 ABI 与控制流边界。

---

## 2. 核心设计决策

### 决策 1：C++ Runtime 数据布局对 LLVM 保持透明

直接复用 `lang_runtime` 既有、已由 `static_assert` 锁死布局的纯 POD 类型，不引入额外的 C++ 包装壳：

- **`PointerLayout`**（24 字节，8 字节对齐）：`{ uint64_t addr, uint64_t shape_ptr, uint64_t mutability }`
- **`ShapeLayout`**（40 字节，8 字节对齐）：`{ uint64_t size, uint64_t align, FieldMapInline fields }`
- **Open Frame 与 Closed Struct 的统一 `#field` 语义**：
  - `ConstructingFrame` 在构造期不要求连续内存（每个 `FrameSlot` 独立持有存储，避免扩容或 `#drop` 导致已取出的 `PointerLayout.addr` 悬空）。
  - `#this` 返回 `{ addr = 0, shape_ptr = &frame->live_shape, mutability = 1 }`，其中 `live_shape.size == 0` 标识 open frame，`live_shape.fields` 中的每个 `FieldEntry` 存储对应 `FrameSlot` 缓冲区的**绝对地址**。
  - 因此 `#field(ptr, sym)` 始终执行同一公式 `result.addr = ptr.addr + entry.offset`（封闭结构体为 `base_addr + rel_offset`，open frame 为 `0 + slot_abs_addr`）。

### 决策 2：采用「双栈模型」承接动态 `Prototype` 语义（路线 B）

Core 的 `Prototype` 与传统 C 函数有三个本质差异：
1. **帧与调用解耦**：`#evaluate` 只执行不压帧，`#block` 才压帧，`#break` 按动态 `#block` 边界跳出。
2. **无固定签名**：参数位于 `#this`/`#parent`，返回值 `Shape` 及字节大小在无静态分析时编译期未知。
3. **原生栈 `rsp` 无法跨 `call`/`ret` 返回动态大小值**：函数内部虽然可以动态 `alloca`，但 `ret` 必须恢复 `rsp`，导致被调函数动态 `alloca` 悬空；而调用方在 `call` 前又不知道返回值大小，无法做定长 `sret`。

对比 CPS + `musttail`（工程与 LLVM 优化/调试代价过高）后，确定采用**双栈模型 + 静态分析渐进降维**：
- **原生 CPU 栈（`rsp` / LLVM `alloca`）**：承载控制流（`call`/`ret`）与编译期已知大小、不逃逸当前函数的局部量。
- **协程线性临时栈（`ScratchStack`）**：承载表达式求值过程中动态大小的匿名临时 `Value`（含跨 `Prototype` 返回值）。
- **构造帧栈（`Coroutine::frames`）**：承载显式 `#allocate` / `#allocate_val` / `#drop` 的槽位，生命周期严格绑定 `#block`。
- **演进路径**：待 Slice 1/2 接入 Soufflé 推导出 `ExprConstShape` 与 `StaticFrame` 后，静态热路径将逐步下沉回纯原生栈 `alloca` 与寄存器，绕开 `ScratchStack` 与 `frames`。

### 决策 3：基于 `std::vector<uint8_t>` 的 `ScratchStack` 与相对偏移 `LangVal`

直接改进 `Runtime::Coroutine`，由其持有基于 `std::vector<uint8_t>` 的 `ScratchStack`（**零手动 `malloc`/`realloc`/`free`**），仅在头部镜像一个 `uint8_t* base` 指针供 LLVM 原生寻址：

```cpp
struct ScratchStack {
    uint8_t* base = nullptr;   // offset 0：始终镜像 buf.data()，LLVM 可直接 load
    std::vector<uint8_t> buf;  // 100% 托管内存分配、倍增扩容与 RAII 析构
};
```

跨边界统一的值表示定义为 16 字节透明 POD（2 个寄存器传递/返回）：

```c
typedef struct LangVal {
    uint64_t shape_addr; // ShapeLayout*（offset 0 即 size）
    uint64_t offset;     // 相对于 Coroutine::scratch.base 的字节偏移
} LangVal;
```

#### `ScratchStack` 的 5 个正交原语接口

| 原语 | 语义 | 典型调用时机 |
| :--- | :--- | :--- |
| **`mark() -> uint64_t`** | 返回当前水位 `buf.size()` | 进入 `SequenceExpr` 丢弃项或函数/子表达式求值前 |
| **`alloc(size, align) -> uint64_t`** | 对齐扩容压栈（`buf.resize` + 更新 `base`），返回相对偏移 | LLVM 写入算术结果、拼装 `StructVal`、存 `SymbolId`/`PointerLayout` 前 |
| **`push(src, size, align) -> uint64_t`** | `alloc` + `memcpy` 一步压栈 | Runtime 原语（`#deref`/`#this`/`#field`）或常量字节压栈 |
| **`reset(mark)`** | `buf.resize(mark)` O(1) 弹栈（C++ 标准保证保留 `capacity`） | `SequenceExpr` 丢弃中间项后、消费完临时值后 |
| **`commit(mark, keep) -> LangVal`** | 将 `keep` 字节 `memmove` 紧缩回 `mark` 对齐位置并 `resize` 弹掉中间垃圾 | 函数返回或 `#block` 结束时，避免中间临时垃圾累积 |

该设计同时解决四个问题：
1. **免疫扩容悬空**：`buf.resize` 触发倍增扩容改变 `base` 时，所有已保存在 LLVM SSA 寄存器或栈槽中的 `LangVal.offset` 依然 100% 有效。
2. **所有权清晰、零 `val_free`**：所有临时值字节统一归当前 `Coroutine::scratch` 所有；一旦被 `#allocate_val` 或 `#write` 拷贝进 `FrameSlot`，即脱离临时栈。
3. **LLVM 原生内存读写**：读取任意标量（如 `#branch` 条件 `i8`、算术操作数 `i64`/`double`）只需从 `scratch.base` `load ptr` + `gep i8, %base, %offset`，随后直接执行原生 `load`/`store`，彻底消除 `val_as_*` / `read_slot_scalar` / `make_raw*` 等拆箱/装箱桥接函数。
4. **单入口动态扩容**：内存管理完全由 C++ `std::vector<uint8_t>` 托管，LLVM 侧零手写 vector 扩容逻辑。

### 决策 4：LLVM 函数界限与 `#break` 控制流 ABI

- **函数界限**：**1 个 `Prototype` = 1 个 LLVM Function**（外加唯一顶层入口 `lang_user_main`）。绝不把每个 AST 节点拆成独立函数；`WordExpr`、`ValueExpr`、`SequenceExpr`、`BuiltinExpr` 均直接降级为当前 LLVM Function 内的指令与基本块。
- **统一的原型返回类型**（零 C++ 异常、零 `setjmp`/`longjmp`）：
  ```llvm
  %LangVal    = type { i64, i64 }       ; { shape_addr, scratch_offset }
  %EvalResult = type { i8, %LangVal }   ; { is_break (0/1), value }
  ```
- **`#break` 语义边界**：`#break` 的目标是**最近的动态外层 `#block`**，而非“当前 LLVM 函数”。
  - 若 Lowerer 当前处于词法内联的 `#block` 内（Slice 1+ `StaticFrame`）→ `#break(v)` 与 `#evaluate` 返回 `is_break == 1` 时，直接 **`br label %block_exit`** 跳至该块出口，不返回外层函数。
  - 若当前无词法内联 `#block`（Slice 0 不做 `#block` 内联）→ `#break(v)` 返回 `{ 1, v }`，在 `#evaluate` 调用点检查 `is_break` 并向上冒泡，直至最近的 `#block` 截获并消费该标志；顶层 `lang_user_main` 返回后，唯一的 `aot_entry.cpp::main` 直接取其中的 `value` 提取退出码（无需额外 `lang_rt_run_entry`）。
- **致命运行时错误**：在原生 AOT 二进制中，除零、移位越界、空指针解引用、Shape 不匹配等不可恢复错误直接输出诊断到 `stderr` 并调用 `std::_Exit(1)`（或 `llvm.trap`），不跨 `extern "C"` 抛出 `std::runtime_error`。

---

## 3. Slice 0 克制原则（不做过早优化）

在接入 Soufflé 静态分析前，Slice 0 严格遵循“直译、正确、极简”：
- 不在 Slice 0 提前做标量 FFI 特化直调（`FfiExternVal` / `FfiBindPtrVal` 统一走 `libffi` 注册，待后续优化阶段再开启原生直调）。
- 不在 Slice 0 做 `#block` 内联或复杂控制流特化。
- 彻底禁止在 AOT 运行时引入 `AstCodec` / `Ast::deserialize` 常量物化捷径。
