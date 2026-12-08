# Benchmarks

All numbers below are reproducible from `bench/kvcache_bench.cpp`. Sweeps marked *(Release)* must be run with `-DCMAKE_BUILD_TYPE=Release`: Debug builds make the CPU side ~10x slower and distort every sched/exec ratio.

Sections:

- [0. Stage cost model](#0-stage-cost-model---cost-sweep-release-build-only)
- [1. Prefix caching & eviction](#1-prefix-caching--eviction---sweep)
- [2. Chunked prefill + token budget](#2-chunked-prefill--token-budget---chunked-sweep)
- [3. Metric validation under memory pressure](#3-metric-validation-under-memory-pressure---matrix-sweep)
- [4. Over-admission](#4-over-admission-experiment-off-by-default---overcommit-on---max-seqs-n)
- [5. Unified scheduling unit](#5-unified-scheduling-unit--decode-is-a-1-token-chunk)
- [6. Adaptive admission](#6-adaptive-admission-experiment-off-by-default---adaptive-admission-on)
- [7. Double-buffered pipeline](#7-double-buffered-pipeline---pipeline-sweep-release-build-only)
- [8. Sampling cost](#8-sampling-cost---sample-sweep-release-build-only)

### 0. Stage cost model (`--cost-sweep`, Release build only)

This engine is CPU-bound in a way real inference engines are not. Measured with steady_clock on Release/MSVC over 4 workloads:

| workload | steps | sched µs/step | exec µs/step | **sched%** |
|---|---:|---:|---:|---:|
| `chat` | 168 | 1.19 | 0.34 | **78.0%** |
| `sysprompt` | 251 | 1.12 | 0.28 | **79.8%** |
| `mixed` | 375 | 1.90 | 0.31 | **85.8%** |
| `zipf` | 249 | 0.99 | 0.29 | **77.2%** |

Scheduling costs 77–86% of each step; "execution" is a single hash and a few dozen `push_back`s. A real engine is the opposite (sched ≈ 2–5%), because its execution side is a GPU forward pass. Only injecting execution delay would therefore *fake* a realistic ratio on top of an unrealistic one — so `SchedulerConfig::cost` scales **both** stages:

```cpp
struct CostModel {
    int sched_base_us, sched_per_req_us;   // CPU: decision cost (per step + per running request)
    int exec_base_us,  exec_per_token_us;  // GPU: per-batch + per computed token
};
```

Default is all-zero: no waiting at all, and every functional metric (`steps`/`hit`/`evict`/`pfill`/`waste`) is bit-identical to the uninjected run.

`--cost-sweep` holds the total at a constant 200 µs/step and only redistributes it, so the three rows differ *only* in how the work is interleaved:

| target sched% | measured sched% | sched µs | exec µs | `inject_ratio` | wall |
|---:|---:|---:|---:|---:|---:|
| 5% | 6.3% | 12.3 | 182.2 | 1.000 | 54 ms |
| 20% | 19.3% | 43.5 | 182.2 | 1.000 | 63 ms |
| 50% | 53.6% | 105.8 | 91.4 | 1.000 | 55 ms |

Identical wall time across all three is the expected result for a **serial** pipeline — and precisely what the pipelined version in §7 breaks. `inject_ratio` (achieved / requested) is a self-check on the wait primitive; anything far from 1.0 means the injection did not happen as specified.

> **The wait primitive is spin-only, deliberately.** On Windows the default timer granularity is ≈15.6 ms: any path that actually enters `sleep_for` overshoots by a whole tick. Measured at 2000 µs requested: `sleep+spin` took 13,457 µs, pure spin took 2,003 µs. Pure spin stays within 3 µs from 50 µs to 20 ms. The cost is one busy core for the duration, which matches "GPU busy, CPU waiting"; on a single-core machine reduce `--cost-per-step-us`.

### 1. Prefix Caching & Eviction (`./build/kvcache_bench --sweep`)

Default `seed=42`, `block_size=16`, supports `--workload sysprompt|chat|zipf|mixed`, `--blocks N`, `--policy fifo|lru`, `--prefix on|off`, `--csv`:

| workload | blocks | policy / prefix | hit% | evictions | revivals | preempt | steps | tok/step |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| `sysprompt` | 24 | `prefix off` | 0.0% | 0 | 0 | 1 | 477 | 2.39 |
| `sysprompt` | 24 | `fifo` + prefix | 71.7% | 182 | 30 | 0 | 293 | 3.90 |
| `sysprompt` | 24 | `lru` + prefix | **73.0%** | **173** | **36** | 0 | 293 | 3.90 |
| `chat` | 64 | `prefix off` | 0.0% | 0 | 0 | 0 | 168 | 3.93 |
| `chat` | 64 | `fifo` + prefix | 16.2% | 337 | 69 | 0 | 168 | 3.93 |
| `chat` | 64 | `lru` + prefix | **17.6%** | **329** | **75** | 0 | 168 | 3.93 |
| `zipf` | 32 | `prefix off` | 0.0% | 0 | 0 | 0 | 249 | 3.74 |
| `zipf` | 32 | `fifo` + prefix | 51.1% | 203 | 28 | 0 | 249 | 3.74 |
| `zipf` | 32 | `lru` + prefix | **53.3%** | **190** | **36** | 0 | 249 | 3.74 |
| `zipf` | 48 | `fifo` + prefix | 61.1% | 154 | 64 | 0 | 249 | 3.74 |
| `zipf` | 48 | `lru` + prefix | **64.4%** | **134** | **76** | 0 | 249 | 3.74 |

### 2. Chunked Prefill + Token Budget (`./build/kvcache_bench --chunked-sweep`)

`mixed` workload (80% short-prompt decode-heavy + 20% 384–512 token long prompts, `blocks=256`, `max_num_seqs=16`, deterministic step-cost model `5ms + 0.25ms/token`):

| chunked | token budget | avg TTFT (ms) | p99 TTFT (ms) | ITL p50 (ms) | ITL p99 (ms) | Throughput (tok/s) |
|---|---:|---:|---:|---:|---:|---:|
| `off` | unlimited | 68.7 | 142.0 | 8.0 | 139.5 | 643.4 |
| `on` | 128 | 67.4 | 172.3 | 8.3 | **37.0 (-73.5%)** | 639.1 |
| `on` | 64 | 109.0 | 231.0 | 21.0 | **21.0 (-84.9%)** | 633.7 |
| `on` | 32 | 699.5 | 1361.8 | 13.0 | **13.0 (-90.7%)** | 546.3 |
### 3. Metric validation under memory pressure (`--matrix-sweep`)

Because paging removes **external** fragmentation by construction, block-size trade-offs only show up as three measurable quantities:

- **`hitT%`** — cross-request prefix hits weighted by *tokens*. Block-level `hit%` is not comparable across block sizes: 100 blocks means 800 tokens at `bs=8` but 3200 at `bs=32`.
- **`self%`** — hits on blocks the *same request* registered before being preempted. A by-product of the recompute mechanism, not a caching win, so it is reported separately instead of being folded into `hitT%`.
- **`waste%`** / **`pfill%`** — tail-block waste and prefill amplification (definitions in §0's vocabulary below).

Matrix: `{chat, mixed} × {4096, 1536, 1024} tokens × {8, 16, 32} × {prefix on, off} × 5 seeds` = **180 runs**. Capacity is held **fixed in tokens** (`blocks = capacity / block_size`), otherwise a smaller block size silently means less VRAM; `--watermark-ratio 0` so preemption is observable.

#### `chat` — treatment group (8 sessions × 6 turns, heavy cross-request reuse)

| capacity | bs | prefix | hitT% | self% | pfill% | waste% | evictions | preemptions |
|---:|---:|---|---:|---:|---:|---:|---:|---:|
| 4096 | 8 | `off` | 0.0% | 0.0% | 100.0% | 2.47% | 0 | 0.0 |
| 4096 | 8 | **on** | **78.1%** | 0.0% | **21.9%** | 2.47% | 0 | 0.0 |
| 4096 | 16 | `off` | 0.0% | 0.0% | 100.0% | 4.86% | 0 | 0.0 |
| 4096 | 16 | **on** | **75.7%** | 0.0% | **24.3%** | 4.86% | 0 | 0.0 |
| 4096 | 32 | `off` | 0.0% | 0.0% | 100.0% | 9.21% | 0 | 0.0 |
| 4096 | 32 | **on** | **71.9%** | 0.0% | **28.1%** | 9.21% | 0 | 0.0 |
| 1536 | 8 | **on** | **47.0%** | 0.0% | **53.0%** | 2.47% | 351 | 0.0 |
| 1536 | 16 | **on** | **44.1%** | 0.0% | **55.9%** | 4.86% | 178 | 0.0 |
| 1536 | 32 | **on** | **41.5%** | 0.0% | **58.5%** | 9.21% | 87 | 0.0 |
| 1024 | 8 | **on** | **15.9%** | 2.51% | **85.2%** | 2.47% | 705 | 1.4 |
| 1024 | 16 | **on** | **15.4%** | 2.23% | **85.3%** | 4.86% | 341 | 1.2 |
| 1024 | 32 | **on** | **14.5%** | 0.61% | **85.4%** | 9.21% | 162 | 0.2 |

All `prefix off` rows are `hitT = self = 0.0%` with `pfill% = 100.0%`, except the tight-capacity ones where recompute pushes it to `103.6 / 100.7 / 104.4%`.

#### `mixed` — negative control (every prompt independently random)

Cross-request reuse is **structurally impossible**, so `hitT%` must be exactly zero — and it is, in all 90 runs.

| capacity | bs | prefix | hitT% | self% | pfill% | preemptions |
|---:|---:|---|---:|---:|---:|---:|
| 4096 | 16 | `off` | 0.0% | 0.0% | 100.0% | 0.0 |
| 4096 | 16 | **on** | **0.0%** | 0.0% | 100.0% | 0.0 |
| 1536 | 16 | `off` | 0.0% | 0.0% | 118.4% | 10.2 |
| 1536 | 16 | **on** | **0.0%** | 3.25% | **114.5%** | 10.2 |
| 1536 | 32 | `off` | 0.0% | 0.0% | 123.4% | 8.8 |
| 1536 | 32 | **on** | **0.0%** | 10.16% | **110.9%** | 8.8 |
| 1024 | 16 | `off` | 0.0% | 0.0% | 114.3% | 25.8 |
| 1024 | 16 | **on** | **0.0%** | 2.90% | **110.9%** | 25.8 |

Two things follow. First the control holds: with no shared prefixes the cache finds nothing, so the `4096` rows are identical for `on` and `off`. Second — and this is what needed the split to see — **prefix caching still pays without any cross-request reuse.** At `bs=32` `pfill%` falls from `123.4%` to `110.9%` purely because preempted requests revive *their own* blocks instead of recomputing them. Folding that into `hitT%` would have hidden the mechanism, and worse, credited caching with a "hit rate" on a workload that has no reuse at all.

#### Three identities

1. **No preemption ⇒ `pfill% + hitT% + self% = 100`.** All `capacity=1536` `chat` rows: `53.0 + 47.0 + 0.0`.
2. **`prefix off` ⇒ `pfill% = 100 + preempted_tok / ideal_tok`.** Only recompute can inflate prefill when no cache exists.
3. **`waste%` depends only on `block_size`** — `2.47 / 4.86 / 9.21%`, identical for `prefix on` and `off`.

#### What the data says

- **The block-size trade-off is linear and unavoidable.** Larger blocks cost `(bs−1)/2` wasted slots per sequence (`2.47% → 9.21%`) *and* give a slightly worse hit rate (`78.1% → 71.9%`), because a coarse granularity cannot match a partial prefix block. `bs=16` is the knee — why vLLM defaults to 16.
- **Prefix caching's payoff collapses under pressure.** Hit rate falls `78.1% → 47.0% → 15.9%` as capacity shrinks `4096 → 1536 → 1024`: a shrunken pool cannot retain shared blocks long enough to revive them. This contradicts the intuitive guess that tighter memory makes caching *more* valuable.
- **Preemption count is a function of capacity, not of caching** — `on` and `off` give identical counts per seed, because admission control already refuses to over-admit.

### 4. Over-admission (experiment, off by default) — `--overcommit on --max-seqs N`

`SchedulerConfig::enable_overcommit` makes admission ignore the current free-block count: if a waiting request does not fit, the scheduler preempts the running tail to make room instead of leaving it queued. It only takes effect when `max_num_seqs > 0` (without a concurrency cap, new and old requests preempt each other forever — a livelock, not a trade-off).

`chat`, `block_size=16`, `watermark=0`, `--max-seqs 8`, 3 seeds averaged:

| capacity (tok) | prefix | overcommit | preemptions | `pfill%` | throughput (tok/s) |
|---:|---|---|---:|---:|---:|
| 1024 | off | off | 2 | 105.0% | 230 |
| 1024 | off | **on** | 86 | **319.5%** | **98** |
| 1024 | on | off | 2 | 87.6% | 257 |
| 1024 | on | **on** | 85 | **262.3%** | **116** |
| 768 | off | off | 2 | 106.3% | 217 |
| 768 | off | **on** | 193 | **594.3%** | **55** |
| 768 | on | off | 2 | 96.7% | 229 |
| 768 | on | **on** | 187 | **470.7%** | **68** |

Two things follow, and they point in opposite directions:

- **As a scheduler policy it is a pessimization.** Recompute amplification goes `87.6% → 262.3%` and throughput halves. The pool is already saturated, so admitting more requests does not create capacity — it only converts waiting into discard-and-recompute.
- **As a measurement instrument it works, but not on the axis we wanted.** Preemption *counts* stay the same between `prefix on` and `off` (`85 vs 86`, `187 vs 193`), which confirms the Phase-0 finding: counts are driven by block scarcity, not by the cache. What over-admission amplifies is the *cost* gap — under overcommit the cache saves `594.3 → 470.7 = 123.6` points of prefill work at `768`, versus only `9.6` points without it, because recompute is where prefix caching actually pays off.

So over-admission is kept as an opt-in experiment and is **off by default**. The honest conclusion is that the informative axis for prefix caching is `pfill%`, not the preemption counter — and that naive over-admission is exactly the failure mode a real scheduler must avoid.

### 5. Unified Scheduling Unit — decode is a 1-token chunk

`Scheduler` no longer branches on "is this prefill or decode". Following vLLM v1, a sampled token is only *appended* to `all_tokens`; its KV is computed on the next step, where it naturally becomes a chunk of one:

```cpp
int num_new_tokens = min(req->num_pending_tokens(), token_budget_left);
// prefill unfinished -> pending > 1;  prefill done -> pending == 1 (decode)
```

`is_prefill_done()`, the second scheduling branch, `append_slot()` on the decode path, and the `decode_reqs`/`prefill_reqs` split all disappear — every request is just "compute N tokens this step".

Two measurable consequences, both from the same run:

| | before | after |
|---|---:|---:|
| `sysprompt`, 24 blocks, prefix off — steps | 510 | **477** |
| `sysprompt`, 24 blocks, lru+prefix — steps | 307 | **293** |
| `mixed`, chunked off — avg TTFT (ms) | 76.7 | **68.7** |
| `mixed`, chunked off — ITL p99 (ms) | 139.5 | 139.5 |
| `chat`, 64 blocks, lru+prefix — hit% | 17.6% | 17.6% |

The step count drops because prefill completion now produces the first token in the *same* step: the old code spent one extra step warming up. Hit rates, ITL and the three identities above are unchanged, so this is a pure latency win plus a simpler state machine.

### 6. Adaptive Admission (experiment, off by default) — `--adaptive-admission on`

A fresh admission cannot use a delta: its `block_table` is empty and cached-hit blocks must be `inc_ref`'d, so the whole prefix must be materialized. The only compressible part is the chunk computed this step. `SchedulerConfig::enable_adaptive_admission` shrinks that chunk to whatever fits instead of pushing the request back to `waiting`:

| capacity | prefix | adaptive | preemptions | `pfill%` | `hitT%` | throughput |
|---:|---|---:|---:|---:|---:|---:|
| 768 | on | off | 9 | 97.1% | 12.4% | 231 |
| 768 | on | **on** | 26 | **107.3%** | 14.1% | 218 |
| 512 | on | off | 20 | 103.4% | 18.3% | 194 |
| 512 | on | **on** | 45 | **116.4%** | 21.4% | 183 |
| 384 | on | off | 27 | 105.0% | 17.8% | 162 |
| 384 | on | **on** | 84 | **139.1%** | 25.0% | 141 |

It does what it says — fewer steps are wasted waiting, and the hit rate even rises — but preemption counts double or triple, and recompute eats the gain. Same lesson as over-admission, one level down: **when the pool cannot hold the working set, starting work earlier only creates more work to throw away.** Kept as an opt-in for comparison; off by default.

### 7. Double-buffered Pipeline (`--pipeline-sweep`, Release build only)

Scheduling and "GPU work" can overlap only if the GPU stage produces nothing the next decision needs. In this engine the injected occupancy is a pure delay, so the fix is an ordering change — `[sample] → [commit] → [wait]` instead of `[wait] → [sample] → [commit]`. The wait then moves to a second thread:

```
slot[0] = { busy_us, state }   state ∈ {FREE, FILLED, RUNNING, DONE}
slot[1] = { busy_us, state }
```

Main thread: `schedule()` → `execute_work()` (sample + commit) → dispatch to a free slot. Worker thread: take FILLED → RUNNING → wait `busy_us` → DONE. The main thread must see a slot DONE before reusing it, so at most two GPU jobs are in flight.

`mixed`, `blocks=256`, `seed=42`, 1000 µs injected per step:

| target sched% | serial | pipelined | saved | bound | **efficiency** |
|---:|---:|---:|---:|---:|---:|
| 5% | 279.9 ms | 265.3 ms | 14.6 ms | 16.3 ms | **0.901** |
| 20% | 285.1 ms | 226.5 ms | 58.7 ms | 59.1 ms | **0.992** |
| 50% | 283.2 ms | 197.1 ms | 86.1 ms | 138.4 ms | 0.622 |

At 200 µs/step the same sweep gives 0.645 / 0.952 / 0.641.

Efficiency is `(serial − pipelined) / min(Σ(sched+work), Σwait)` — a ratio against the theoretical ceiling, so it does not depend on which delay value was injected. In the GPU-bound regime (5–20%, where real engines live) the pipeline reaches **0.90–0.99**.

The 50% row is the CPU-bound case and needs a word on why it is lower. `--pipe-attr` splits the cost:

| | µs/step |
|---|---:|
| main: sched | 521 |
| main: work (sample + commit) | 1.8 |
| main: **backpressure** (spinning for a free slot) | **190** |
| worker: busy (the "GPU") | 503 |
| worker: idle | 213 |

When `sched ≈ busy` the two threads run at nearly the same rate, so every step of jitter lands directly on the critical path — there is no slack to absorb it. Widening the queue from 2 to 4 slots cut the backpressure wait from 260 → 190 µs/step and raised this row's efficiency from **0.480 → 0.622**; the remainder is not a locking artefact (a standalone probe confirms two spinning threads get a clean 1.99× speedup on this machine).

Two measurement pitfalls worth recording, because both initially produced wrong conclusions:

- `bound` must be `min(Σ(sched+work), Σwait)`. Using `min(Σsched, Σwait)` understates the bound, which made efficiency look constant at ~0.48 across all three ratios and sent me chasing a non-existent fixed overhead.
- Windows `sleep_for` cannot be used for the injected delay: default timer granularity is ≈15.6 ms, so any path that actually sleeps overshoots by a full tick (2000 µs requested → 13,457 µs measured). Pure spin stays within 3 µs from 50 µs to 20 ms, which is why `blocking_wait_us()` never sleeps.

Correctness: the change only relocates *where* the wait happens, so every functional metric is bit-identical between `--pipeline on` and `off` (`steps=277 hit=0.00 evict=499 pfill=100.00 gen_tok=2955` both ways).

> **Stated limitation.** This assumes the sampled token is available without waiting for the GPU — i.e. a zero-cost token round-trip. A real engine must wait for the forward's logits, which is why vLLM v1 uses speculative (async) scheduling with rollback. Treat these efficiencies as an idealized ceiling, not as numbers a production engine would reproduce. The wait primitive is also spin-only, occupying a core for its duration.
### 8. Sampling cost (`--sample-sweep`, Release build only)

`sample_per_req_us` is charged as GPU occupancy, so it can be asked a sharper question: *does making sampling expensive erode the pipeline's benefit?*

`mixed`, `blocks=256`, `seed=42`, 1000 µs/step forward, sched fixed at 20% of that:

| sampling µs/req | serial | pipelined | saved | saved % | sched % | efficiency |
|---:|---:|---:|---:|---:|---:|---:|
| 0 | 335.8 ms | 277.6 ms | 58.2 ms | 17.3% | 17.4% | 0.978 |
| 20 | 395.0 ms | 335.8 ms | 59.1 ms | 15.0% | 14.8% | 0.992 |
| 50 | 483.8 ms | 424.3 ms | 59.5 ms | 12.3% | 12.1% | 0.995 |
| 100 | 631.1 ms | 572.7 ms | 58.4 ms | 9.3% | 9.2% | 0.987 |
| 200 | 926.6 ms | 867.5 ms | 59.1 ms | 6.4% | 6.3% | 0.997 |

Two readings, and the second is the interesting one:

- **Absolute saving is pinned at Σsched** (58–59 ms) no matter how expensive sampling gets. Sampling is GPU work serialized after the forward, so the pipeline absorbs it exactly like it absorbs the forward.
- **Relative saving tracks `sched%` almost exactly** (`17.3/17.4`, `15.0/14.8`, `12.3/12.1`, `9.3/9.2`, `6.4/6.3`). Expensive sampling does not *steal* the benefit; it *dilutes* it by growing the denominator.

That second point contradicts the original plan for this section. Speculative (async) scheduling was going to be the next step on the grounds that "an expensive sampler gates the next schedule". The physics says otherwise: **sampling depends on the forward, so it is always serialized behind it on the GPU regardless of speculation.** What speculation defers is the *token value availability* (block hashing), not the sampler's compute. In this engine deferred hashing costs nothing — `register_block()` already clamps on `all_tokens.size()` — so speculation buys **zero wall-clock time here** and is not implemented. Its real payoff is hash-registration latency under memory pressure, which this benchmark does not model.

**A wrong turn worth recording.** A first attempt added a `sample_is_async` switch to compare "sampling can overlap / cannot". With `sample_is_async = false` (sampling kept on the main thread) the result was *faster* — because sampling then genuinely ran concurrently with the forward. That is physically impossible: the sampler needs the forward's logits. The speedup came from inverting a dependency. The switch was removed. The general lesson: in a performance model, the easiest mistake is letting two stages with a real dependency run in parallel — always ask whether the ordering is physical or optional.

