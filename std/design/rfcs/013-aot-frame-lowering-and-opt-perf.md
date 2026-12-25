# RFC-013: AOT 帧降级、优化器提速与外部评审整改路线

* **状态**：Draft
* **日期**：2026-12-25
* **基线提交**：`38b7d96`（`feat/rfc-012-constprop-static-frames`，Slice 1 完成后）
* **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0002-aot-value-abi-and-scratch-stack.md`、`std/design/adr/0003-static-shape-rodata-and-embedded-bc.md`、`std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`、`std/design/rfcs/012-constprop-effects-isolation-and-perf.md`

---

## 1. 背景与实测基线（`38b7d96`）

### 1.1 基准数据演进（median of 5 runs）

| Benchmark | `677bddd` (Build / Run) | `8cbd92c` (Build / Run) | `38b7d96` (Build / Run) | C++ `-O2` 参考 |
| :--- | ---: | ---: | ---: | ---: |
| `bench_loop` | 77.6s / 36.64 ms | 53.3s / 22.94 ms | **38.4s / 22.77 ms** | 0.0004 ms |
| `bench_calls` | 59.2s / 659.42 ms | 58.6s / **554.24 ms** | **24.7s** / 650.50 ms | 0.0004 ms |
| `bench_mem_struct` | 48.4s / 248.67 ms | 46.0s / **174.26 ms** | **23.3s** / 187.48 ms | — |

`38b7d96` 通过按 runner 裁剪 `raii.lang`/`ops.lang` 的 `env_val`、清理 `mem.lang` 热路径及移除 [`wrap_env_op`](../../../lib/std/syntax/layer1.lang) 中过早的 `optimize_proto`，把 `bench_loop` 的 pre-opt AST 从 `446 KB`（`unshared > 5,000,000`，`dup/split = 3/116/77`）降到了 `262 KB`（`unshared = 102,439`，`dup/split = 0/0/0`），编译时间下降 28%–58%。

### 1.2 当前静态帧与单态化覆盖率（`38b7d96`，6 轮优化后）

| 指标 | `bench_loop` (`22.77 ms`) | `bench_calls` (`650.50 ms`) |
| :--- | ---: | ---: |
| 全部 `#block` 总数 / 单态 `#block` | `2,567` / `1,604` (62.5%) | `899` / `174` (19.4%) |
| `SA static_frame` 命中率 | **`591 / 2,567` (23.0%)** | **`34 / 899` (3.8%)** |
| `static_frame` 且 `!frame_escaped` | **`591 / 591` (100% of SF)** | **`34 / 34` (100% of SF)** |
| `USER #block` 的 SF 命中率 | `590 / 2,484` (23.8%) | `33 / 851` (3.9%) |
| 全部 `#evaluate` 单态率 | `426 / 728` (58.5%) | `52 / 455` (11.4%) |
| `USER #evaluate` 单态率 | `426 / 679` (62.7%) | `52 / 427` (12.2%) |
| `#branch` 单态分支臂 | `485 / 916` (52.9%) | `152 / 816` (18.6%) |

**结论**：我们距离 C++ 级性能还差好几个数量级，卡点**远不止 `alloca`**——目前 `bench_loop` 仍有 **77.0%** 的 `#block`（`bench_calls` 为 **96.2%**）是动态帧，且 `bench_calls` 有 **87.8%** 的用户 `#evaluate` 仍是非单态派发。

### 1.3 已确认的语义结论与不改动决策

1. **未引用 `mem`（与 `cli`）保留是正确的语义行为**：
   - [`is_dead_slot_op`](../../../compiler/opt/AstConstPropRewriter.cpp) 只检查 `!may_trap_self && slot_access == Op && all_dead(targets)`，并未误判 `#bind(mem, ...)` 有副作用。
   - 真正原因是根帧 `#this` 作为 `__parent` 传入了动态子帧（`fn_lookup_sym` / `p_raii_*`），导致根帧逃逸（[`AstConstProp.cpp:84-90`](../../../compiler/opt/AstConstProp.cpp)）；此时任何未引用槽位都可能经 `__parent` 链被动态子帧访问，不做死绑定消除是 **sound** 的。
   - **独立问题**：虽然 `mem` 绑定本身必须保留，且逃逸的 `StructVal` 不能被当成死代码禁用优化，但当前 [`AstInline.cpp`](../../../compiler/opt/AstInline.cpp) 按 DFS 前序先到先得消耗 `max_added_nodes = 8192`，导致排在根序列前面的 `mem`（以及其他 `StructVal` 定义体）优先抢占预算、饿死后续用户热代码。实测 6 轮内 `mem` 在 `bench_loop` 消耗 `+1,284` 节点、在 `bench_calls` 消耗 `+2,377` 节点，同时 `bench_calls` 在 `r1..r5` 连续撞上 `skip_bud = 81, 44, 161, 269, 194`。
2. **暂不为消除 `#evaluate(#proto(op_raw))` 壳扩展 `CompilerCaps`**：
   - 不向 `capabilities.ast` 新增仅服务于单个 Layer 1 helper 的 `proto_body` 原语。优先解决真正制约运行时与优化器吞吐的结构瓶颈。

---

## 2. 外部评审逐项核实表

| 领域 | 问题点 | 源码位置 | 核实结论 | 归属 |
| :--- | :--- | :--- | :--- | :--- |
| 运行时 | 非 ZST 关帧每次堆分配 `std::vector<uint64_t> tight_offs(n)` | `compiler/runtime/FrameStack.cpp:441` | **属实** | Slice A |
| 运行时 | `try_emit_direct_intrinsic_block` 拒绝 `StaticPlace` seed | `compiler/backend/LlvmIntrinsics.cpp:246` | **驳回（外部评审误判）**：`StaticPlace` 表示 `pointer_shape` 胖指针（`#deref` 后才是 `TypedVal`），而纯标量 intrinsic（`Int/Float/Cast/Cmp`，不含 `AstRuntimeOp`）要求 `raw1/2/4/8`/`f32/f64`，直接传入 `StaticPlace` 本身就是类型不匹配，早退回落 trap/运行期检查是正确的 | Rejected |
| 运行时 | 标量运算/比较发射 `lang_bc_*` 调用而非原生 LLVM IR | `compiler/backend/LlvmIntrinsics.cpp:83` | **驳回（违背 ADR-0003 决策 3）**：`embedded_ops.bc` 已在 `-O2` 前以 `LinkOnlyNeeded` + `InternalLinkage` 链接进模块（`LlvmBackend.cpp:1400-1415`），LLVM `-O2` 会直接内联折叠，手写 IR 会重新引入第二套事实 | Rejected |
| 编译期 | release 构建无条件执行两次 `llvm::verifyModule` | `compiler/backend/LlvmBackend.cpp:1378, 1409` | **属实** | Slice A |
| 优化器 | `DynamicFrame::offset_to_idx` 为 `std::unordered_map` | `compiler/runtime/FrameStack.h:25` | **属实**（每次拷贝复制哈希表） | Slice B |
| 优化器 | `AstConstProp` 频繁全栈深拷贝 `FrameStack` | `compiler/opt/AstConstProp.cpp:232, 389, 626-627` | **属实**（`eval_proto` 入口连续深拷贝两次） | Slice B |
| 优化器 | DAG 一致性闭包 `while (progress)` 全表扫描 `records` | `compiler/opt/AstConstProp.cpp:858-884` | **属实**（应改为 worklist） | Slice B |
| 优化器 | `EscapeSink::record_store` 对标量/常量仍构造 `std::vector<SlotKey>` | `compiler/opt/AstConstPropLattice.cpp:87-103` | **属实** | Slice B |
| 优化器 | `AstConstPropRewriter::rewrite_val` 无条件拷贝 `StructVal` | `compiler/opt/AstConstPropRewriter.cpp:158-167` | **属实**（应改为 CoW） | Slice B |
| 优化器 | `AstInline::compute_scc_origins` 按 `(expr, owner)` 建 `unordered_set`；且 `max_added_nodes` 按 DFS 前序先到先得被排前的 `StructVal` 定义体抢占 | `compiler/opt/AstInline.cpp:101, 297-372` | **属实**（实测 `bench_calls` 连续 5 轮 `skip_bud`） | Slice B |
| 运行时 | 静态帧仍走 C ABI（`lang_rt_push_static_frame` / `lang_rt_pop_frame` / `lang_rt_finish_static_frame_close`），阻断 SROA/Mem2Reg | `compiler/backend/LlvmStaticFrame.cpp:271, 311, 348` | **属实**（C++ 级性能核心卡点） | Slice C |
| 运行时 | 每个 proto 调用都通过 `out_is_break` 内存指针传递并分支，且标量返回值走 `sret` | `compiler/backend/LlvmStaticFrame.cpp:189-195, 327` | **属实** | Slice C |
| 运行时 | `scratch_stack` 的 mark/reset/alloc 经不透明 C ABI 调用 | `compiler/backend/LlvmBackend.cpp:154-180, 331-347` | **属实** | Slice C / Deferred |
| 运行时 | `NoInline` 加在 `lang_bc_field` 上 | `compiler/backend/LlvmBackend.cpp:609-610`, `LlvmStaticFrame.cpp:159` | **部分属实**：仅加在**非 `StaticPlace`（动态 base）**回退路径，不是静态标量主因 | Deferred |
| 运行时 | 动态回退 `push_frame` 每次 `std::make_unique<DynamicFrame>()`、`AotBridge` 闭包包装 | `FrameStack.cpp:481`, `AotBridge.cpp:33, 342-348` | **属实** | Deferred |
| 代码生成 | `TargetMachine` 硬编码 `"generic"` CPU；始终链接 `embedded_ops.bc`；常量返回也调 `lang_rt_scratch_commit` | `LlvmBackend.cpp:191, 1246, 1384-1413` | **属实** | Deferred |
| 分析/工具 | `AstKey.h` 字符串拼接开销；`static_analysis.dl:127` `active_builtin` 规模；`optimize_proto` 每轮新建 `1 MiB` `RuntimeContext` | `AstKey.h`, `StaticAnalysis.cpp:338-349`, `AstConstProp.cpp:846-848`, `CompilerCaps.cpp:622-628` | **属实** | Deferred |

---

## 3. 设计目标与实施切片（含 Design Gate）

总体原则：严格遵守 `AGENTS.md` §1–§4（无兼容胶水、单一事实源、模块边界无环、`ShapeArena` 不混入静态开放帧布局），不做针对特定基准的特判。

---

### Slice A：低风险运行时速赢与释放校验门控（已完成 A1，A2 已驳回）

#### A.1 改动内容
1. **直接删除 `close_frame_two_pass` 中的 `tight_offs`**（`compiler/runtime/FrameStack.cpp:441`）：
   - Pass 1 结束时 `cur_tight` 恰好等于所有字段 `fsz` 之和；Pass 2 逆序遍历 `i = n-1 .. 0` 时，在 `if (fsz > 0)` 内先执行 `cur_tight -= fsz;`，得到的 `dst_ptr + cur_tight` 与 `dst_ptr + tight_offs[i]` 严格相等。无需 `std::vector`，也无需 `stack_buf[16]`，对任意 `n` 均零分配。
2. **`llvm::verifyModule` 门控**（`compiler/backend/LlvmBackend.cpp:1378, 1409`）：
   - 将两处无条件 `llvm::verifyModule` 收进 `#ifndef NDEBUG`（或显式调试选项），减少 release 构建期冗余全模块扫描。

> **已明确不做的事项**：
> - **（ADR-0003 决策 3）** 不将 `LlvmIntrinsics.cpp:83` 的 `lang_bc_*` 调用改回手写 `IRBuilder` 标量指令；`embedded_ops.bc` 已在 `-O2` 前以 `LinkOnlyNeeded` + `InternalLinkage` 链接进模块。
> - **（类型语义）** 不让 `try_emit_direct_intrinsic_block` 接受 `StaticPlace` seed：`StaticPlace` 是 `pointer_shape` 胖指针（并非被解引用后的标量 `TypedVal`），纯标量 intrinsic 不会接收指针参数，原早退逻辑正确。

#### A.2 Design Gate
- **(a) 删除什么**：彻底删除 `close_frame_two_pass` 中冗余的 `std::vector<uint64_t> tight_offs(n)` 与 Release 期双倍 `verifyModule`。
- **(b) 受影响的全局不变量**：不改变 Core ABI、Soufflé 规则、`ShapeArena` 或 ADR-0003 `embedded_ops.bc` 单一真相源；Pass 2 依赖 `closed_entries` 只读不可变且按 `coff` 升序排列（既有不变量）。
- **(c) 最小独立可测切片**：Slice A1（已完成，`core` 22/22、`llvm` 22/22、`bench_loop` `-10.4%`）。

---

### Slice B：优化器提速与 `AstInline` 预算治理

#### B.1 改动内容
1. **替换 `DynamicFrame::offset_to_idx`（`std::unordered_map`）**（`compiler/runtime/FrameStack.h:25` 及 `FrameStack.cpp` / `AstConstPropInternal.h` / `AstConstPropLattice.cpp`）：
   - 改为扁平有序向量（`std::vector<std::pair<uint64_t, size_t>>` 或与 `entries` 同步的小表；帧槽数极少时线性查找/二分显著快于哈希表，且拷贝只需单次 `memcpy`/vector 拷贝）。
   - *约束*：必须同步更新所有消费点，不保留旧 `offset_to_idx` 字段。
2. **用 `std::shared_ptr<FrameEnv>` CoW 消除 `AstConstProp` 无谓 `FrameStack` 深拷贝**（`compiler/opt/AstConstPropInternal.h:148`, `AstConstProp.cpp:232, 389, 626-627`）：
   - 将 `FrameStack::frames` 从 `std::vector<FrameEnv>` 改为 `std::vector<std::shared_ptr<FrameEnv>>`；拆分只读 `cur()`/`find()` 与写时 `cur_mut()`/`find_mut()`（`use_count() > 1` 时 clone），确保只读访问不误触发 detach。
   - 同步为 `resolve_slot`（`AstConstPropAnalyzer.h:212`，共 5 处调用）标记是否写入，避免跨 `eval_expr` 持有裸 `FrameEnv*` / `AbstractSlot*`。
   - 顺带在 `frame_stacks_equal` / `join_branch_stacks` / `join_loop_stacks` 中增加指针相等短路（`a.frames[i].get() == b.frames[i].get()` 直接跳过整帧）。
   - *已淘汰方案*：纯延迟非递归 `iter_in` 快照（跑完 `body` 前未知是否命中递归，无法回滚）以及持久化 HAMT / undo log（维护复杂度过高，而 CoW 已使未修改外层帧零拷贝）。
3. **DAG 一致性闭包改为 worklist**（`compiler/opt/AstConstProp.cpp:858-884`）：
   - 预构建 `SlotKey -> 引用该槽的站点列表` 反向索引；只有某槽从 dead 转为 live 时才把相关站点重新压入 worklist，将 `O(iters × |AST|)` 降为 `O(|edges|)`。
4. **消除热路径临时容器分配**：
   - `EscapeSink::record_store`（`compiler/opt/AstConstPropLattice.cpp:87-103`）：前置 `if (val.is_const() || val.is_top()) return;` 或检查是否含指针/符号引用，避免每次写入都构造 `std::vector<SlotKey>`。
   - `AstConstPropRewriter::rewrite_val`（`compiler/opt/AstConstPropRewriter.cpp:158-167`）：仅在首个字段发生变更时才惰性拷贝 `Ast::StructVal`（CoW）。
5. **`AstInline` 预算与图遍历治理**（`compiler/opt/AstInline.cpp`）：
   - `compute_scc_origins`（`:98-148`）：用稠密整数 ID 替代 `unordered_map`/`unordered_set` 跑 Tarjan，并按 proto body 缓存直接出边，消除 `visited_by_expr` 按 `(expr, owner)` 的重复遍历。
   - `body_node_count` 与 `clone_map`：复用 scratch buffer，避免每次调用重新分配哈希表。
   - **（已证伪回滚）语法分级 `plan_budget`（Tier 0/1/2 + `body_sz` 升序）**：
     - 在 `bench_mem_struct` / `bench_calls` 实测中，虽然 `skip_bud` 大幅下降（`bl` `r5`: `215→33`；`bc` `r1..r5`: `81/44/161/269/194 → 57/24/73/99/91`），但 **`bench_mem_struct` 运行退化 `+12.5%`（`164.33→184.81 ms`）、`bench_calls` 构建 `+7.5%` / 运行 `+3.8%`（`537.70→558.33 ms`）、`bench_loop` 构建 `+4.0%`（运行 `17.29→17.05 ms`）**。
     - **根因**：(1) Lang 中用户函数/闭包（`{ __env; __code }`）、RAII 析构器（`__destroy`）和 `mem.move`/`mem.drop` 在语法上全是 `ValueExpr(StructVal/AstProtoVal)`，纯语法将之降级到 Tier 2 等价于同时降级几乎所有用户函数与热库方法；(2) `body_sz` 升序让大量 1–10 节点样板桩抢光预算，饿死真正能解锁折叠的中等函数（`bc` `r1`：`fold 334→213`、`br 4→2`）。已回滚该改动。
   - **候选方向（选项 B，暂缓）**：不靠语法猜测，改由上一轮 `AstConstProp` 的 `records[e].visited`（真实从 `root` 可达调用的站点）向 `AstInline` 提供预算优先级信号（需评估是否扩展 `CompilerCaps` 的 `inline_small_protos` 入参）。

#### B.2 Design Gate
- **(a) 删除什么**：`DynamicFrame` 上的 `std::unordered_map<uint64_t, size_t>`、`AstConstProp` 热路径上对未修改外层帧与非递归调用的 `FrameEnv` 深拷贝、DAG 闭包全表重扫、`rewrite_val` 对未变更 `StructVal` 的无条件深拷贝。
- **(b) 受影响的全局不变量**：`FrameStack` 拷贝/移动语义仍须保证 `rebind_views()` 有效且 CoW 分离后不产生跨分支/跨调用串扰；`AstConstProp` 的 `EscapeSink` 与 `DAG consensus` 必须保持完全等价的 soundness；`AstInline` 必须保留对直接递归 SCC 的阻断（RFC-011）。
- **(c) 最小独立可测切片**：按 B1（`offset_to_idx` 扁平化 + `record_store` fast-path + `rewrite_val` CoW + DAG worklist）→ B2（`std::shared_ptr<FrameEnv>` CoW + 指针相等短路）→ B3（`AstInline` 图遍历去重与 `StructVal` 克隆预算策略）依次落地；每步以 `test_ast_const_prop`、`test_ast_inline`、全量 `core`/`llvm` `ctest` 以及 `run_bench.py` 编译时间验证。

---

### Slice C：AOT 后端去间接层——`Prototype` 函数地址化、非逃逸静态帧 `alloca` 与返回协议精简

> **范围说明**：依据第 1.2 节实测（`bench_loop` 静态帧率仅 23.0%、`bench_calls` 仅 3.8% / 用户 `#evaluate` 单态率仅 12.2%），**单靠 `alloca` 不足以达成 C++ 级性能**。本切片的目标是消除静态帧与非单态派发两端的 C ABI / 运行时容器间接层；真正逼近 C++ 性能仍需同步提升静态帧率与单态化率（如 Slice B 解除 `AstInline` 预算饥饿，以及进一步诊断 `bench_loop` 剩余 77% 动态帧与 `bench_calls` 87.8% 非单态 `#evaluate`）。

#### C.0 现状盘点：静态帧内哪些已降级为 LLVM IR？
核对 `compiler/backend/LlvmBackend.cpp:762-990` 与 `LlvmStaticFrame.cpp:257-513`：
- **已直接降级为 LLVM IR / 编译期常量**：
  - `#this`（`StaticPlace{is_frame=true}`，零指令）、`#field(static_place, const_sym)`（编译期偏移步进）、`#allocate`/`#allocate_val`（偏移直存）、`#bind`（常量 `true`）、`#touch`（非 subfield 时常量 `unit`）；
  - `#deref(static_place)`（直接 `load`，`SymbolicFrame` 时 `inttoptr`）、`#write(static_place, rhs)`（直接 `store`）、`#move`/`#drop`（非 subfield 时直接 `load`/空操作）；
  - `#branch`（直接 `icmp ne i8, 0` + `cond br`，常量条件直接折成单臂）；
  - 单态 `#evaluate`/`#branch` 臂：`IntrinsicVal` 直调 `lang_bc_*`（`-O2` 内联），`AstProtoVal` 直调 `@lang_sf_proto_<N>`；
  - 纯标量 `#block`（`try_emit_direct_intrinsic_block`，目前仅因 `StaticPlace` seed 早退而未覆盖静态帧内部分调用，见 Slice A2）。
- **仍跨 C ABI（`lang_rt_*`）的路径**：
  - 静态帧进出：`lang_rt_push_static_frame`、`lang_rt_pop_frame`、`lang_rt_finish_frame_break`、`lang_rt_finish_static_frame_close`；
  - 非单态 `#evaluate`/`#branch` 臂：`lang_rt_eval_proto`（经 `PrototypeArena` + `std::visit` + `std::function`）；
  - 动态 `#block`：`lang_rt_block` / `lang_rt_block_fn`（堆分配 `DynamicFrame`）；
  - 动态 base `#field` / `#deref` / `#write` / `#move` / `#drop` / `#touch`。

#### C.1 核心设计
1. **AOT `Prototype` 直接表示为 `LangAotProtoFn` 函数地址（消除非单态 `#evaluate` 间接层）**：
   - 现状（`AotBridge.cpp:327-385`, `Prototype.h:109-115`）：AOT 中 `AstProtoDesc` / `IntrinsicDesc` 根本不可实例化（直接抛错），但 `lang_rt_proto_from_desc_addr` 仍把 `AotFnDesc` 的 `LangAotProtoFn` 包装进堆分配的 `std::function` + `NativeProto` + `PrototypeArena`；`#evaluate` 需经 `lang_rt_eval_proto` → `aot_try` → `eval_sync_proto` → `PrototypeArena::get` → `std::visit` → `std::function` → `fn(ctx, &is_break)`。
   - 目标：AOT 模式下 `prototype_shape` 直接存 8B `LangAotProtoFn` 裸函数指针（`Value(*)(LangRtCtx*, uint8_t*)`）：
     - `#evaluate(p)` 直接发射单条间接调用 `call %lang_val %p(ptr %ctx, ptr %out_is_break)`；
     - `#proto(desc)` 对 `AotFnDesc` 退化为零开销指针加载（消除 `lang_rt_proto_from_desc_addr` 与缓存查询）；
     - 解释器继续保留 `PrototypeArena` 处理 `AstProto` / `IntrinsicProto`；AOT 中的 `FfiExternDesc` / `FfiBindPtrDesc` 需提供同签名的 trampoline / `libffi` closure 适配（保持统一 ABI）。
2. **非逃逸 `StaticFrame` 直接使用 LLVM `alloca`（替代 `coro.frames` 推/弹）**：
   - 在满足安全前提时，`emit_static_block_placed`（`compiler/backend/LlvmStaticFrame.cpp:257-356`）直接发射：
     ```llvm
     %sf.frame = alloca [body_size x i8], align body_align
     ```
     跳过 `lang_rt_push_static_frame`、`lang_rt_pop_frame`、`lang_rt_finish_frame_break` 和 `lang_rt_finish_static_frame_close`，使 LLVM 的 `SROA` + `Mem2Reg` 可以把帧槽直接提升为 SSA 寄存器。
   - **安全准入条件（必须同时满足，否则回退现有 `lang_rt_push_static_frame`）**：
     1. `!fsum.frame_escaped`（`AstConstProp` 与 `EscapeSink` 均确认帧不逃逸；按第 1.2 节实测，当前 100% 静态帧已满足此条）；
     2. 静态分析（`static_analysis.dl`，遵循 SSOT）确认该帧体内**不会**发生需要访问 `coro.frames` 的操作：无动态 `#block` / 动态 `#evaluate` / 未知调用 / 协程挂起（`#resume`）/ `#caller` / `#in` / 未折掉的 `#this` 指针逃逸；
     3. 若帧可能 fallthrough（非 `always_breaks`），闭合结果可直接由 `closed_shape` 的静态偏移逐字段拷贝到 `dst_ptr`（或标量直接返回），不需要调用 `lang_rt_finish_static_frame_close`。
3. **精简 `out_is_break` 内存往返与标量返回值 `sret`**：
   - 当静态分析证明 `frame_always_breaks_by_id(b_id)` 或 `!proto_may_fallthrough(pid)` 时，不再传递 `ptr %out_is_break`，也不再生成 `store`/`load i8` + 条件分支。
   - 对单标量（如 `i8`/`i64`/指针）的 `break_shape`，`get_or_emit_sf_proto_fn`（`LlvmStaticFrame.cpp:190-195`）直接以 LLVM 标量类型值返回，而非分配 `sret` `alloca`。
4. **热路径 `scratch_stack` 轻量内联**：
   - 在 `LlvmBackend.cpp:154-180` 中，对无逃逸且已知上限的局部临时值优先走 LLVM `alloca`，仅跨调用/动态大小时使用 `scratch_stack`。

#### C.2 Design Gate
- **(a) 删除什么**：AOT 路径上的 `PrototypeArena` / `std::function` / `lang_rt_eval_proto` / `lang_rt_proto_from_desc_addr`（针对 `AotFnDesc`）；符合准入条件的非逃逸静态帧对 `lang_rt_push_static_frame` / `lang_rt_pop_frame` / `lang_rt_finish_frame_break` / `lang_rt_finish_static_frame_close` 的运行期调用；静态已知必 break / 不 fallthrough 路径上的 `out_is_break` 参数与分支；单标量静态帧的 `sret` `alloca`。
- **(b) 受影响的全局不变量**：
  - **SSOT**：`alloca` 准入判定（是否可能接触 `coro.frames`）必须来自 `compiler/analysis/static_analysis.dl`，不得在 `compiler/backend/` 中手写第二套 AST 逃逸遍历（`AGENTS.md` §2）。
  - **`Prototype` 相等性与 FFI**：函数地址化后 `AotFnDesc` 仍满足同源等价；`FfiExtern`/`FfiBindPtr` 若用 closure 须保证生命周期与 `RuntimeContext` 一致且同一 desc 缓存返回同一函数地址。
  - **`ShapeArena` 不变量**：`alloca` 静态帧不分配也不注册 `-24B` 头部，不 intern 到 `ShapeArena`（`AGENTS.md` §4）。
  - **异常/Trap 安全性**：若帧体内部触发 trap（直接 abort/exit，不依赖 C++ 栈展开遍历 `coro.frames`），`alloca` 帧无资源泄漏语义变化；若含 `#destroy` 或动态帧回退，则严格回退 `coro.frames`。
  - **递归/栈深**：`alloca` 只用于有界帧体（且大帧如 `body_size > 阈值` 或非尾递归应有防爆栈保护，或限制在非递归/小帧）。
- **(c) 最小独立可测切片**：
  - **C0**（AOT `Prototype` 直接存 `LangAotProtoFn` + `#evaluate` 间接原生调用，同时加速静态与动态路径，尤其 `bench_calls`）；
  - **C1**（在 `static_analysis.dl` 增加 `sf_needs_runtime_frame` 负条件关系并消费于 `StaticAnalysis.cpp`，对叶子/纯计算静态帧启用 `alloca` + 省掉 `always_breaks` 的 `out_is_break`）；
  - **C2**（标量直接返回替代 `sret` + fallthrough 静态拷贝）。

---

## 4. 延后项（Deferred Backlog）

以下评审项属实但不在 A/B/C 首期范围内，避免范围蔓延：

1. **`LlvmBackend.cpp:609-610` / `LlvmStaticFrame.cpp:159`**：动态 base `lang_bc_field` 的 `NoInline` 属性（待 Slice A/C 完成后，若动态回退路径仍占主导再评估）。
2. **`AotBridge.cpp:33` & `FrameStack.cpp:481`**：`DynamicFrame` 小对象池/freelist、`aot_try` 作用域收敛（注：`std::function` 包装已归入 Slice C0）。
3. **`LlvmBackend.cpp:191, 1246, 1384-1413`**：跳过常量/Unit 的 `lang_rt_scratch_commit`；支持 opt-in `-march=native` / CPU 参数；当模块无 `@lang_bc_*` 引用时跳过解析链接 `embedded_ops.bc`；跨 `emit_llvm` 调用缓存 `TargetMachine` 与解析后的 bitcode。
4. **`AstKey.h` / `StaticAnalysis.cpp:338-349` / `static_analysis.dl:127`**：去字符串化 key 构造、批量/复用 Soufflé tuple 插入、缩小 `active_builtin` 关系物化范围。
5. **`CompilerCaps.cpp:622-628`**：`optimize_proto` 跨轮复用 `RuntimeContext` 与 `VirtualStack`。

---

## 5. 验证与验收标准

每个切片合入前必须通过：
1. `python3 scripts/check_arch.py`（6/6 全绿）；
2. `core`（`build`）与 `llvm`（`build-llvm`）全量 `ctest --output-on-failure` 全绿，零编译警告（`-Wall -Wextra`）；
3. `scripts/run_bench.py --build-dir build-llvm --cxx g++-14 --runs 5 --markdown` 对比 `38b7d96` 基线（记录 Build+Link 与 Run 中位数，若任一项退化需给出根因解释）；
4. 涉及 C++ 热路径的切片，按 `AGENTS.md` §7 完成一次 Subtraction Pass，清理临时状态与冗余分支。

---

## 6. 建议执行顺序

1. **Slice A1（已完成）**（删除 `tight_offs` + `verifyModule` 门控）；
2. **Slice B1 → B2 → B3**（`offset_to_idx` → `std::shared_ptr<FrameEnv>` CoW → DAG worklist 与 `AstInline` 预算治理）→ 压低编译/优化耗时并解除 `bench_calls` 连续 5 轮 `skip_bud` 饥饿；
3. **Slice C0 → C1 → C2**（`Prototype` 函数地址化 → 非逃逸静态帧 `alloca` + 去 `out_is_break` → 标量直接返回替代 `sret`）；并行关注如何把 `static_frame` 率（当前 `23.0%` / `3.8%`）进一步抬高。
