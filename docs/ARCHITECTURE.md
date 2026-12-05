# 架构说明

本文档描述代码的组织方式、各模块的职责边界、一次请求的完整数据流，以及调度器的并发与锁纪律。
如果你只想知道「每块代码对应 vLLM 的哪一部分」，直接看 [VLLM_MAPPING.md](VLLM_MAPPING.md)。

## 1. 分层

```mermaid
flowchart TB
    subgraph L3["应用层"]
        DEMO["examples/demo.cpp<br/>tests/*.cpp"]
    end

    subgraph L2["调度层：src/scheduler.cpp"]
        SCH["Scheduler<br/>准入 / 抢占 / 批次组装 / 生命周期"]
        POOL["Worker 池<br/>sample_batch_parallel()"]
    end

    subgraph L1["管理层：src/manager.cpp"]
        BM["BlockManager<br/>前缀哈希注册与匹配、请求释放"]
    end

    subgraph L0["存储层：src/allocator.cpp"]
        BALLOC["BlockAllocator<br/>物理块池 + 引用计数 + 空闲链表"]
    end

    subgraph L05["原语层：src/other.cpp"]
        PRIM["prefill / append_slot / append_token / fork_sequence / fake_sample"]
    end

    DEMO --> SCH
    SCH --> POOL
    SCH --> BM
    SCH --> PRIM
    PRIM --> BM
    PRIM --> BALLOC
    BM --> BALLOC
```

依赖方向严格单向：**上层只通过裸指针 / 引用持有下层**（`BlockManager` 持有 `BlockAllocator*`，`Scheduler` 持有 `BlockManager&`），没有反向回调，也没有 `shared_ptr` 所有权纠缠。所有析构由测试 / demo 的栈作用域负责。

| 文件 | 职责 | 对外暴露 |
|---|---|---|
| `include/kvcache.h` | 全部数据结构与接口声明 | `PhysicalBlock` / `Request` / `ReqState` / `BlockAllocator` / `BlockManager` / `Scheduler` |
| `src/allocator.cpp` | 物理块的分配、释放、引用计数 | `BlockAllocator` 成员函数 |
| `src/manager.cpp` | 链式前缀哈希、缓存表、请求释放 | `BlockManager` 成员函数 |
| `src/other.cpp` | 请求生命周期的原语操作 | `prefill` / `append_slot` / `append_token` / `fork_sequence` / `fake_sample` |
| `src/scheduler.cpp` | 调度循环、抢占、后台线程与 Worker 池 | `Scheduler` 成员函数 |

## 2. 核心数据结构

### 2.1 PhysicalBlock —— 物理块

```cpp
enum class FreeTier : uint8_t { NONE, CLEAN, CACHED };
enum class FreePolicy { FIFO, LRU };

struct PhysicalBlock {
    int block_id;
    int ref_count{0};          // 被多少条序列引用
    uint64_t last_accessed{0}; // 分配/复活/归还为缓存块时的逻辑时钟戳
    uint64_t hash{0};          // 该块在前缀链上的哈希
    bool has_hash{false};      // 是否仍登记在前缀缓存中
    int free_prev{-1};         // 侵入式双向链表前驱（-1 表示无）
    int free_next{-1};         // 侵入式双向链表后继（-1 表示无）
    FreeTier tier{FreeTier::NONE};
};
```

物理块分配统一经由 `BlockManager::allocate_block()` 调用私有 `BlockAllocator::allocate_ex()`（通过 `friend` 约束）。当队首是 `CACHED` 块时，先读出旧 `hash` 再清空 `has_hash`，随后由 `BlockManager::evict_hash_entry()` 主动清理 `hash_to_block_`（带 `it->second == block_id` 守卫防止同内容双块误删），保证哈希表有界（`hash_to_block_.size() <= num_blocks`）。

### 2.2 Request —— 一条推理请求

| 字段 | 含义 |
|---|---|
| `block_table` | 逻辑块号 → 物理块号 |
| `slot_mapping` | 本步要写入的物理槽号（**每步重置，只含当前 token**，不是历史累积） |
| `all_tokens` | prompt + 已生成的 token，用于重算与哈希 |
| `sequence_length` | 当前已落盘 KV 的序列长度（与 `num_computed_tokens` 同步；被抢占后由 `release()` 清零） |
| `num_computed_tokens` | 已完成 prefill/decode KV 计算的 token 数；`< all_tokens.size()` 表示还有 token 待算（prefill 中途或刚采样未算） |
| `num_prompt_tokens` | 原始 prompt 长度，首次 prefill 时固定；抢占重算不覆盖，用于区分 prompt 计算与生成 token 计算 |
| `num_cached_blocks` | `block_table` 开头已命中 / 已注册进缓存的块数 |
| `s` | `WAITING` / `RUNNING` / `FINISHED` / `ABORTED`（v0.4.0 已移除未使用的 `SWAPPED`） |
| `max_new_tokens` / `num_generated_tokens` | 生成长度预算与实际进度（调度与终止条件） |

> `slot_mapping` 的语义在 Day 1 曾走过弯路（见 [DEVLOG](DEVLOG.md)）：它表示「**这一步**要写哪几个物理槽」，因此 `append_slot()` 每次都先 `clear()` 再压入唯一的槽号。

### 2.3 前缀哈希链

```
block0_hash = H(SEED,           tokens[0:16])
block1_hash = H(block0_hash,    tokens[16:32])
block2_hash = H(block1_hash,    tokens[32:48])
```

`compute_hash` 是**多项式滚动哈希**（`h = h * 911382629 + token`），把上一块的哈希作为下一块的种子，于是「第 i 块的哈希」天然蕴含了整个前缀。这样：

- 前缀相同 → 逐块命中，直到第一个不同的块为止；
- 从中间某块开始分叉 → 后续哈希全部不同，不会误命中；
- 注册时只需要从 0 号块重新推一遍链，不需要保存中间状态。

## 3. 一次请求的完整流程

```mermaid
sequenceDiagram
    autonumber
    participant U as 调用方
    participant S as Scheduler
    participant M as BlockManager
    participant A as BlockAllocator
    participant W as Worker 池

    U->>S: add_request(req) → future
    Note over S: 进入 inbox_，unfinished++
    S->>S: 阶段一 准入：ceil((prompt+max_new)/16) > total-WATER_MARK ?
    Note over S: 装不下 → ABORTED，future 在锁外 set_value
    S->>M: 阶段三 match_prefix(all_tokens)
    M->>A: inc_ref(命中块) / allocate(未命中块)
    M->>M: register_block() 注册新写满的块
    loop 每个 step
        S->>S: 阶段二 can_append() 否 → preempt()
        S->>A: append_slot()（尾块共享则 CoW）
        S->>W: 阶段四 sample_batch_parallel(batch)
        W-->>S: new_tokens[]
        S->>M: append_token()（块写满则注册哈希）
        Note over S: 达到 max_new_tokens → FINISHED + release()
    end
    S-->>U: future 就绪
```

### `step()` 的两阶段解耦（`schedule()` → `SchedulerOutput` → `execute()`）

v0.4.0 将原来的单体 `step()` 拆分为 `schedule()`（决策）与 `execute(SchedulerOutput&)`（执行）两个公开阶段，`step()` 在同一把 `step_mutex_` 下顺序调用二者：

| 阶段 | 所属函数 | 动作 | 关键点 |
|---|---|---|---|
| ① 准入 | `schedule()` | `inbox_` → `waiting_queue_` | `ceil((N+max_new)/block_size) > num_blocks - watermark` 直接判死；被拒请求标 `ABORTED` 并把 promise 存入 `output.aborted_promises` |
| ② 运行优先 | `schedule()` | 遍历 `running_queue_` | **running 优先**，且**没有 prefill/decode 分支**：每个请求本步算 `num_pending_tokens()` 个 token（decode 恰为 1，见下节），统一走 `prefill_chunk()`；块需求按增量计算（`chunk_extra_blocks()`）；空间不足时抢占队尾（允许抢占 prefill 到一半的请求，释放块并清零 `num_computed_tokens`，已登记满块仍留在 `CACHED` 链中待续算复用） |
| ③ 准入新请求 | `schedule()` | `waiting_queue_` → `running_queue_` | 仅在未抢占时执行，同时受 `max_num_seqs`、剩余 `token_budget` 与块水位约束；支持 `waiting_token_reserve` 防饥饿、`enable_adaptive_admission` 收缩 chunk 与 `enable_overcommit` 抢占腾位 |
| ④ 执行与后处理 | `execute()` | 采样 + 提交 token + 通知 | 锁外并行采样 `sample_reqs`；`commit_sampled_token()` 只登记 token（KV 留到下一步）、释放 `FINISHED` 请求；更新 `last_step_*_tokens` → `step_hook_` → 锁外兑现全部 promise |

### 为什么没有 prefill / decode 分支

采样与计算被拆开：`commit_sampled_token()` 只把 token 追加进 `all_tokens`，不推进 `num_computed_tokens`。于是

```text
num_pending_tokens() = all_tokens.size() - num_computed_tokens
  prefill 未完成 -> 剩余未算 token 数（> 1）
  prefill 已完成 -> 恰为 1（上一步采样、等待算 KV 的 token）
```

decode 因此就是 **1 token 的 chunk**，与分块续算共用 `prefill_chunk()` 与同一套块分配逻辑（vLLM v1 的 `num_scheduled_tokens` 模型）。副作用有两个：prefill 完成的那一步就能产出首 token（TTFT 少一步）；`Request::num_prompt_tokens` 记录原始 prompt 长度，用于把一次计算按位置拆成 prompt 部分与生成 token 部分。`SchedulerOutput` 因此只有一份计算清单 `work` 和一份采样清单 `sample_reqs`。

两个「反直觉」的设计值得单独说明：

**为什么阶段三是 `break` 而不是 `continue`？**
如果放过队首装不下的大请求去塞后面能装下的小请求，那个大请求可能永远等不到足够的连续空间（后来的小请求会不断填充空隙），形成饥饿。`break` 保证等待队列严格按到达顺序准入。

**为什么阶段三要「没抢占才进新请求」？**
发生抢占说明显存已经紧张，此时再放进新请求只会引发连锁抢占，把刚被抢占的请求又挤出去。等下一轮空间释放后再准入，抖动更小。

### 决策输入快照与读写集合（3a）

`schedule_locked()` 现在先取一份 `ScheduleSnapshot`（`take_snapshot_locked()`），把决策所需的只读输入显式拷贝出来：

| 快照字段 | 来源 |
|---|---|
| `block_size` / `watermark` / `chunked` / `token_budget` / `max_num_seqs` / `waiting_reserve` | 配置与 `BlockManager`（本步内不变） |
| `num_blocks` / `num_free_blocks` | `BlockAllocator`（`num_free_blocks` 会被抢占改变，**写后须重读活值**） |
| `cur_step` | `num_steps_` |
| `running_size` / `waiting_size` | 两个队列长度 |
| `running[i]`（`RequestView`） | `all_tokens.size()`、`num_computed_tokens`、`num_prompt_tokens`、`block_table.size()`、尾块 `ref_count`、`admit_step` |
| `waiting` | 等待队列的 `shared_ptr` 拷贝（**仅用于判断有无候选**；出队顺序仍读活队列） |

要点有三条：

1. **快照时点在阶段一结束之后、阶段二开始之前**。此时收件箱已清空、等待队列就绪、running 请求尚未被本步改动，因此它精确等于「决策应该看到的状态」。
2. **快照只做拷贝，不做变更**。块分配、`prefill_chunk()`、抢占仍直接作用于活的 `Request` / `BlockAllocator`。凡是写之后还要再判断的地方一律重读活值并在代码里标注「活值」——例如 `prompt_before/after` 必须读 `req->num_computed_tokens`，因为 `prefill_chunk()` 刚推进过它。
3. **`chunk_extra_blocks()` 改成只吃 `RequestView`**，不再读活 `Request`。这样"一个请求还要几个块"这个判断变成了纯函数，是决策可以与状态分离的直接证据。

**读写集合清单**（流水线化 3b/3c 必须保护的最小集合）：

| 阶段 | 读 | 写 |
|---|---|---|
| ① 收件箱 | `inbox_`、`pending_`、配置 | `inbox_`（清空）、`waiting_queue_`、`pending_`（摘除被拒）、`unfinished` |
| ② running | **快照** + 活 `num_free_blocks` | `running_queue_`（抢占弹尾）、`waiting_queue_`（牺牲者压头）、`num_computed_tokens`、`block_table`、`hash_to_block_`、`num_preemptions_`、`num_preempted_tokens_` |
| ③ 准入 | **快照** + 活 `waiting_queue_` 队首、活 `num_free_blocks`、`match_prefix()`（读 `hash_to_block_` + 块 `ref_count`） | `waiting_queue_`（出队/退回）、`running_queue_`（入队）、同上分配相关 |
| ④ execute | `output` | `all_tokens`、`num_generated_tokens`、`running_queue_`（移除完成者）、`pending_`、`unfinished`、`hash_to_block_` |

结论很清楚：**②③ 的"读"可以被快照覆盖，但"写"与 ④ 的"写"落在同一批对象上**。这就是 3b 必须先解决的冲突——参见 DEVLOG Day 14 的结论。

## 4. 三态模型、LRU 单链与写时复制

```mermaid
stateDiagram-v2
    direction LR
    [*] --> CleanFree: 初始化，ref=0，has_hash=false
    CleanFree --> InUse: allocate_ex()<br/>零缓存损失
    InUse --> Shared: inc_ref()<br/>ref→2+（fork / 前缀命中）
    Shared --> InUse: dec_ref()<br/>ref 回到 1
    InUse --> CleanFree: dec_ref()→0<br/>has_hash=false（LRU push_front）
    InUse --> CachedFree: dec_ref()→0<br/>has_hash=true（LRU push_back）
    CachedFree --> InUse: inc_ref() O(1) 复活<br/>前缀缓存命中
    CachedFree --> InUse: allocate_ex() 淘汰<br/>先清 hash_to_block_ 再复用
```

**一条侵入式双向链表同时表达「优先吃干净块 + 缓存块 LRU 淘汰」**：

```text
head                                                                    tail
[ clean(newest) ... clean(oldest) | cached(oldest) ... cached(newest) ]
  ↑ allocate_ex() 永远从 head 取                  ↑ 只有 clean 耗尽才会淘汰
```

- **LRU 策略**：`CLEAN` 块 `push_front`、`CACHED` 块 `push_back`（并刷新 `last_accessed`），天然保持「clean 前缀 + cached 后缀」单链不变量；`inc_ref()` 复活空闲块直接 `unlink_locked()`，$O(1)$ 摘链。
- **FIFO 策略**：所有空闲块一律 `push_back`，与 LRU 共用同一套链表代码，便于做对照基准实验。

**尾块写入时的三种情况**（`append_slot()`）：

| 条件 | 行为 | 代价 |
|---|---|---|
| `seq_len % block_size == 0` | 新块边界，`allocate_block()` 一个新块追加到 `block_table` | 1 块 |
| 尾块 `ref_count == 1` | 独占，原地写入 | 0 |
| 尾块 `ref_count > 1` | **CoW**：分配新块 → 替换 `block_table` 尾项 → 记录 `record_cow_copy(offset)` → 原块 `dec_ref` | 1 块 + `offset` 个槽位拷贝 |

## 5. 并发模型

```mermaid
flowchart LR
    P1["生产者线程 1<br/>add_request"] --> IN["inbox_<br/>state_mutex_"]
    P2["生产者线程 N<br/>add_request"] --> IN
    IN --> ST["调度线程<br/>run() → step()"]
    ST --> POOL["Worker 池<br/>pool_mutex_ / task_cv_ / done_cv_"]
    ST -->|"锁外 set_value"| FU["调用方 future"]
```

`Scheduler::start()` 一次性拉起 **1 个调度线程 + N 个 Worker**；`stop(drain)` 先停调度线程再停 Worker 池；析构函数调用 `stop(true)`，所以栈对象可以直接用。

### 锁职责表

| 互斥量 | 保护对象 | 备注 |
|---|---|---|
| `state_mutex_` | `inbox_`、`waiting_queue_`、`running_queue_`、`pending_`、`next_arrival_id_` | 唯一的队列锁；`mutable`，供 const 只读访问器加锁 |
| `step_mutex_` | 整个 `step()` | 保证同一时刻只有一个推进者（调度线程 或 测试的 `step()`） |
| `pool_mutex_` | 池状态：`round_`、`remaining_`、`cur_*`、`worker_error_` | 派活与收工都靠它 + 两个条件变量 |
| `task_cv_` / `done_cv_` | 派活 / 收工的等待点 | `round_` 翻牌机制取代「队列 + 哨兵」 |
| `alloc_mutex_` | `free_list_`、`ref_count` | 粒度最细，只保护分配器内部 |
| `step_mutex_` 之外的锁外区 | 采样计算 | 计算不持锁，否则并行退化成串行 |

### 三条铁律

1. **队列只有一把锁**：所有队列与 `pending_` 共用 `state_mutex_`，且它只在 `step_mutex_` 之内获取（`step_mutex_` → `state_mutex_` → `alloc_mutex_`），不存在反向路径，因此不可能出现锁序成环。
2. **promise 只在锁外 `set_value()`**：被唤醒的调用方可能立刻回头调 `add_request()`，若在锁内兑现就会自己堵自己（Day 6 的踩坑记录）。
3. **运行中不可替换回调**：`set_sampler()` / `set_step_hook()` 用 `assert(!started_)` 拦住，因为 Worker 会并发只读这两个 `std::function`。

### Worker 池的派活协议

```mermaid
sequenceDiagram
    participant M as 调度线程 step()
    participant P as pool_mutex_
    participant W as Worker[i]

    M->>P: 重置 next_task_idx_ = 0，remaining_ = N，++round_
    M->>W: task_cv_.notify_all()
    W->>P: wait(round_ != seen)
    W->>W: 锁外 fetch_add(next_task_idx_) 动态抢任务并计算 out[i]
    W->>P: --remaining_，为 0 时 done_cv_.notify_one()
    M->>P: done_cv_.wait(remaining_ == 0)
    Note over M: 检查 worker_error_，有异常则在此重抛
```

- **动态分发（原子游标）**：每个 Worker 在锁外通过 `next_task_idx_.fetch_add(1)` 抢下一个任务下标，遇到长尾慢请求时其余 Worker 可继续消化剩余任务，不再空等。
- **单请求短路 & 空批次不翻牌**：`batch.empty()` 直接返回；`batch.size() == 1` 直接在调度线程串行采样，省去无意义的线程唤醒开销。
- **多余 Worker 也会减 `remaining_`**：请求数少于 Worker 数时，没抢到任务的 Worker 立即退出循环并「收工」，这是 `test_pool_more_workers_than_requests` 覆盖的场景。
- **异常跨线程传播**：Worker 里的异常存进 `worker_error_`，由调度线程在主线程栈上 `rethrow`，不会静默丢失。

## 6. 不变量

`tests/test_util.h` 的 `check_invariants()` 在每个 step 之后（通过 `set_step_hook`）验证以下不变量，任一不满足直接 `abort`：

1. **I1（三态一致）**：`ref_count == 0` 当且仅当 `tier != FreeTier::NONE`（在空闲链表中）；在用块的 `free_prev == free_next == -1`；
2. **I2（空闲计数一致）**：`num_free_blocks() == num_free_clean() + num_free_cached()`，且等于 `ref_count == 0` 的物理块总数；
3. **I3（层级与哈希一致）**：`tier == CACHED ⇒ has_hash`，`tier == CLEAN ⇒ !has_hash`；
4. **I4（LRU 单链布局）**：LRU 策略下，空闲链表为「clean 前缀 + cached 后缀」，且 cached 后缀的 `last_accessed` 单调不减；链表无环、前后指针自洽；
5. **I5（哈希表有界）**：`hash_to_block_.size() <= has_hash 块数 <= num_blocks`；
6. **I6（队列与引用计数）**：每个物理块的 `ref_count` == 所有活跃请求（`RUNNING ∪ WAITING`）在 `block_table` 中引用它的次数；`RUNNING` 满足 `block_table.size() == ceil(sequence_length / block_size)`；`WAITING` 的 `block_table` 必须为空。

随机压力测试会在此基础上再做一层**对拍**：同一批随机负载分别在小池（频繁抢占）和大池（无抢占）下跑，要求输出 token 逐个相同。

## 7. 生命周期与停机

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Running: start()<br/>（需先 set_sampler）
    Running --> Draining: stop(drain=true)
    Draining --> Stopped: unfinished == 0，join 线程
    Running --> Aborted: stop(drain=false)
    Aborted --> Stopped: abort_all_pending()
    Stopped --> [*]
    Idle --> Stopped: 析构（纯 step 驱动，无后台线程）
```

- `stop()` 内部先 `join` 调度线程（它可能正卡在 `done_cv_` 上等 Worker），再 `stop_pool()`，最后统一 `abort_all_pending()` 兜底——即使从未启动过线程，`pending_` 也会被排空，`future` 一定会就绪。
- `add_request()` 在 `stop_flag_` 已置位时直接返回一个**已完成**的 future，并把请求标为 `ABORTED`，调用方不会永久阻塞。

## 8. 已知简化

| 简化 | 影响 |
|---|---|
| KV 内容是整数模拟，CoW 仅计数不搬运 | 无法测量真实拷贝开销 |
| 抢占仅保留「释放 + 重算」（已移除 `SWAPPED`） | 与 vLLM v1 一致，不做 CPU 换出 |

完整清单见 README 的「已知限制」一节。
