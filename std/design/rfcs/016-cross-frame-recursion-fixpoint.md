# RFC-016: 跨帧递归不动点与特化体发射

* **状态**: Proposed
* **关联分支**: 待从 `feat/rfc-015-static-lookup-and-sret`（`618287f`）收尾后切出，或按需独立开分支
* **前置背景**: RFC-014（Online PE）、RFC-015（跨帧 `.sym` 寻址折叠、`pointer_shape` `sret` 与静态访存消除；Slice D 暂缓）

## 1. 背景与现状指标

在 `618287f`（[`can_unroll_rec`](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstPropAnalyzer.h#L205-L220) 为 `opt.pe` 补上按栈帧 `kMaxUnrollSteps` 局部上限）之后，`opt.pe` 在 `tests/benchmarks/bench_calls.lang` 上不再因 `fib(12)` 烧光 `10,000,000` 步而整轮回滚：

* **修复前（`248e297`）**：
  * `opt.pe`：`4,520.2 ms`、`visits=10,000,000`、`exhausted=1`（整轮丢弃，连同 `while` 循环与全部 `fn_lookup_sym` 折叠结果一并回滚）
  * `opt.rewrite`：`dead_slots=2, dead_binds=0, dead_writes=0`
  * `bench_calls` 运行耗时：`2,751.8 ms`（`run_bench.py`）；`cnt_wrap` 计数：`deref=10,047,193`, `block_fn=1,183,936`, `write=101,160`, `bind=2,077,918`
* **修复后（`618287f`）**：
  * `opt.pe`：`630.7 ms`、`visits=1,384,285`、`rejected=12`、`exhausted=0`
  * `opt.rewrite`：`dead_slots=1,788, dead_binds=833, dead_writes=54`
  * `scripts/run_bench.py`（5 次中位数）：
    * `empty`：`0.340 ms`
    * `bench_loop`：`0.503 ms`（`24.7x` vs C++ `0.0203 ms`）
    * `bench_calls`：**`523.736 ms`**（`Wall 528.60 ms`，`157,218x` vs C++ `0.0033 ms`）
    * `bench_mem_struct`：`98.246 ms`
  * `cnt_wrap` 计数：`deref=2,271,590`, `block_fn=263,384`, `write=23,456`, `bind=527,842`, `push_sf=10,802`

拆解 `bench_calls` 剩下的 `523.7 ms`：

* `bc_loop` 单独运行（跳过 `fib(12)`）：`~58 ms`，`deref=78,249`, `block_fn=5,405`, `write=0`, `push_sf=10,806`（`fn_lookup_sym` 已折掉，但 `norm2_bound` / `apply_twice` 仍未完全静态帧化）。
* `fib(12)` 贡献了剩余约 **`~465 ms`**，并包揽了全部 `write=23,456` 和 `block_fn=257,979`、`deref=2,193,341`。
* `bc_full_fix.ll`（`64,982` 行）：`lang_proto_=254`, `lang_sf_proto_=2`, `write_sites=16`（集中在 7 个 `lang_proto_*`）。
* `SIGPROF` 采样（`bc_full_fix`）：100% 耗在动态帧运行时——`DynamicFrame::append_slot`（`12.3%`）、`ShapeArena::intern_shape`（`11.3%`）、`VirtualStack::push`（`8.7%`）、`DynamicFrame::bind`（`6.7%`）、`Coroutine::find_slot_in_chain`（`5.6%`）、`lang_bc_field`（`5.1%`）、`FrameDesc::frame_pointer`（`4.1%`）、`DynamicFrame::drop_direct`（`3.6%`）、`lang_rt_this`（`3.1%`）。

### 诊断定位出的真实拦截点

对 `618287f` 加诊断统计 `[unroll_rej]` / `[xrec_hit]` / `[xrec_exit]` / `[rw_cmp]` 后确认：

1. `eval_block` 的 `hit_rec` 为 **0 次**；
2. 全部 12 次 `[unroll_rej]` 都撞在同一个原型上——[lib/std/syntax/raii.lang:118](file:///home/antigravity/reverSilly/Lang/lib/std/syntax/raii.lang#L118) 的 **`p_raii_apply_body`**（`rec=11 → 1`, `steps=1085..1167`, `depth=40 → 0`）；
3. 另一处高频跨帧递归是结构体的递归销毁器 `__destroy`（`orig(blk=18, wrt=2, ev=3, br=4)`）；
4. 对照实验（在 [AstConstProp.cpp:874-890](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L874-L890) 对 widened `rw` 调用 `finish_specialize`）只让 `bench_calls` 从 `562.8 ms` 降到 `519.7 ms`、`block_fn` 仅少 `1,396`，**`write` 仍停在 `23,456`**——因为 `fib_step` 作为数据经 `self := $.req.self` 传递，最外层调用点替换后，第 2~465 次递归仍跳回原始未特化的 `fib_step` `AstProtoVal`。

---

## 2. 概念澄清：同帧 vs 跨帧，以及 `#block` 的输入语义

1. **为什么区分“同帧”和“跨帧”（表现为是否穿过 `#block`）**
   * Lang Core 没有“函数”原语，所有 Layer 1 函数调用都表现为 `#block`。
   * **同帧递归（未穿过 `#block`，运行期等价于循环）**：始终在同一张 `FrameEnv` 上原地改写，栈长度固定，不动点可以直接用 `join_loop_stacks(iter_in, back_acc)` 合并 `FrameStack`，自引用是当前帧中不可变的 `LoopBinding` 符号。
   * **跨帧递归（穿过 `#block`，运行期等价于递归函数调用）**：每次递归都会 `push` 新帧（深度 `N → N+1 → ...`），无法对 `FrameStack` 直接合并，不动点必须建立在**入口抽象状态摘要 → 返回值抽象形状**上。

2. **`#block` 的入口状态与 `rec_call_frame` 命名澄清**
   * **`#block` 本身不和调用方帧的绑定产生任何关联，只通过 seed 接收外部信息。**
   * 当前 [AstConstPropAnalyzer.h:163](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstPropAnalyzer.h#L163) 的 `ActiveProto::rec_call_frame` 混用了两件语义不同的东西：
     * 在 [`eval_block`](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L504-L509) 中，它存的是 `make_child(false, nullptr)` 造出来的**新 `#block` 帧（即 seeds 入口表）**；`run_block_iter`（[AstConstProp.cpp:557-559](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L557-L559)）保留 `saved_fs` 并调 `weaken_all_mut`，仅用于解析指针 seed（如 `__parent`）指向的外层可变槽位。
     * 在 [`eval_ast_proto_body`](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L841-L845) 的 `hit_cross_frame_rec` 分支中，它存的是 `#evaluate` 所在调用方的 `fs.cur()`——因为 `#evaluate` 不开新帧，直接借用当前帧当作自己的参数表。

3. **现有跨帧不动点缺口**
   * [`eval_block`](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L553-L630) 已有一版 `kMaxRetShapeIters = 4` 的摘要迭代，但在 `run_block_iter` 中未传 `source`、[AstConstProp.cpp:693](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L693) 又被 `!blk_act.hit_rec` 阻断，**只算摘要、不发射特化体**。
   * [`eval_ast_proto_body`](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L837-L850) 的 `hit_cross_frame_rec` 分支既不做多轮不动点迭代，也在 [AstConstProp.cpp:880-889](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L880-L889) 丢弃 `rw.residual`；[AstConstProp.cpp:936](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L936) 的 [`recursive_version`](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L957-L984) 明确写死了 `!act.hit_cross_frame_rec && binding != nullptr`。
   * Layer 1 所有函数调用共用同一个 `p_raii_apply_body` 原型，按 `body` 指针判递归会把不相关调用混为一个环，拦住了 `fib_step` 自身的不动点。

---

## 3. 设计原则

1. **不靠强行 CTFE 掩盖问题**：目标不是把 `fib(12)` 展开成常量 `144`，而是做到**展开至预算上限 → 求跨帧不动点 → 发射特化后的自递归体**，让函数体内部不依赖递归变量的 `fn_lookup_sym` / `p_smart_bind` 等全部静态折叠。
2. **不新增 Core AST 原语**：保持 `compiler/ast/Ast.h` 原语集合不变。
3. **健全性优先（保守摘要）**：
   * 不动点发射 pass 中，任何可能随递归变化的种子或可达可变外层槽位都必须已拓宽；
   * 仅在能静态证明递归自引用指向同一原型且环境兼容时，才重绑定回边目标；
   * 不弱化现有的 `clobber_current_frame` / `clobber_all_frames` / `clobber_escaped_frames`。
4. **先减法 / 语义对齐，再加发射能力**：拆分独立可验证的切片，不混改 RFC-015 Slice D（`SymbolicSlot` 重构）。

---

## 4. 方案设计

### 4.1 切片 1：拆分/明确 `ActiveProto` 的跨帧入口摘要表示

* **目标**：消除 `rec_call_frame` 的命名与语义混淆，为后续跨帧不动点与发射建立干净状态。
* **改动**：
  * `#block` 路径仅记录 seeds 入口摘要（`rec_seeds` 或等价语义字段），不再概念上绑定“调用方帧”；指针 seed 指向的外层可变状态仍按现有 `saved_fs.weaken_all_mut` 保守处理。
  * `#evaluate` 路径独立记录 `rec_eval_frame`（`fs.cur()`），仅用于 `hit_cross_frame_rec`。
* **删减**：移除两处共用单一 `rec_call_frame` 字段带来的隐式分支假设。
* **验收**：纯结构清理，全部单测与 `bench_calls` 行为零回归。

### 4.2 切片 2：避免共享调用壳 `p_raii_apply_body` 拦截递归环识别

* **问题**：`bench_calls` 的递归路径为 `p_raii_apply_body` (`#evaluate`) → `fib_step` (`#evaluate`) → 临时 `#block` → `p_raii_apply_body` → `fib_step`。当前 `find_outermost_active(body)` 仅按 `Ast::Expr* body` 匹配，最先命中的总是共享的 `p_raii_apply_body`，导致所有函数共用同一个 `unroll_steps` 计数并在 `rec=11` 级联触发 `hit_cross_frame_rec`。
* **候选策略（实现前二选一）**：
  * **方案 A（推荐，通用）**：在 `ActiveProto` 中对 `#evaluate` 的分发壳区分实际目标原型（例如当 `body` 内部仅转发 `#evaluate(#proto($.__code))` 时，不将不同 `$.__code` 的调用合并为同一递归环，或将 `(body, direct_callee_code)` 纳入递归键匹配）。
  * **方案 B（更激进，需评估对 RAII 语义的影响）**：先让 `opt.pe` 在非递归上下文把 `p_raii_apply_body` 的 `__ro`/`__F`/`__fn_env` 等已知部分彻底内联到调用点生成的新 `#block` 体内，使每个调用点直接显现真正的 `fib_step` 递归结构。
* **边界**：必须保留 `p_raii_break_prep` 的 RAII 析构副作用顺序与逃逸分析结果，不得误判两个不同 `$.__code` 的互递归为无关调用。
* **验收**：在 `bench_calls` 上诊断 `[unroll_rej]`，确认拦截点从共享 `p_raii_apply_body` 下移到真正的递归体（`fib_step` 与 `__destroy`），且 `fib_step` 在不动点中能保住不变字段（如 `req.self`、`__fn_env`）。

### 4.3 切片 3：跨帧递归不动点收敛后的特化体发射（复用 `recursive_version` 模式）

* **目标**：将同帧 [`recursive_version`](file:///home/antigravity/reverSilly/Lang/compiler/opt/AstConstProp.cpp#L957-L984) 的“收敛 → probe 发射”推广到跨帧递归。
* **流程**：
  1. 沿现有 `can_unroll_rec` 预算展开一定层数；
  2. 撞限后进入跨帧不动点迭代（固定轮数上限 `kMaxRetShapeIters`），求得收敛的 `(入口摘要, ret_shape)`；
  3. **仅当收敛且 `pe != nullptr`、`!in_escaped_pass_` 且在预算内**：以收敛后的 `(入口摘要, ret_shape)` 再跑一次 `eval_expr(body, probe_fs, depth, &target->ast)`（发射 pass）；
  4. **回边覆盖校验（soundness gate）**：发射 pass 中遇到的所有同类递归调用，其实际入口状态必须被收敛的入口摘要覆盖（不产生额外 widening），返回值被 `ret_shape` 覆盖；否则丢弃 `body_opt` 并回退原始 `body`；
  5. 通过校验后，用 `clone_version` 分配特化体 `body_opt`（受 `max_residual_nodes` 与 `max_specializations_per_proto` 约束），保留其中已完成折叠的 `#field(#deref(...), sym)` 与已知分支/shape 检查。
* **注意**：发射 pass 对指针 seed 依赖的外层帧仍做 `weaken_all_mut`，避免把递归过程中可能被改写的外层可变槽位误折叠为常量。
* **验收**：
  * 对不依赖 `self` 参数传递的直接跨帧递归 `#block`，`body_opt` 内的 `fn_lookup_sym` 被折叠，且递归回边不再回退原始未特化体；
  * 解释器 vs AOT 差分测试完全一致（含多分支、外层可变槽位修改、未收敛回退、预算拒绝）。

### 4.4 切片 4：递归自引用版本重绑定（含 `self := $.req.self`）

* **问题**：在 `bench_calls.lang` 中，`fib_step` 把自己作为字段装进 `req`（`{ self := $.req.self ; n := ... }`）递归传递。如果发射出的 `body_opt` 内部回边仍指向原始 `fib_step` `AstProtoVal`，第 2~N 次递归还是会掉回慢路径。
* **方案（需先确认切片 2/3 验证结果再细化）**：
  * **直接 `#block(proto, ...)` 递归**：发射 pass 内匹配到当前 `(body, 覆盖于入口摘要)` 的递归 `#block` 调用时，直接将其 `args[0]` 替换为指向 `body_opt` 的占位/自引用 `AstProtoVal`（或在克隆完成后做单次指针回填）。
  * **参数字段携带 `self` 的递归**：仅在**同时满足**以下条件时重写：
    1. 不动点证明 `req.self`（或对应种子/字段）在入口和全部递归回边中恒等于同一个 `target` 原型；
    2. 该 `target` 引用只流入已被证明兼容的调用点，没有以未知方式逃逸（若逃逸则必须保留原始原型，或者只在确认为封闭递归组时把入口和回边一并切到 `body_opt`）；
    3. 遵守 `max_specializations_per_proto` 与 `max_residual_nodes`，防止为同一原型无限克隆。
* **验收**：`bench_calls.lang` 中 `fib_step` 的 `write`（来自 `fn_lookup_sym`）显著下降至接近 0（不再是 `23,456`），同时 `fib(12)` 仍是真正的递归计算（而非强行展开成 `144`）。

---

## 5. 实施顺序与删减清单

| 切片 | 内容 | 删除 / 消除 | 主要涉及文件 |
| --- | --- | --- | --- |
| **1** | 拆分 `rec_call_frame` 为 `#block` seeds 摘要与 `#evaluate` 帧摘要 | 删除两处路径混用单一 `rec_call_frame` 的隐式耦合 | `compiler/opt/AstConstPropAnalyzer.h`, `AstConstProp.cpp` |
| **2** | 穿透共享 `p_raii_apply_body` 调用壳 | 消除共享分发壳造成的假递归拦截 | `compiler/opt/AstConstPropAnalyzer.h`, `AstConstProp.cpp`（视方案 A/B 而定） |
| **3** | 跨帧递归收敛后跑 `probe` 发射 `body_opt`（含覆盖校验） | 消除 `eval_block` / `hit_cross_frame_rec` 收敛后无条件丢弃 `residual` 的缺口，复用 `recursive_version` 模式 | `compiler/opt/AstConstProp.cpp`, `PartialEval.cpp` |
| **4** | 跨帧递归回边版本重绑定（含封闭 `self` 传递场景） | 消除“只特化第 1 次调用、第 2~N 次落回原始体” | `compiler/opt/AstConstProp.cpp`, `PartialEval.cpp` |

> **不在本 RFC 范围**：
> * RFC-015 Slice D（`SymbolicSlot` 删除与子字段 `#drop`/`#move`/`#bind` UB 规范）；
> * `bench_calls.lang` 中 `bc_loop`（`~58 ms`）的 `norm2_bound` / `apply_twice` 静态帧准入；
> * 运行时 `DynamicFrame::append_slot` / `ShapeArena::intern_shape` / `find_slot_in_chain` 微优化。

---

## 6. 风险与验证计划

1. **主要风险**
   * **指针 seed 别名与外层状态**：`#block` 虽只通过 seed 收外部信息，但指针 seed（如 `__parent`）仍可读写外层帧；发射 pass 若漏掉 `weaken_all_mut` 或未验证外层可变槽位逃逸，会产生误折叠。
   * **RAII 顺序与析构**：`p_raii_apply_body` 调用了 `p_raii_break_prep`；若切片 2 改动不当，可能改变局部变量析构时机或漏掉 `#drop`。
   * **`__destroy` 递归销毁器**：诊断显示它是除 `p_raii_apply_body` 外的另一处高频跨帧递归，需确认切片 3 不会在它上面触发代码体积膨胀（严格受 `clone_version` 预算控制）。
   * **共享 `AstProtoVal` 原地污染**：绝不能原地修改原 `target->ast`，必须克隆出独立 `body_opt`，避免破坏以不同环境形状调用同一原型的其他调用点。
   * **`bc_loop` 与 `fib_step` 静态帧准入**：即使 `fn_lookup_sym` 全部折掉，若 `lang_sf_proto_` 仍只有 2 个，后续还需单独核对 `static_analysis.dl` 对递归/高阶调用的准入限制。

2. **验证要求（每个切片独立验证）**
   * `python3 scripts/check_arch.py` 全绿；
   * `build-llvm` `ctest --output-on-failure -j` 全绿（含 Layer 1 解释器 vs AOT 差分测试）；`core` / `asan` 由 GitHub Actions 覆盖或按需本地验证；
   * 定向语义回归用例：
     * 直接跨帧递归 `#block`（验证内部 `fn_lookup_sym` 折叠、返回形状收敛与未收敛回退）；
     * `self := $.req.self` 封闭递归 vs `self` 逃逸/被替换（确保逃逸时不误重写）；
     * 含外层可变槽位指针 seed 的跨帧递归（确保外层写入不被误折叠）；
     * 递归原型在两种不同环境形状下被调用（确保 `body_opt` 不污染原原型）；
     * 共享 `p_raii_apply_body` 下多个无关函数交替调用与互递归；
   * 基准验收（`scripts/run_bench.py --build-dir build-llvm --runs 5 --markdown` + `cnt_wrap` + `LANG_PROFILE=1`）：
     * 重点观察 `opt.pe` 耗时与 `exhausted`、`bench_calls` 的 `write` / `block_fn` / `deref` 次数、`lang_proto_` 与 `lang_sf_proto_` 数量及中位耗时。
