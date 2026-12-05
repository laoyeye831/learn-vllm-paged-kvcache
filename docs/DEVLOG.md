# 开发日志

按天记录的开发过程：当天目标、实际产出、遇到的问题、遗留项。保留原始记录的语气与措辞，只修正错别字并补充了少数事后回看才明白的结论。

日志的价值不在「完成了什么」，而在**当时为什么会走错、后来怎么想通的**。这些判断散落在代码注释里不好找，集中在这里。

| 阶段 | 对应内容 | 状态 |
|---|---|---|
| Day 1–2 | 阶段一/二：prefill / decode 原语、分配器、CoW | ✅ 完成 |
| Day 3–5 | 阶段三/四：前缀缓存复用、抢占与重算 | ✅ 完成 |
| Day 6–7 | M2–M5：调度线程、promise 完成通知、Worker 池 | ✅ 完成 |
| — | swap（CPU 换出） | ❌ 放弃，改用重算 |

---

## Day 1

**目标**：完成阶段一的 `prefill()` / decode 过程，并完善 `BlockAllocator` 中的相关函数。

**产出**：基本完成目标。

**遇到的问题**：

- 在 `allocate()` 里错误地挨个 block 判断 `ref_count`，其实直接维护 `free_list_` 更省事，后续也做了相应修改和完善。
- 一开始对 `Request` 结构体内 `slot_mapping` 的理解有误，采取了**历史累积**的策略；后续改为只计算、存储当前待写入 token 的槽号。

**遗留**：需要进一步完成阶段二，修改 decode 逻辑，实现 CoW。

> 事后补充：`slot_mapping` 的语义现在是「本步要写的物理槽」，所以 `append_slot()` 每次都先 `clear()` 再压入唯一槽号。这个坑在 `docs/ARCHITECTURE.md` 的数据结构一节也标了出来。

---

## Day 2

**目标**：完成阶段二的 COW。

**产出**：基本完成目标，并修缮了一些 bug，超额进行了阶段三的探索。

**遇到的问题**：

- 复用过程中的缓存写入与判断尚未完成；decode 中还没有加入「块满后写入缓存」的功能，有待完善。
- 在 `BlockManager` 具体成员函数的设计上有些混乱，还需要对 `Request` 做成员更新。**以后动手之前最好先做相应规划。**

**遗留**：如上所述。

---

## Day 3

**目标**：完成阶段三的缓存复用。

**产出**：基本完成阶段三的任务，对阶段四进行初步理解和探索。

**遇到的问题**：缓存的计算和复用时机出现了构建错误。

**遗留**：对阶段四的抢占逻辑还需加深理解。

---

## Day 4

**目标**：完成阶段四抢占逻辑的初步实现。

**产出**：基本完成了抢占逻辑四小阶段的实现。

**遇到的问题**：

- 小阶段三需要判断「该不该让新请求进来」。在所需块不够时，必须**直接 `break` 而不是 `continue`**。原因在于：如果放过前面装不下的大请求去塞后面能装下的小请求，那个大请求极有可能被一直卡住、永远得不到运行。
- 小阶段四需要执行 `append_token`，要考虑达到 `max_new_tokens` 后退出的问题。

**遗留**：小阶段四还没完善；在一些共享变量上与 AI 给出的方案存在出入；以及所谓的多线程功能是否真的有必要实现。

> 事后补充：这两条都成了代码里的关键设计。`break` 的理由原样写进了 `step()` 阶段三的注释；多线程最终证明是值得的（见 Day 7），因为「批次内并行采样」才让 Worker 池有真实的用武之地。

---

## Day 5

**目标**：完成小阶段四，并构思 GPU 与 CPU 的 SWAP 逻辑。

**产出**：基本完成了全部抢占逻辑以及相关测试，并补充了压力测试，后续可以上高压。

**遇到的问题**：存在一些细小的瑕疵，以及一些边界问题。

**遗留**：swap 逻辑尚未实现；实现后再考虑多线程。

---

## Day 6

**目标**：完成多线程的开发配置，swap 功能可以去除。

**产出**：初步完成了 `run()` 以及相应锁结构的设计。

**遇到的问题**：需要用 promise 以及相关原子变量来判断完成情况，而不是去读队列内容。

**遗留**：

- `run()` 的析构还存在问题：`pending_` 并未被排空，造成线程卡死。
- 还得给 `Scheduler` 自己的线程，不能把生命周期放在用户手里。
- `set_value` 最好在锁外执行，通过向量统一处理。

> 事后补充：这三点分别对应现在的 `abort_all_pending()`、`Scheduler::start()`/`stop()` 内部持有线程、以及 `step()` 里「先收集 `finished`，出锁后统一 `set_value()`」。原因是被唤醒的调用方可能立刻回头调 `add_request()`，在锁内兑现会自己堵自己。

---

## Day 7

**目标**：完成 M2 阶段多线程的主体部分，保证 `run()` 的启动和析构。

**产出**：基本完成 M2、M3、M4、M5，多线程并行圆满完成。

**遇到的问题**：

- Worker 的任务分发与相关变量传输必须通过共享对象实现，为此增加了不少成员对象。
- 主线程和 Worker 线程池的启停顺序也值得思考。

**遗留**：目前给 Worker 线程们实现的还是**静态分配**。一旦某个线程被分到耗时很长的任务，其他线程都会空等，严重浪费计算资源；或者某批次任务量不足时大量 Worker 闲置，同样是浪费。需要改为**动态分发**，采用共享的原子游标。

> 这条已经写进 README 的 Roadmap（「Worker 池改为动态分发」），是下一步最值得做的改动。

---

## Day 8（v0.2.0 → v0.3.0）

**目标**：先完成 v0.2.0 工程清理（运行期配置、动态 Worker 游标、零拷贝 $O(1)$ 增量哈希、`running_mutex_` 锁补齐），再落地 v0.3.0（$O(1)$ 侵入式空闲队列、三态 LRU 淘汰、主动哈希清理与可复现 benchmark）。

**关键设计决策与踩坑记录**：

- **为什么 `blocks_needed_for_prefill` 必须只扣 `ref_count > 0` 的命中块**：初看似乎所有命中块都不消耗空间，但 `ref_count == 0` 的 `CACHED` 空闲块位于空闲链表中，复活时会 `unlink` 并使 `num_free_blocks()` 减 1。如果把它算作 0 成本，准入检查会误判可用空间，导致击穿 watermark 甚至 `prefill` OOM。
- **消除阶段三的双重 `match_prefix`**：阶段三预检与 `prefill()` 原本各算一次前缀哈希，不仅浪费计算还会让指标翻倍；改为阶段三只算一次并通过 `precomputed_match` 传入 `prefill()`。
- **淘汰清理哈希表的 `it->second == block_id` 守卫**：同一段内容若曾被两个物理块登记，淘汰旧块时不能无条件 `erase(hash)`，必须确认当前映射确实指向被淘汰的块。
- **`last_accessed` 的打点时机**：为了保证 LRU 空闲链表中 `CACHED` 后缀的 `last_accessed` 单调不减，必须在块归还为空闲（`push_free_locked`）时刷新时间戳，而不仅仅在分配/复活时。
- **TTFT / TPOT 用步数而非墙钟**：同 seed 下步数指标完全确定，不会被 OS 线程调度噪声淹没，适合做 FIFO vs LRU 的严格 A/B 对照。

---

## Day 9（v0.4.0）

**目标**：移除死枚举 `SWAPPED`、解耦 `schedule()` / `execute()`（`SchedulerOutput`）、落地 Chunked Prefill + Token Budget，并用 benchmark 量化改造前后的 TTFT / ITL p50 / ITL p99 / 吞吐量。

**关键设计决策与踩坑记录**：

- **移除 `SWAPPED`**：vLLM v1 已经在生产架构中移除 CPU Swap，保留死枚举只会增加状态机心智负担；聚焦 Recompute + Chunked Prefill 更贴近现代推理引擎。
- **抢占前置条件修复**：旧版 `preempt()` 断言 `all_tokens.size() == sequence_length`，上线 chunked prefill 后“prefill 到一半”的请求成为常态，该断言必然崩溃。改为断言 `num_computed_tokens <= all_tokens.size()`，抢占时释放物理块并清零 `num_computed_tokens`，已写满登记的块留在 `CACHED` 链表中，恢复时自动通过 `match_prefix()` 续算。
- **防止 `waiting` 队列饥饿**：遵循 vLLM 的 running-first 原则，同时把 `max_num_seqs` 与 `max_num_batched_tokens` 分开控制，并增加可选的 `waiting_token_reserve`（钳制在 `max_num_batched_tokens - 1` 以内，保证 running 队列每步至少推进 1 token 不会死锁）。
- **ITL 模拟基准**：利用 `Scheduler::last_step_scheduled_tokens()` 驱动确定性 step-cost 时钟（`5ms + 0.25ms * tokens`），在 `mixed` 长短混合负载下验证：`budget=128` 时 ITL p99 从 `139.5ms` 降至 `37.0ms`（**-73.5%**），TTFT 仅增 `1.7ms`，吞吐保持在 `99.3%`。

---

## Day 10（v0.4.1）

**目标**：修复 v0.4.0 引入的 TSan 报错（`lock-order-inversion`），让 `Linux / ThreadSanitizer` 任务重新变绿。

**产出**：`Scheduler` 的四把队列锁合并为单把 `state_mutex_`，CI 全绿。

**遇到的坑**：

- **报错本身很反常**：TSan 指认的两条环边都落在 `schedule_locked()` 阶段一的同一处代码（`sched_mutex_` → `pending_mutex_` → `waiting_mutex_`），而它们明明是同一个方向获取的，字面上不可能成环。
- **本地 GCC 11 复现不出来**，GCC 15 才报。换 clang（zig 自带 LLVM 18）后一次复现，并打印互斥量地址才确认：报错环是 `sched_mutex_`（`0x…d2b8`）与 `waiting_mutex_`（`0x…d308`），但 TSan 记录的“先前获取点”指向 `schedule()` 里的 `step_mutex_`——同一个调用点被算成了不同互斥量。

**根因**：`std::mutex` 在 libstdc++ / libc++ 里是「静态初始化 + 平凡析构」，不会调用 `pthread_mutex_init/destroy`。TSan 只能按地址记账，于是**不同测试里栈上先后出现的不同 `Scheduler` 实例**，只要某个成员互斥量恰好落在同一地址，就会被当成同一把锁，把两个各自合法的边拼成一个不存在的环。细粒度锁越多，这种地址别名命中率越高。

**决策**：不靠「全局锁顺序」的纪律，直接把队列锁从 4 把收敛成 1 把（`state_mutex_`）。合并后 `step_mutex_ → state_mutex_ → alloc_mutex_` 是唯一路径，不存在反向边；即使 TSan 把不同实例的锁按地址混为一谈，`state_mutex_` 撞上的也只是另一把 `state_mutex_`，自环不会报警。顺带把 `preempt()` / `add_request()` / `abort_all_pending()` 的嵌套解锁全部摊平成一次加锁，读起来也更直白。

**验证**：Windows/MSVC 与 WSL GCC 全量 7 个用例通过；WSL clang + TSan 重编 6 个测试二进制，`lock-order-inversion` 告警数为 0（改造前 `scheduler_test` 稳定复现并 `rc=66` 退出）。


---

## Day 11（v0.4.2 Phase 0：指标口径与 chat 子集验证）

**目标**：在铺满 block_size × prefix × 容量矩阵之前，先把**度量口径**修正清楚，并用 `chat` 单 workload 的子集跑一遍，确认指标能给出可解释、可自校验的趋势。这一阶段刻意不出图、不进 CI。

**产出**：`bench/kvcache_bench.cpp` 新增 `--capacity-tokens` / `--watermark-ratio` / `--phase0-sweep`，输出新增 `hit_tok_pct` / `prefill_tok` / `ideal_tok` / `pfill_amp_pct` / `preempted_tok` / `waste_pct` / `block_size` / `capacity_tokens`；核心代码只动 `Scheduler::preempt()` 三行。

### 口径修正：三个原本会给出错误结论的地方

- **「显存碎片率」不能报外部碎片**：PagedAttention 的定义性性质就是消除外部碎片（所有块等大，任何空闲块可装任何 token 位置），该指标恒为 0，换任何配置都是直线。真正随配置变化的是**尾块内部碎片**：`Σ(block_table.size() × bs − num_computed_tokens)`，即每个序列最后一个块没能用满的槽位。这才是 block_size 的代价。
- **块命中率跨 block_size 不可比**：`hit_blocks / query_blocks` 在 bs=8 命中 100 块是 800 token，bs=32 是 3200 token。跨档比较必须用**token 加权**命中率。同档内比较块命中率才有效。
- **抢占「次数」不是代价单位**：抢占一个 4000 token 的请求和 40 token 的请求都只 `+1`。改用**被丢弃的已算 token 数**（`num_computed_tokens` 在 `release()` 前取走），并用 `pfill_amp_pct = Σ实际prefill计算量 / Σprompt长度` 表征真实工作量。

### 两个隐蔽的对照组污染，已修

- **固定 `--blocks` 换 `block_size` 等于偷偷换显存**：`blocks=256` 在 bs=16 是 4096 token 容量，bs=8 只有 2048，结论会反。改为 `--capacity-tokens` 反推 `blocks = capacity / block_size`。
- **绝对块数水位在 bs 变化时占比不同**：`min(watermark, blocks/4)` 在 bs=8 是 0.8%、bs=32 是 3%，等于同时改了安全余量。改用 `--watermark-ratio`。
- 顺带把 `gen_sysprompt` / `gen_chat` / `gen_zipf` 里 `opt.block_size * N` 的初始长度改成常量（96 / 32 / 64，正好等于 bs=16 的旧值）。否则 block_size 扫描时 workload 本身也在变，A/B 是假的。已验证 `--sweep` 与 `--chunked-sweep` 的输出与 README 旧表逐行一致。

### 结果：三条恒等式与两个预期之外

恒等式（全部精确成立，这才是数字可信而非「看起来合理」的依据）：

1. **无抢占 ⇒ `pfill% + hitT% = 100`**：容量 1536 三档分别是 `55.4+44.6` / `57.7+42.3` / `59.7+40.3`。prefill 工作量 = prompt token − 缓存命中 token。
2. **`prefix off` ⇒ `pfill% = 100 + preempted_tok / ideal_tok`**：27 行 `off` 全部两位数对得上（如 `539/7152 = 7.5%` → `107.4%`）。没有缓存时，抬高 prefill 的只可能是重算。
3. **`waste%` 随 block_size 单调、且与缓存无关**：`2.47 / 4.83 / 9.13`（bs=8/16/32），`prefix on` 与 `off` 完全相同。

预期之外的两条，比原假设更有意思：

- **内存越紧，前缀缓存的收益越小，而不是越大**。容量 4096 → 1536 → 1024，命中率 `78.4% → 44.6% → 18.3%`，省下的工作量 `78.4 → 42.6 → 19.7` 个百分点。原先的直觉是「池子越紧，共享块越值钱」，实际是**池子小了根本留不住共享块**，LRU 立刻把它们淘汰掉，缓存退化成纯开销。这也解释了为什么 v0.3.0 的 `--sweep` 表里 chat@24 块的命中率是 0.0。
- **抢占次数由容量决定，不由缓存决定**。`prefix on/off` 在同档容量下逐 seed 抢占次数完全相同（`2/2/3`、`2/1/2`、`0/1/0`）。原因是准入控制本来就**拒绝超额准入**（`block_needed + watermark > num_free` 就 `break`），抢占只在池子被运行中请求精确耗尽时才触发。所以缓存改变的是重算的**代价**（`pfill%`），不是重算的**次数**。想把「缓存降低抢占」当成结论会是错的。

**遗留**：Phase 1 才铺满四维矩阵（含 `mixed` 阴性对照与 5 seed）、出图、写 `docs/BENCHMARKS.md`。当前 Phase 0 已证明口径可用，可以继续。另注：`--watermark-ratio 0` 是**故意的**，水位的作用本就是避免抢占，要观测抢占机制本身就不能给安全余量；宽松档 peak 仅 ~37%，水位取值不影响该档结果。
---

## Day 12（v0.4.3：超额准入 Overcommit）

**目标**：Phase 0 发现「抢占次数在 prefix on/off 下完全相同」，一度以为要靠超额准入（空闲块不足时抢占 running 队尾，而不是把新请求挡回 waiting）把这条对比轴救活。本日实现它，并验证这个假设成立与否。

**产出**：`SchedulerConfig::enable_overcommit`、`preempt()` 改为返回牺牲者并可跳过本步刚准入的请求、新增 `scrub_scheduled()`；bench 增加 `--overcommit on|off`；两个回归测试。默认**关闭**。

### 实现中撞到的两个真问题

- **阶段三抢占会抢到本步已进 batch 的请求**。阶段二为 decode 调用 `append_slot()` 后，请求已在 `output.decode_reqs` 里；阶段三为准入新请求抢占它，`release()` 清空 `block_table` 与 `sequence_length`，随后 `execute_locked()` 仍会对它 `append_token()`——`all_tokens.size() != sequence_length` 导致该 token 不被追加，但 `num_generated_tokens++` 照常，token 流缺一个。修法是抢占后调用 `scrub_scheduled()` 把它从 `decode_reqs` / `prefill_reqs` 里摘掉，并回退对应的 token 计数。`release()` 本身会 `dec_ref` 掉 `append_slot` 刚分配的块，所以不需要额外回滚块表。
- **第一版实现是死代码**。最初用「跳过本步已调度请求」的 skip 集合，结果阶段三永远找不到合法牺牲者：阶段三只在阶段二**没发生**抢占时执行，而这个前提等价于「所有 running 都被调度成功」，于是 skip 集合恰好等于整个 running。表现为 `--overcommit on` 与 `off` 输出逐字节相同。改用「抢占后摘出 batch」而不是「不敢抢」，功能才真正生效。

### 结论：假设被证伪

`chat`、`bs=16`、`watermark=0`、`--max-seqs 8`、3 seed 平均：

| 容量 | prefix | overcommit | 抢占次数 | `pfill%` | 吞吐 (tok/s) |
|---:|---|---|---:|---:|---:|
| 1024 | off | off | 2 | 105.0% | 230 |
| 1024 | off | on | 86 | 319.5% | 98 |
| 1024 | on | off | 2 | 87.6% | 257 |
| 1024 | on | on | 85 | 262.3% | 116 |
| 768 | off | on | 193 | 594.3% | 55 |
| 768 | on | on | 187 | 470.7% | 68 |

- **作为调度策略是负优化**：重算放大率 `87.6% → 262.3%`，吞吐腰斩。池子本来就饱和，多准入不产生容量，只是把「等待」换成「丢弃 + 重算」。
- **作为测量工具也没救活那条轴**：抢占**次数**在 prefix on/off 下依旧相同（85 vs 86、187 vs 193）。再次印证 Phase 0 的判断——次数由块稀缺事件决定，不由缓存决定。
- **它放大的是代价差**：overcommit 下 `594.3 → 470.7`（省 123.6 个百分点），不开时只省 9.6 个百分点。因为重算才是前缀缓存真正兑付的地方。

**决策**：`enable_overcommit` 保留为 opt-in 实验开关，默认关闭。真正该主推的指标是 `pfill%` 而不是抢占计数。同时把「naive 超额准入会劣化 2–3 倍」当作正面结论写进文档——这正是真实调度器必须避免的失败模式，也解释了 vLLM v1 为什么不靠无脑超额准入换吞吐。
---

## Day 13（v0.4.4：统一调度单元 + 自适应准入）

**目标**：落地 vLLM v1 的两条结构改动 ——（1）把 decode 变成"1 token 的 chunk"，彻底消掉 prefill/decode 双分支；（2）把准入的块需求从"整条前缀 + 完整 chunk"压缩到"整条前缀 + 最小可装 chunk"。

### 改动一：统一 `num_scheduled_tokens`

原本卡住的地方：只要"采样即计算"，decode 的待算 token 数就是 0，必须靠 `is_prefill_done()` 判断走哪个分支。真正的解法是把**采样和计算拆开**：

- `commit_sampled_token()` 只把 token 追加进 `all_tokens`，不推进 `num_computed_tokens`；
- 于是 `num_pending_tokens() = all_tokens.size() - num_computed_tokens` 对 decode 天然等于 1；
- 下一步它就是一个 1 token 的 chunk，与 prefill 续算走完全相同的 `prefill_chunk()`。

副产物：
- `Request::num_prompt_tokens` 记录原始 prompt 长度（首次 prefill 固定，抢占重算不覆盖），用于把一次计算按位置拆成 prompt 部分与生成 token 部分；
- `SchedulerOutput` 里 `prefill_reqs` + `decode_reqs` 合并为 `work`（统一的计算清单）+ `sample_reqs`（本步算完后可采样的请求）。`scrub_scheduled()` 只需从这两个列表里删，计数自动一致。

**收益**（同一份 workload 前后对比）：`sysprompt` 24 块 off 的步数 `510 → 477`，`lru+prefix` `307 → 293`；`mixed` 关 chunked 的平均 TTFT `76.7ms → 68.7ms`；ITL p99 与所有命中率不变。原因很直接：**prefill 完成的那一步就能出首 token**，旧代码多花了一步做"预热"。

**踩到的语义连锁**：三个测试和一处不变量断言写死了旧假设「首 token 必定晚于准入一步」，改为 `first_token_step >= admit_step`。这不是放宽检查，而是新模型下 TTFT 真的少一步。

### 改动二：自适应准入

先纠正上一轮的说法：**新准入请求不存在"增量块需求"** —— `block_table` 为空、命中块要重新 `inc_ref`，整个前缀必须一次性落地。真正可压缩的只有本步新算的 chunk。所以 `enable_adaptive_admission` 做的是"装不下时把 chunk 缩到装得下"，而不是"只算 delta"。

实现里踩了一个坑：`shrink_to_fit()` 收缩 `chunk_new` 之后又调 `compute_need(match)` 重算需求，而后者会按预算把 `chunk_new` 重新放大，收缩白做（表现为开关 on/off 输出逐字节相同）。修法是把"给定 chunk 求块数"抽成 `need_for(match, chunk)`，收缩后用 `need_for(match, chunk_new)` 取值。

**结果（chat, bs=16, watermark=0, max-seqs=8, chunked on, budget=128）**：

| 容量 | adaptive | 抢占 | `pfill%` | `hitT%` | 吞吐 |
|---:|---|---:|---:|---:|---:|
| 768 | off | 9 | 97.1% | 12.4% | 231 |
| 768 | on | 26 | 107.3% | 14.1% | 218 |
| 512 | off | 20 | 103.4% | 18.3% | 194 |
| 512 | on | 45 | 116.4% | 21.4% | 183 |
| 384 | off | 27 | 105.0% | 17.8% | 162 |
| 384 | on | 84 | 139.1% | 25.0% | 141 |

它确实"做了它说的事"：步数少了、命中率甚至升高了。但抢占次数翻 2–3 倍，重算把收益吃干净。与 Day 12 的超额准入是同一个教训的低一级版本：**池子装不下工作集时，让工作更早开始只会制造更多待丢弃的工作。**

**决策**：`enable_adaptive_admission` 保留为 opt-in，默认关闭。三条恒等式（`pfill%+hitT%=100`、`off ⇒ pfill%=100+wasted/ideal`、`waste%` 随 bs 单调）在重构后全部保持，偏差 ≤0.04（3 seed 平均的舍入），说明测量口径没有被重构污染。
---

## Day 14（v0.4.5 / 3a：决策输入快照）

**目标**：为流水线化（把 `schedule()` 的决策移出 `state_mutex_`，与 `execute()` 重叠）做准备里风险最低的一步——把"决策依赖哪些状态"从散落在函数体各处的隐式读取，收敛成一份可枚举、可断言的快照。**不改线程模型，行为零变化。**

**产出**：`RequestView` / `ScheduleSnapshot` + `take_snapshot_locked()` + 公开只读 `snapshot()`；`chunk_extra_blocks()` 改为只吃 `RequestView`；新增 `test_sched_snapshot_mirrors_live_state`；ARCHITECTURE 增加「读写集合清单」。

### 为什么先做这一步而不是直接上双缓冲

上一轮讨论里我列了 3b/3c 的三个正确性问题，其中第一个是「双缓冲不是两个 output，是两个 ownership」：CPU 写 buf[1] 时 GPU 正在读 buf[0]，而被共享的可变状态（`num_computed_tokens`、`block_table`、`hash_to_block_`）**必须**拆锁。但拆锁的前提是先知道"到底要保护什么"。当时这个答案是靠通读 `schedule_locked()` 得出的——不可枚举、不可验证，改一行代码就可能漏掉一项。

所以 3a 的定位不是"性能优化"，而是**把隐式依赖变成显式契约**。

### 实现要点

- **时点**：快照在阶段一（清空收件箱）之后、阶段二之前取。此刻收件箱已空、等待队列就绪、running 尚未被本步改动，因此快照精确等于"决策应该看到的状态"。若在函数入口取，收件箱还会继续被 `add_request()` 并入，语义就变了。
- **只读不写**：快照只拷贝标量。块分配、`prefill_chunk()`、抢占仍直接作用于活对象。凡是写之后还要再判断的地方一律重读活值并标注「活值」——`prompt_before/after` 必须读活 `num_computed_tokens`，因为 `prefill_chunk()` 刚推进过它。
- **`chunk_extra_blocks()` 去活化**：签名从 `(const Request&, int)` 改成 `(const RequestView&, int, int block_size)`。这样"一个请求还要几个块"变成纯函数——决策逻辑不再需要活 `Request`，这是 3b 能成立的最小证据。
- **一致性断言**：阶段二用 `assert(req == running_queue_[i])` 钉住"快照与活队列同序"。抢占只从队尾弹出，因此 `i` 之前的元素下标恒等，这个断言在抢占发生后依然成立。

### 校验手段

纯重构最大的风险是"拷贝字段串位"（比如把 `num_prompt_tokens` 拷成 `num_computed_tokens`）——这种 bug 不会让测试报错，只会让后续流水线化时结论错得莫名其妙。所以新增了一个针对性测试：跑若干步后逐字段比对快照与活状态，覆盖 prefill 中途、decode 就绪、被抢占三种形态，并校验 `num_pending()` 的派生定义与 `Request::num_pending_tokens()` 一致。

**验证有效性**：故意把 `num_prompt_tokens` 改成拷 `num_computed_tokens`，测试立刻报 `got 16, want 40`；恢复后全绿。

### 行为不变的证据

- `--sweep`：`sysprompt` 24 块 `477/293/293` 步、`evict 182/173`、`tok/st 2.39/3.90` —— 与重构前逐位相同；
- `--chunked-sweep`：TTFT `68.71 / 699.52 / 109.01 / 67.36`、ITL p99 `139.50 / 13.00 / 21.00 / 37.00` —— 逐位相同；
- `--phase0-sweep`：27 行 `off` 恒等式与 46 行无抢占恒等式全部在 ±0.05 内；
- 全量 7 个测试通过。

### 3b 的入口条件已经清楚了

ARCHITECTURE 的读写集合表暴露了真正的冲突：**②③ 的"读"能被快照覆盖，但它们的"写"与 ④ 的"写"落在同一批对象上**（`num_computed_tokens`、`block_table`、`hash_to_block_`、`running_queue_`）。

也就是说，只做"决策用快照"并不能让 `schedule()` 与 `execute()` 并发——因为 `schedule()` 自己就在改状态。3b 必须先把 `schedule()` 拆成 **纯决策**（只读快照 → 产出计划）与 **提交**（按计划改状态）两段，才能让"决策"这一段跑到锁外去。这正是 Day 12/13 里两次失败（overcommit、adaptive admission 都靠"边决策边改状态"）暴露出的同一个结构问题。

**遗留**：3b 落地时需要注意，`match_prefix()` 读 `hash_to_block_`，而 `execute()` 会通过 `register_block()` 改它——因此纯决策段拿到的命中率可能过期。vLLM 的做法是接受这一点（命中率多算/少算一个块不会破坏正确性，只会影响收益），我们如果要严格，就得给快照带一个 `hash_epoch` 版本号。