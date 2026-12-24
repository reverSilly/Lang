# RFC-012: ConstProp 效应摘要、逃逸隔离与热路径优化

* **状态**：Draft
* **日期**：2026-12-23
* **基线提交**：`1a016ff`（PR #108 / RFC-011 Slice 1+2 合并后）
* **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/rfcs/009-escape-analysis-and-dead-slot-elimination.md`、`std/design/rfcs/010-constprop-soundness-and-pass-contract.md`、`std/design/rfcs/011-ast-expansion-explosion-and-staged-pe.md`

---

## 1. 实测诊断结论（基于 `1a016ff`）

### 1.1 基准数据对比（`9a52738` → `1a016ff`）

| Benchmark | AOT 编译+链接 | 运行时间 | `analyze` (7×) | `static_analysis` | `llvm.emit(O2)` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `bench_loop` | 52.0s → **94.6s** | 471 ms → **39.2 ms** (12× 快) | 5.26s → **15.82s** | 0.65s → **5.22s** | 8.1s → **25.8s** (34.6 MB IR) |
| `bench_calls` | 42.6s → **83.6s** | 1,166 ms → **598.1 ms** (2× 快) | 3.23s → **28.25s** | 0.48s → 0.68s | 20.5s → **28.8s** |
| `bench_mem_struct` | 40.4s → **63.3s** | 485 ms → **241.6 ms** (2× 快) | 2.28s → **15.43s** | 0.31s → 0.39s | 17.6s → **23.6s** |

`bench_loop` 运行时拆分（`const_init` 仅 **1.30 ms**，主体 **32.44 ms**，C++ `-O2` 参考 `0.0004 ms`）：
- `push_sf=19`、`block=10,357`、`block_fn=4,696`、`eval=4,424`
- `deref=42,707`、`this=52,689`、`alloc_val=30,297`、`bind=31,943`、`drop=12,337`、`move=9,765`、`write=619`

### 1.2 三项关键证伪与根因锁定

1. **已排除的假瓶颈**：`dag_closure` 仅 **1–36 ms**，`collect_protos` 仅 **15–90 ms**，`const_init` 仅 **1.30 ms**。
2. **雪崩根因（`eval_proto` 未知目标 → 全栈 clobber + 全局 `has_unknown_call_` 污染）**：
   - `bench_loop` 在 R1–R6 全程 `unk=0`（`esc=0 ms`，R6 `blocks=3,259`、`sf=39`、`analyze=1.64s`）。
   - 到 R7（`FINAL`）时，`mem.lang` 的 `loop_p` 在 `depth=62, active(132)` 触发 `clobber_current_frame`（`AstConstProp.cpp:663`），清空帧后重跑 `body`；`#evaluate(#deref(#field(#this, sym(loop_p))))` 与 `#evaluate(#proto(#deref(#field(#this, sym(__f)))))` 读到 `Top`/`shaped`，随即命中 `AstConstProp.cpp:709-710`（`has_unknown_call_ = true; fs.clobber_all_frames(&escape);`）。
   - 单次触发导致：`root` 耗时跳 **4.4×**（`1.51s → 6.63s`），`esc` 从 `0 → 3.84s`（重跑 272/272 `escaped_protos_`），`static_frames` 从 **39 → 22**，`blocks` 从 **3,259 → 4,674**，`cp_frames` 4,665 个中 **4,458 个因 layout 失格**（`layout_but_poly=0`）。
   - `bench_calls` 与 `bench_mem_struct` 则在 **R1** 就由同一个 `mem.lang` `loop_p`/`__f` 触发 `AstConstProp.cpp:709-710`。
3. **证伪“`while` 尾递归无穷展开”假设**：
   - 对 `bench_loop` R1–R6 全部克隆记录按 `OriginProtoId` 统计，**Top 6 全部为 `scc=0`（非递归）**：
     - R1：`oid=10947`（`__ro` 2328B 包裹体，33 次 / 2,244 节点）、`oid=4600`（`#break(#evaluate(#proto($#this.__op)))`，70 次 / 490 节点）、`oid=4982`（`__p_cf`，2 次 / 450 节点）、`oid=271`（lookup，31 次 / 217 节点）
     - R2–R3：`oid=6388`（`iops` 24B/528B 包裹体，43/32 次 / 1,333/992 节点）、`oid=7913`（`#break(#deref(#deref($#this.ptr)))`，47 次 / 282 节点）、`oid=1743`/`2079`/`1883`（`is_i64` / `shape` 检查）
     - R4–R6（均触达 `max_added_nodes = 8,192`，`skip_bud` 从 `201 → 702 → 1,646`）：`oid=4600` 从 7 节点膨大到 24 节点后被克隆 **48/86/76 次**（1,152/2,064/1,810 节点）；`oid=10947` 被克隆 **30/41/44 次**（1,200/1,640/1,760 节点）；`oid=2090` 从 7 节点膨大到 46 节点后被克隆 **23/31 次**（1,059/1,159 节点）。
   - 结论：73,360 节点爆炸来自 **`scc=0` 的 stdlib 包裹层（`__ro`/`iops`/`__op`/lookup）在每一轮被 `ConstProp` 折叠出字面量目标后，由 `AstInline` 按调用点全量剥洋葱式克隆**，而不是 `while` 尾递归展开。

---

## 2. 方案 1 修正：直接复用 `FrameEnv`（删除独立 `FrameEffect`）+ 逃逸作用域 Clobber

### 2.1 为什么删除 `FrameEffect`？
`FrameEnv` **本身就是**一套完整的抽象状态/效应表示（`dyn.entries` 记录槽的 offset/sym/shape/state/mut，`slot_vals` 记录抽象值，`has_untracked_layout`/`has_untracked_binds`/`has_external_effect` 记录未知副作用，`join_loop_stacks` / `weaken_mut_slots` 已实现单调合并与放宽）。另建 `FrameEffect` 会成为 **重复 SSOT**（违反 `AGENTS.md` §2），需要在每个 builtin 里双写一套状态维护逻辑。

### 2.2 实测补证：`bench_calls_new` R1 命中的是 `line 593`（跨帧递归），不是 `line 663`
临时插桩确认 `bench_calls_new.ast` R1 中 `clobber_current_frame` 的触发点**全部**是 **`AstConstProp.cpp:593`**（跨帧递归分支），且进入时该帧本身完全干净：
```
[CALL_CLOBBER] line=593 depth=12
[CLOBBER_CUR] fid=127 entries=3 untr=(L=0,B=0)
```
这段代码（`AstConstProp.cpp:585-595`）实际上**已经**在用 `FrameEnv` 做递归合并：
- `outer_act->rec_call_frame` 已经记录并调用 `widen_frame_slots_for_recursion` 合并了每次跨帧递归的 `fs.cur()`；
- 随后却直接调用 `clobber_current_frame(fs.cur())`，把一个只有 3 个槽、完全封闭（`L=0,B=0`）的帧瞬间清空成 `entries=[]`, `L=1, B=1`，直接引发下一条 `#evaluate(#proto($#this.__f))` / `#evaluate($#this.loop_p)` 读取 `Top` → `line 709-710` `clobber_all_frames()` + `has_unknown_call_ = true`。

### 2.3 基于既有 `FrameEnv` 的三处最小改动

1. **把“单遍就地 `clobber_current_frame`”升级为真正的 `FrameEnv` 不动点（`line 578, 593, 663`）**：
   - **明确前提**：在不引入新 effect 机制、也不跑不动点的**单遍就地**模型下，`clobber_current_frame` **是 soundness 必需的，不能直接“少 clobber 几个槽”**。
   - **`line 593`（跨帧递归）**：之所以之前必须 clobber，是因为它没有像 `line 635-660`（同帧循环）那样跑 `FrameEnv` 不动点——在递归回边处偷懒直接炸空 `fs.cur()` 并返回 `Top`。要既 sound 又紧，必须**复用同帧循环那套 `FrameEnv` 不动点（`iter_in` → `body` → `join` 直到 `post-FrameEnv` 稳定）**：
     - 迭代过程中，递归回边暂用当前已知近似（乐观初值 `Bottom` / 当前迭代摘要）；**只有不动点收敛后**才导出最终 `post-FrameEnv` 与 `ExprRecord` 摘要。
     - 若 `body` 内确实 `#drop` 了某个不可变槽，它会在不动点的 `post-FrameEnv` 中自然消失并置 `has_untracked_layout = true`；若未碰触，则自然保留。
     - 仅当不动点发散（超出上限）时，才退回 `clobber_current_frame`。
   - **`line 663`（同帧 4 轮 `!converged`）**：同样不能凭空少 clobber；需先定位 `iter=0..3` 中阻止 `frame_stacks_equal` 收敛的具体字段，修正 widening 使其真正收敛（若仍不收敛则保留 `clobber_current_frame` 兜底）。

2. **将 `clobber_all_frames` 收缩为“按逃逸作用域 clobber”（`clobber_escaped_frames`）**：
   - 在 Lang Core 中，一个帧的槽**只有**以下途径能被未知调用 `eval_proto(unknown)` 修改或 drop：
     - 该帧自身已逃逸（`escape.is_frame_escaped(fid)`）；
     - 该帧作为当前帧（`fid == fs.cur().frame_id`）被隐式通过 `#this` 访问；
     - 某个未逃逸帧内的**单个槽**已逃逸（`escape.is_slot_escaped(k)`）。
   - **Soundness 前提**：`AstConstPropLattice.cpp:95-103` 的 `EscapeSink::record_store` **已经**建立了 `dst_fk -> target_fk` 的跨帧依赖边；实现前需补核 `eval_block` 的 seed 传递路径（`AstConstProp.cpp:323`），并补单测覆盖 “`#this` 经 `__parent` 传给子 `#block`，子 `#block` 内发生未知调用/未知 `#drop`”。
   - **落地评估**：可行性 **高**，完全复用既有 `FrameEnv` + `EscapeSink`，零新增平行数据结构，不改动 `StaticAnalysis` / `LlvmBackend` 接口。

---

## 3. 方案 2 落地可行性分析：隔离 `has_unknown_call_` 全局表污染

### 3.1 现状问题（`AstConstProp.cpp:104-116`）
当前只要 `has_unknown_call_ == true`，`Analyzer::run` 就：
1. 对 `escaped_protos_` 中全部 proto（`bench_loop` R7 为 272 个）创建 `has_untracked_layout = true; has_untracked_binds = true;` 的空 `Top` 帧重跑；
2. 直接写入**同一张** `records` 表，通过 `record_expr` 的 `join_values` 把 `Top`/`incomplete` 合并进本来只由已知直接调用点访问的共享摘要；
3. 随后导出到 `ConstPropAnalysis::exprs` → `StaticAnalysis` → `LlvmBackend`。

### 3.2 可行方案（两步走）

- **步骤 2A（必须先做，依赖方案 1）**：一旦方案 1 消除 `mem.lang` 的 `loop_p`/`__f` 假性 `unk=1`，`bench_loop` 的 R7 和 `bench_calls`/`bench_mem_struct` 大部分 `unk=1` 会直接消失；这是零复杂度的最大收益。
- **步骤 2B（架构隔离，处理真正存在未知间接调用的程序）**：
  - 将 `Analyzer` 中对 `escaped_protos_` 的兜底分析**仅限制在真正可能被未知调用触及的集合**，且把兜底结果写入**独立的 `fallback_records`**（而不是直接覆盖主 `records`）：
    - 若某 `AstProto` 在主分析中**从未以封闭上下文分析过**（死代码/纯回调入口），用 `fallback_records` 填充其 `ExprInfo` 供 `StaticAnalysis`/`Rewrite` 使用（确保 soundness，不漏掉诊断或退化信息）。
    - 若某 `AstProto` 在主分析中**已通过直接调用点分析过**，且其 AST 指针**确实存在于 `escaped_protos_` 中**：仍需考虑未知调用点可能以任意参数调用它 → 这一步**不能**简单丢弃 `Top` 摘要（否则若该共享体同时被直接调用和未知间接调用，`rewrite_ast` 折叠了它就会 unsound！）。
    - **因此，正确的隔离是**：
      - 对于 **未逃逸** 的 proto（`!escaped_protos_.contains(body)`）：完全不受 `has_unknown_call_` 影响。
      - 对于 **已逃逸** 的 proto：只重跑那些**确实可被该未知调用点按 `Shape`/上下文触达**的，而不是只要出现一次 `has_unknown_call_` 就盲跑全部 272 个；并在 `collect_escaped_protos` 中剔除“只作为 `#proto(desc)` 传给直接 `#block`/`#evaluate` 后被折叠消掉的 dead proto”（先收集可达 AST 再统计逃逸）。
  - **关键纠正**：不能“直接屏蔽逃逸 proto 的 `Top` 合并到主表”——那会引入 unsoundness；真正的解法是 **(1) 消除假 `unk=1`（方案 1）** + **(2) 只把真正逃逸且活跃的 proto 纳入保守重分析**（而不是 272 个全跑，包括死掉或未触达的 stdlib）。

---

## 4. 方案 3 探讨：`SpecKey` 特化复用真的可行吗？

用户的质疑非常切中要害：
> “对于一般 proto，`arg_shapes` 是太复杂的，每次调用时的外部环境难以相同。只携带最近 `#block` 的信息？block 中已知的 `__parent` 呢？携带吗？1-cfa？”

直接基于 `bench_loop` 实测数据回答：

### 4.1 关键语义约束：`#evaluate` 不开新帧 vs `#block` 开新帧

在 Lang Core 中：
- **`#block(p, is_mut, sym, val, ...)`** **开新帧**：物理布局、符号集与 seed 值完全由调用点的 seed 列表决定，与调用者帧无关。
- **`#evaluate(p)`** **不开新帧**：直接读写调用者的 `#this`。

这决定了通用 `SpecKey` 对 **`#evaluate` proto** 有三个硬限制，基本不适合做跨调用点复用：
1. **静态帧偏移不可复用**：当前 `LlvmStaticFrame` 将槽字节偏移直接固化在 `@lang_sf_proto_N` 中。即使两个 `#evaluate(p)` 调用点的读集投影完全相同（如 `{ a: i64, b: i64 }`），只要调用者帧里 `a`/`b` 的偏移不同，LLVM 层也无法复用同一份 `@lang_sf_proto_N`；最多只能在 AST/ConstProp 层省一点重复折叠，最终仍要内联回调用者静态帧。
2. **`#bind` 依赖调用者帧的完整符号集**：只要 `p` 对 `#this` 执行 `#bind(sym, ...)`，其返回值（`true`/`false`）与后续语义取决于调用者帧是否**已存在**同名符号，不能只看读集。
3. **`__parent` 动态查找链不可投影**：像 `lookup` 这类沿 `__parent` 逐层查符号的 proto，行为取决于整条父帧链每帧的符号集合，不存在固定叶子读集。

### 4.2 修正后的 `SpecKey` 定位（仅面向 `#block` 入口）

- **对 `#evaluate(p)`**：不做 `SpecKey` 复用；真正解法是剥干净 stdlib 跳板与死分支后直接内联回调用者帧。
- **对 `#block(p, is_mut, seeds...)`**：因为开了新帧，**`SpecKey = (origin_id, is_mut, seed_syms_and_muts, seed_shapes_or_const_protos)`** 才是语义干净、既能复用 AST 又能复用 LLVM `@lang_sf_proto_N` 的键：
  - 若 `p` 为 `op_add` / `op_eq` 等 `#block` body 且多处以 `(i64, i64)` 调用 → 复用 **1 份**特化体（而不是按调用点克隆 40 份，且 1-CFA 反而会错把它们拆成 40 份）。
  - 若 `p` 为 `apply_twice` 且分别以 `fn=inc` / `fn=dbl` 调用 → 按 `seed_const_protos` 自动拆成 **2 份**单态体。
  - 若 seed 含动态未知值或 `__parent` 被捕获且被动态查表 → 直接退回通用版本，不盲目建键膨胀。
- **结论**：Slice 4 仍保持可选；优先完成 Slice 0（查清 R1 仍残留 `oid=10947`/`6388`/`4600` 的原因）与 Slice 1（效应摘要 + 按逃逸 clobber）。

### 4.3 附带：为什么 `bench_loop` R1–R6 的 `oid=4600`/`10947`/`6388` 在重复膨胀？
因为 `AstInline` 目前按 **AST 节点上的 `block_proto_refs_[B] > 1`** 克隆（RFC-011 §3.2）。每当 `ConstProp` 把外层包裹的 `#evaluate(#proto($#this.__op))` 折叠成字面量后，`AstInline` 就把整个体复制到每一个调用点（70–86 份），同时让内层所有子 `#block` 的引用计数再次 `> 1`，下一轮继续复制内层。

**一个值得先验证的问题（留给 Slice 0/1 评估）**：在 `bench_loop` 中，如果 `oid=10947`/`4600`/`6388` 克隆前先用 RFC-011 的 `optimize_proto` 完全剥离，为什么 R1 里 `oid=10947` 还是带着 `struct(size=2328)`、`oid=4600` 还是带着 `#evaluate(#proto($#this.__op))`？这很可能说明 **RFC-011 Slice 2 的 stdlib 预优化本身没有覆盖到位**（比如 `raii.lang` 里某处绕过了 `optimize_proto`，或 `wrap_std_op` 里 `iops`/`__op` 没被完全内联）。

---

## 5. 方案 4 评估：纯工程提速

| 优化项 | 结论 | 依据 |
| :--- | :--- | :--- |
| **`FrameEnv::slot_vals` → 与 `DynamicFrame::entries` 下标对齐的 `std::vector<AbstractSlot>`** | **采纳（低风险高确定性）** | 消除每次槽读写的二次哈希（`offset_to_idx` + `slot_vals.find`），同步简化 `join_frame_env` / `frame_stacks_equal` / `drop_slot`（`swap-and-pop` 必须与 `entries` 同步，封装在 `FrameEnv` 内即可）。 |
| **`eval_builtin` `args` 改用栈上小数组** | **采纳（极小改动）** | 21/22 个 builtin arity ≤ 3（仅 `Block` 变长，可 fallback `vector`），彻底消除每个节点一次 heap alloc。 |
| **`FrameStack` Copy-on-Write（CoW）** | **暂缓，先测再定** | 全仓库仅 **5 处** `FrameStack` 拷贝点（`AstConstProp.cpp:227, 386, 605, 606, 614, 636`）。虽然 `bench_loop` R7 深度达 132 层时拷贝代价显著，但在方案 1 修好 `loop_p` 膨胀/雪崩以及 `slot_vals` 改为 flat vector 后，应**实测拷贝耗时占比**再决定是否引入 CoW（避免过早增加 `shared_ptr` refcount 和解耦复杂度）。 |

---

## 6. 设计门禁（Design Gate）与分阶段路线

| Slice | 范围 | 会删除/替换什么 | 影响的全局不变量 | 最小验收指标 |
| :--- | :--- | :--- | :--- | :--- |
| **Slice 0（已完成）** | 只读核查 `ops.lang` / `raii.lang` / `functions.lang` 与 `optimize_proto` | 无代码改动 | 无 | 已确认 3 个根因：`functions.lang` 未接 `optimize_proto`；`optimize_proto` 将 `params` 标 `Top` 触发 `escape.mark_frame_escaped(0)` 导致 `__ro`/`iops` 删不掉；`p_eval_op`/`p_exec_lookup` 7 节点跳板在每轮膨大并按调用点克隆 |
| **Slice 1（方案 1 核心）** | `AstConstProp.cpp`、`AstConstPropInternal.h`、`AstConstPropBuiltins.cpp`：基于既有 `FrameEnv` 修复 `line 578/593/663` 整帧 clobber + `clobber_escaped_frames` | 移除 `line 593` 无条件 `clobber_current_frame`（以及收缩无差别 `clobber_all_frames`），不引入 `FrameEffect` | 1. RFC-011 §4.2（`#drop` 不可变槽 soundness）；2. 核查 `#this`/`__parent` 在 `EscapeSink` 中的传递边完备性 | `bench_calls` R1 不再在 `fid=127` 触发 `line 593 → 709` 雪崩；`bench_loop` R7 消除全栈 clobber；`ctest` 全通过 + `check_arch.py` OK |
| **Slice 2（方案 4 已确认项）** | `FrameEnv::slot_vals` 改并行 `std::vector<AbstractSlot>` + `eval_builtin` 栈上小数组 | 删除 `unordered_map<uint64_t, AbstractSlot>` | `DynamicFrame::drop_direct` 的 `swap-and-pop` 下标与 `slot_vals` 必须严格同步 | `analyze_ast` 耗时显著下降；重新评估 `FrameStack` CoW 耗时占比 |
| **Slice 3（方案 2 + 膨胀治理）** | 视 Slice 0+1+2 实测结果：决定收紧 `escaped_protos_` 收集范围 / 独立 `fallback_records` / 修复 stdlib 预优化漏点 | 消除全局 `has_unknown_call_` 对未逃逸/不可达 proto 的无差别重跑 | RFC-010 `analyze`/`rewrite` 分离契约与 soundness | 三基准 compile time、IR 体积、`static_frames` 与 runtime 对比表 |
| **Slice 4（可选：`SpecKey` 特化评估）** | 仅当 Slice 3 后仍存在明显的跨调用点克隆膨胀或多态 helper 失格（如 `apply_twice`）时再立项 | — | — | — |

---

## 7. 待对齐的决策问题

1. **Slice 1 中 `eval_proto(unknown)` 的逃逸完备性**：在把 `clobber_all_frames` 收缩为 `clobber_escaped_frames` 前，是否同意先用单测严格覆盖 “`#this` 经 `__parent` 传给子 `#block`，子 `#block` 内发生未知调用/未知 `#drop`” 场景，确认 `EscapeSink` 边完备？
2. **Slice 0**：是否先花几分钟只读核查 `ops.lang` / `raii.lang` 为何 R1 里仍有 `oid=10947`（`__ro` 2328B）、`oid=6388`（`iops`）和 `oid=4600`（`__op`）？这决定了膨胀治理是改 stdlib 预优化还是改 `AstInline`。
3. **实施顺序**：是否按 `Slice 0 → Slice 1 → Slice 2 → Slice 3` 推进？
