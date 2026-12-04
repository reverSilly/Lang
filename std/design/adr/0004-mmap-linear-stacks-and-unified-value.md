# ADR-0004: 基于 `VirtualStack`（`mmap`）的线性栈、统一 `Runtime::Value` 与动/静合一 `OpenFrame`

- **状态**：Accepted（PR 1 #78、PR 2 #79、PR 2b #80 已合入，PR 3 按 RFC-002 实现完成）
- **日期**：2026-12-04
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0002-aot-value-abi-and-scratch-stack.md`、`std/design/adr/0003-static-shape-rodata-and-embedded-bc.md`
- **关联 Issue**：#73（主跟踪）、#62（前置 ADR-0003）、#76（暂缓的 AST 常量传播 Pass）、#75（后续 1-CFA / FunctionSpecialization）

---

## 1. 背景与问题

在 ADR-0003（#62）完成 64 位内容哈希 `SymbolId`、`.rodata` 静态 `ShapeLayout`、`PureOps.bc` 单一事实源与 `#block` 统一播种之后，我们在 `bench_loop` / `bench_calls` / `bench_mem_struct` 实测中定位出当前运行时与 AOT 后端的四处根因瓶颈：

1. **临时栈动态扩容迫使 `Value` 使用相对偏移，产生大量冗余基址调用与拷贝**：
   - `ScratchStack` 当前底层为 `std::vector<uint8_t>`，扩容会搬家，因此 `Runtime::Value` 被迫表示为 `{ shape_addr, offset }`（ADR-0002 决策 3）。
   - AOT 生成的 IR 中每次读写临时值都必须调用 `lang_rt_scratch_base(ctx)` 再加偏移（`bench_loop` `-O2` IR 中高达 3372 处），且 `.rodata` 字面量也必须通过 `lang_rt_scratch_push` 拷贝进临时栈才能构造成 `Value`；同时后端被迫维护 `TypedVal`（直接指针）与 `DynVal`（`offset`）两套表示。
2. **动态 `ConstructingFrame` 堆分配与全量 `sync_live_shape()` 开销极高**：
   - 当前每个槽位是独立的 `std::make_unique<FrameSlot>` + `std::vector<uint8_t>`，每个帧维护两张 `std::unordered_map`；更严重的是 `allocate` / `allocate_val` / `bind` / `drop` / `push_frame` / `pop_frame` 每次都触发全量 `sync_live_shape()` 重建 `FieldEntry[]` 与哈希桶（单次 `x := val` 触发 4–6 次全帧重建）。
3. **静态帧与 `current_frame()` 双轨割裂**：
   - 静态帧分配在 C 栈 `alloca` 上，不挂入 `Coroutine::frames`；动态帧分配在 `ConstructingFrame` 堆上。
   - 一旦静态帧内出现动态子帧、黑盒 FFI 或访问 `rt.current_frame()` 的原语，必须沿父链连坐退化（`transitive_from_child` 在基准测试中连坐否决 61–71 个帧）。
4. **ADR-0003 统一 `PureOps` 后，传统指向逃逸分析已失去存在基础**：
   - 在 `.rodata` `ShapeLayout` 与 `PureOps::shape_field_of` 统一后，只要静态帧与动态帧共享连续内存与统一的 `FrameDesc` 表示，帧指针传出或跨动态/静态边界访问天然透明等价。

本 ADR 确立基于跨平台虚拟内存线性栈（`Utility::VirtualStack`）的统一内存底座，彻底删除 `ScratchStack` 多余封装，统一 `Runtime::Value`、动态 `OpenFrame` 与静态帧。

---

## 2. 核心设计决策

### 决策 1：在 `compiler/utility/` 引入跨平台 `VirtualStack`（移除 `ScratchStack` 包装层）

按 `scripts/check_arch.py` 的零依赖底层分层，在 `compiler/utility/VirtualStack.{h,cpp}` 实现跨平台虚拟内存线性栈，作为 `scratch_stack` 与 `frame_stack` 的统一底层类型：

- **操作系统适配**：
  - **POSIX（Linux / macOS）**：`mmap(nullptr, reserve_size + page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)` 预留连续虚拟地址空间；末尾 1 页通过 `mprotect(..., PROT_NONE)` 设置 **guard page** 捕获栈溢出；析构或 `release()` 时调用 `munmap`。
  - **Windows**：`VirtualAlloc(nullptr, reserve_size + page_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)`（末尾页设 `PAGE_NOACCESS` guard page）；释放时调用 `VirtualFree(..., 0, MEM_RELEASE)`。
- **统一原语接口**（`scratch_stack` 与 `frame_stack` 100% 复用，不再保留独立的 `ScratchStack` 结构体）：
  - `uint8_t* mark() const noexcept`：返回当前栈顶指针 `sp_`；
  - `void reset(uint8_t* m) noexcept`：O(1) 回退 `sp_ = m`；
  - `uint8_t* alloc(uint64_t size, uint64_t align)`：按对齐推进 `sp_`（越界则 trap/抛异常）；
  - `uint8_t* push(const void* src, uint64_t size, uint64_t align)`：`alloc` + `memcpy`；
  - `uint8_t* commit(uint8_t* mark, uint8_t* ptr, uint64_t size, uint64_t align)`：若 `ptr` 落在 `[mark, sp_)` 内则对齐 `memmove` 至 `mark` 并收缩 `sp_`；若不在 `[mark, sp_)` 内（例如指向 `.rodata`、外层帧或 `mark` 之前的旧值）则直接 `reset(mark)` 并原样返回 `ptr`，**零 `memmove`**；
  - `void clear() noexcept` / `void release() noexcept`：重置水位或释放虚拟地址空间。
- **核心不变量与配置**：
  - **基址恒定，永不搬家**：一旦保留，`base_` 指针在整条协程生命周期内永不变更，所有裸指针（含 FFI 传出地址）永不失效。
  - **按需物理提交**：64 位系统下物理页（RSS）按 4KB 缺页惰性分配，空闲协程物理内存开销接近 0。
  - **每协程容量可配置**：`Coroutine` 直接持有 `Utility::VirtualStack scratch_stack` 与 `Utility::VirtualStack frame_stack`，`CoroutinePool::create(scratch_reserve, frame_reserve)` 支持每协程独立配置预留容量（默认 `16 MiB`），保持 `CORE_SPEC.md` 单参 `#new(proto)` 向后兼容，为未来语言级 `#new` 栈容量选项预留接口；`Coroutine::release_resources()` 立即释放两根 `VirtualStack`。

### 决策 2：统一 `Runtime::Value` 为 `{ shape_addr, ptr }`，删除 `lang_rt_scratch_base`

将 `Runtime::Value` 统一为 16 字节透明 POD（仍由双寄存器传递/返回，同步更新 `ADR-0002` 与 `AotBridge`）：

```cpp
struct Value {
    uint64_t shape_addr = 0; // const ShapeLayout*
    uint8_t* ptr = nullptr;  // 直接数据指针（scratch_stack / .rodata / frame_stack / 栈槽）

    const ShapeLayout* shape() const noexcept {
        return reinterpret_cast<const ShapeLayout*>(shape_addr);
    }
};
```

- **消除 `lang_rt_scratch_base` 与字面量拷贝**：
  - 彻底删除 `lang_rt_scratch_base`（AOT 直接 `extractvalue %LangVal, 1` 得到 `ptr` 并原生 `load`）；
  - `.rodata` 常量（`RawBytes` / 常量 `StructVal`）直接构造成 `Value{shape_addr, rodata_ptr}`，零 `scratch_push`；
  - `RuntimeContext::bytes(val)` / `as<T>(val)` 直接读取 `val.ptr`，解释器 `Evaluator.cpp` 与 AOT 共享同一实现，天然同步。

### 决策 3：`OpenFrame` 迁移至 `frame_stack` 与动/静合一 `FrameDesc`

每条 `Coroutine` 持有独立的 `Utility::VirtualStack frame_stack`（与 `scratch_stack` 分离，避免表达式短命临时值穿插打断帧槽位布局）与紧凑的 `std::vector<FrameDesc> frames`：

1. **纯 Bump 分配，不做 `#drop` 尾部特殊回收**：
   - `allocate` / `allocate_val` 仅在 `frame_stack` 上按对齐推进 `sp_`；
   - `#drop(ptr)` 仅移除槽位元数据与绑定关系，不做 LIFO 尾部特判；
   - 长循环内存回收由 `#block` 边界自然承担（`pop_frame()` 时 O(1) 将 `frame_stack.reset(saved_sp)`）；不包 `#block` 的循环即允许用户在当前帧持续开辟空间。
2. **开放帧 ZST 唯一地址，闭合后消除**：
   - 为满足 `CORE_SPEC.md` §3.2 / §4 中 `#bind(sym, ptr)` / `#touch(ptr)` / `#drop(ptr)` 依靠 `ptr.addr` 唯一区分直接子槽的语义，开放帧内为 `size == 0` 的 ZST 槽位步进 **1 字节**地址；
   - `close_into` 闭合为结构体时，ZST 字段仍严格按 `size == 0` 排布，不影响闭合结构体大小与 FFI 布局。
3. **动态帧 `FrameDesc` 内部状态与懒 `live_shape`**：
   - **共性头部**：`uint8_t* base_ptr`、`uint8_t* saved_sp`、`FrameDesc* parent`、`FrameDesc* active_child`、`bool is_static`。
   - **动态帧元数据（`!is_static`）**：
     - 紧凑值类型槽表 `std::vector<SlotMeta> slots`（每项 32B POD：`{ addr, shape_addr, sym, mutability, state }`，数据字节全在 `frame_stack`，零 `unique_ptr<FrameSlot>` / `vector<uint8_t>` 堆分配）；
     - 按需索引 `addr_to_idx` 与 `sym_to_idx`（小帧 `<= 8` 槽直接线性扫 `slots`，超过阈值启用 `std::unordered_map` 保证大帧 O(1) 访问）；
     - 绑定顺序 `std::vector<SymbolId> bind_order`（保证 `close_into` 严格按绑定顺序闭合 `Live` 槽）；
     - **懒同步 `live_shape`**：`ShapeLayout live_shape` + `live_entries_` + `live_buckets_`（`count > 8` 时 `FieldMapInline::build_view` 自动构建开地址哈希桶）+ `bool shape_dirty`。仅在 `#this` / `#coro_root_frame` 被实际暴露且 `shape_dirty == true` 时刷新。
4. **静态帧 `FrameDesc` 与闭合前后 `Shape` 区分**：
   - **静态帧元数据（`is_static == true`）**：仅需 `{ base_ptr, saved_sp, parent, active_child, const ShapeLayout* open_shape }`（零 `slots`、零 `unordered_map`、零 `sync_live_shape`）。
   - **闭合前（开放帧）与闭合后（fallthrough 结构体）严格区分**：
     - 开放期 `FrameDesc::open_shape` 指向编译期 `.rodata` 的**开放帧 `ShapeLayout`**（包含全部局部槽位、注入槽如 `__parent` 及未 `#drop` 临时槽，偏移相对于 `base_ptr`）；
     - fallthrough 闭合后产出的结构体使用编译期 `.rodata` 的**紧凑闭合 `ShapeLayout`**（由 `StaticFallthroughPlan` 按 `bind_order` 剔除 `#drop` 与未绑定槽并登记进 `ShapeArena`）。二者为独立的 `.rodata` 常量。

### 决策 4：静态帧与 `OpenFrame` 统一及 LLVM 优化策略

- **动/静统一调用边界**：
  - 静态帧进入 `#block` 时直接在 `coro->frame_stack` 上 bump `layout.body_size` 字节并压入只读 `FrameDesc`，退出时弹出并回退 `sp_`；
  - 帧内已知字段通过编译期常量偏移 `base_ptr + off` 访问（或经 `PureOps` + LLVM `-O2` 常量折叠）；
  - 静态帧内调用动态子帧、黑盒 FFI 或 `RuntimeIntrinsic` 时，`rt.current_frame()` 透明返回 `PointerLayout{base_ptr, open_shape, 1}`，**取消 `transitive_from_child` 连坐限制**。
- **LLVM 寄存器优化策略（先统一，再实测）**：
  - 不预先为“纯叶子静态帧”维护独立的 C 栈 `alloca` 双轨路径；先统一落盘到 `frame_stack`，配合 `noalias` / 内存属性将寄存器提升与载荷消除交给 LLVM `-O2`（GVN / DSE / LICM）；
  - 后续以 `-O2` 实测 IR 为准，仅在确实发现热点纯循环因别名分析受阻时再做定向优化。

---

## 3. 实施路径规划（3 个独立可测 PR）

### PR 1：`utility/VirtualStack` + 删除 `ScratchStack` + 统一 `Runtime::Value{shape_addr, ptr}`
- **目标**：建立跨平台 `VirtualStack` 基础设施，完成临时栈 `mmap` 化与 `Value` 裸指针统一。
- **核心改动**：
  - 新增 `compiler/utility/VirtualStack.{h,cpp}`（POSIX `mmap` + guard page / Windows `VirtualAlloc`）及单测 `test_virtual_stack`；
  - 删除 `ScratchStack` 封装，`Coroutine` 直接持有 `Utility::VirtualStack scratch_stack`，`CoroutinePool::create` 支持配置预留容量；
  - `Runtime::Value` 改为 `{ uint64_t shape_addr, uint8_t* ptr }`，同步更新 `Shape.h`、`Runtime.{h,cpp}`、`Evaluator.cpp`、`AotBridge.{h,cpp}`、`LlvmBackend.cpp`、`LlvmConstTable.cpp`、`LlvmStaticFrame.cpp`、`LlvmIntrinsics.cpp`；
  - 删除 `lang_rt_scratch_base`，`.rodata` 常量直接零拷贝构造 `Value`。
- **验收标准**：
  - `scripts/check_arch.py` 4/4 通过，`test_virtual_stack` + 全套 C++ 单测 + 解释器 E2E + LLVM AOT ELF 执行全通过；
  - IR 断言 `lang_rt_scratch_base` 调用数为 0，记录 `bench_loop` / `bench_calls` 前后耗时对比。

### PR 2：`OpenFrame` 迁移至 `frame_stack` + `FrameDesc` + 懒 `live_shape`
- **目标**：消除动态帧的每槽堆分配与高频全量 `sync_live_shape()`，建立统一的连续 `OpenFrame` 内存模型。
- **核心改动**：
  - `Coroutine` 新增 `Utility::VirtualStack frame_stack`，`ConstructingFrame` 重构为 `FrameDesc`（纯 bump 分配、值类型 `SlotMeta`、小帧线性扫 / 大帧 `unordered_map`、开放帧 ZST 1B 步进 + 闭合消除、懒同步 `live_shape`）；
  - 同步更新 `FrameStack.{h,cpp}`、`Runtime.cpp`、`Evaluator.cpp`、`AotBridge.cpp`；
  - 补齐 ZST 多槽位 `#bind`/`#touch`/`#drop`、大帧哈希查找、`#block` 循环内存恒定性单测。
- **验收标准**：
  - 解释器与 AOT 全套测试 100% 通过；
  - 实测记录 `bench_loop` / `bench_calls` 动态帧耗时下降幅度。

### PR 3：静态帧与 `OpenFrame` 统一 + 解除 `transitive_from_child`（实施规范见 `std/design/rfcs/002-unified-frame-stack-and-return-protocol.md`）
- **目标**：打通静态帧与 `current_frame()` 的统一运行期视图，取消子帧动态连坐父帧限制，统一 `dst_ptr` 返回协议与两阶段原地闭合。
- **核心改动**：
  - 静态帧统一在 `coro->frame_stack` 栈顶分配并压入 `FrameDesc{StaticFrame{base, saved_sp, &rodata_open_shape}}`，开放帧使用真实 `open_shape.size`，退帧统一复用 `pop_frame()`；
  - 动/静 4 种父子组合统一采用单参数 `uint8_t* dst_ptr` 返回协议与两阶段原地闭合算法，移除 `#deref(#block)` 特判；
  - 更新 `static_analysis.dl` 与 `StaticAnalysis.{h,cpp}`：移除 `transitive_from_child` 连坐规则，新增跨帧 `#drop` 守卫，解耦开放静态性（`static_frame`）与闭合静态性（`frame_eval_shape`），并统一 `StaticAnonSlot`（覆盖 `#block`/`#allocate`/`#allocate_val`）。
- **实测结果（LLVM AOT `-O2`，5 次运行）**：
  - `bench_loop`：`158.05 ms` avg / `156.38 ms` min（PR 2 基线 `143.98 ms` / `142.31 ms`）；
  - `bench_calls`：`453.17 ms` avg / `450.91 ms` min（PR 2 基线 `408.55 ms` / `405.04 ms`）；
  - `bench_mem_struct`：`85.43 ms` avg / `84.69 ms` min。
- **后续衔接**：
  - PR 3 合入后解封 [#76](https://github.com/reverSilly/Lang/issues/76)（Core AST 常量传播与 `:=` 死分支剪枝），并在其后推进 [#75](https://github.com/reverSilly/Lang/issues/75)（1-CFA / FunctionSpecialization）。
