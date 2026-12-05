**English** | [简体中文](README.zh-CN.md)

# KV_Cache — Reproducing vLLM's Paged KV Cache and Scheduler in C++17

> A study project: reimplementing the core of vLLM from scratch in modern C++ — **paged KV cache, per-block reference counting with copy-on-write, chained prefix-hash reuse, continuous batching, and preemption**.
> No GPU kernels and no real model inference. The focus is a readable, testable implementation of the memory-management and scheduling layer.

![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)
![CMake](https://img.shields.io/badge/CMake-%E2%89%A53.20-informational)
![Tests](https://img.shields.io/badge/tests-61%20unit%20%2B%202%20stress-brightgreen)
![License](https://img.shields.io/badge/license-MIT-green)
[![CI](https://github.com/laoyeye831/learn-vllm-paged-kvcache/actions/workflows/ci.yml/badge.svg)](https://github.com/laoyeye831/learn-vllm-paged-kvcache/actions/workflows/ci.yml)

> **Note on language:** source comments, the `docs/` guides, and this project's development log are written in **Chinese**. This English README and the Chinese one are kept in sync on facts; the code is the source of truth.

## What this is

vLLM's PagedAttention splits the KV cache into fixed-size physical blocks and keeps a `block_table` mapping logical blocks to physical ones, which eliminates fragmentation and makes prefix sharing cheap. This project rebuilds that **data structure and scheduling policy** in dependency-free C++17, with token ids standing in for real KV tensors.

It is useful for understanding how vLLM manages memory, studying reference-counted resource lifetimes, and practising the design and testing of a multithreaded scheduler.

## Features

| Feature | Description |
|---|---|
| **Paged KV cache** | `BLOCK_SIZE = 16`; `block_table` and `slot_mapping` handle logical-block and slot addressing |
| **Reference-counted allocator** | Free list + `ref_count`, with `allocate` / `inc_ref` / `dec_ref` / `free` |
| **Copy-on-write** | Writing to a shared tail block splits it; an exclusively owned tail block is written in place |
| **Prefix cache reuse** | Chained polynomial hashing; a block is registered as soon as it fills, and lazily invalidated when the block is reallocated |
| **Continuous batching** | A `step()` with four phases: admission → preemption → new-request admission → batched sampling |
| **Preemption with recompute** | When space runs out, the tail of the running queue is preempted, its blocks freed, and the request pushed to the front of the waiting queue |
| **Async engine** | A scheduler thread plus a worker sampling pool; `add_request()` returns `std::future<void>` that fires on completion |
| **Invariant checking** | Every step validates block ref-counts, queue lengths and free-block counts; stress tests cross-check serial vs. parallel runs |

## Architecture

```mermaid
flowchart LR
    subgraph API["Public API"]
        AR["add_request(req)<br/>returns a future"]
    end

    subgraph Scheduler["Scheduler"]
        IN["inbox_"] -->|"1. admission check<br/>too large for memory &rarr; ABORT"| WT["waiting_queue_"]
        WT -->|"3. prefill: match / allocate"| RUN["running_queue_"]
        RUN -->|"2. can_append? no"| PRE["preempt()<br/>free blocks, mark WAITING"]
        PRE -->|"push to front"| WT
    end

    RUN -->|"4. batched sampling"| POOL["Worker pool<br/>sample_batch_parallel()"]
    POOL --> AT["append_token()"]
    AT --> RUN
    AT -->|"block full"| REG["register_block()<br/>chained hash inserted"]

    WT --> PRE2["prefill()"]
    PRE2 --> MG["BlockManager"]
    REG --> MG
    MG --> AL["BlockAllocator<br/>free_list_ / ref_count"]
    AT --> AL
```

Full lifecycle of a single request:

```mermaid
sequenceDiagram
    participant C as Caller
    participant S as Scheduler
    participant M as BlockManager
    participant A as BlockAllocator

    C->>S: add_request(req)
    S->>S: does prompt + max_new_tokens fit?
    Note over S: If it does not fit, mark ABORTED and resolve the future immediately
    S->>M: match_prefix(prompt)
    M->>A: read ref_count of candidate blocks
    M-->>S: matched physical blocks
    S->>A: inc_ref(matched) / allocate(missing)
    S->>M: register_block() for newly filled blocks
    loop every step
        S->>A: can_append? if not, preempt()
        S->>S: batched sampling of new tokens
        S->>A: append_slot() (copy-on-write if needed)
        S->>M: append_token() (register hash when a block fills)
    end
    S-->>C: future resolves (FINISHED / ABORTED)
```

## Quick start

Requirements: CMake >= 3.20 and a C++17 compiler (MSVC 2019+, GCC 9+, Clang 10+). **No third-party dependencies.**

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

- **Windows + MSVC**: run this from *Developer PowerShell for VS* (it provides `cl.exe` and `ninja`), or use the VS Code CMake Tools extension (the Ninja generator is already configured in `.vscode/settings.json`).
- If `ninja` is not installed, drop `-G Ninja` and use the default generator (with a multi-config generator, add `-C Debug` to `ctest`).

### Build options

| Option | Default | Description |
|---|---|---|
| `KV_CACHE_ENABLE_TSAN` | `OFF` | Build with ThreadSanitizer (GCC/Clang only; MSVC fails fast). Concurrency tests are tagged `concurrency` |
| `KV_CACHE_BUILD_EXAMPLES` | `ON` | Build `examples/demo.cpp` |

```bash
# Run the concurrency suite under ThreadSanitizer
cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DKV_CACHE_ENABLE_TSAN=ON
cmake --build build-tsan --parallel
ctest --test-dir build-tsan --output-on-failure
```

> On newer kernels, high-entropy ASLR makes TSan abort with `unexpected memory mapping`. Run `sudo sysctl vm.mmap_rnd_bits=28` first (CI does this).

### Run the demo

![KV cache demo](docs/demo.gif)

```bash
./build/kvcache_demo            # 2-second run, no pauses (this is what ctest executes)
./build/kvcache_demo --paced    # narrated pacing + colors, used to record the GIF
```

`--paced` is purely presentational: it inserts a `sleep` after each step (default 900 ms, `--beat-ms=N` to change) and colorizes hits, ref-count changes and copy-on-write splits. Without the flag the same text is printed with no pauses and no escape sequences, so the demo still finishes in ~2 s and the CI test stays fast.

To re-record the GIF:

```bash
# one-time: winget install charmbracelet.vhs tsl0922.ttyd Gyan.FFmpeg.Essentials
vhs docs/demo.tape              # writes docs/demo.gif
```

The tape ([docs/demo.tape](docs/demo.tape)) controls the canvas, theme and capture pacing; `--paced` controls how long each step stays on screen. The canvas is sized so the whole run fits without scrolling (76 lines × 88 columns at 13 pt). Tune `--beat-ms` if you change the tape's `Sleep`.

The demo runs three scenarios: prefix reuse with copy-on-write, cross-batch prefix-cache hits, and preemption with recompute. Key output from the cross-batch scenario:

```text
common prefix: 48 tokens (= 3 full blocks)

[wave 1] 3 requests, all with the identical 48-token prompt
  peak usage 6 blocks = 3 shared prefix + 3 private decode (12 without sharing)
  free=32/32 (all finished: refs hit zero, blocks are back on the free list)

[wave 2] 3 requests: 48-token common prefix + 16 private tokens (4 blocks each)
  req#0 pre-check before submit: 3 of 4 blocks already cached
  peak usage 9 blocks (without sharing, 3 concurrent requests need 4 each = 12)
  steps=6, preemptions=0, free=32/32
```

And from the copy-on-write scenario, the reference count of a shared block across the whole flow:

```text
prefill(r1)        BLK #0 ref=1     # allocated
prefill(r2)        BLK #0 ref=2     # prefix hit, reused
fork_sequence(r2)  BLK #0 ref=3     # forked
decode(son)        BLK #0 ref=3     # read-only, no copy
                   BLK #3 (ref=2) splits -> BLK #4 (ref=1)
after release(all) free = 16/16
```

## Tests

| Test binary | Coverage | Cases |
|---|---|---|
| `kvcache_phase1_3_test` | Allocator, prefill, decode, copy-on-write, fork, prefix hit/miss/invalidate/rollback | 42 |
| `scheduler_test` | Admission, preemption, resume order, output consistency, oversized-request abort | 9 |
| `scheduler_thread_test` | Background-thread lifecycle, concurrent producers, worker-pool parallelism and shutdown | 10 |
| `random_pressure_test` | Random workloads: small pool (frequent preemption) vs. large pool (none), outputs compared token by token | randomized |
| `thread_stress_test` | Multiple producers + scheduler thread + worker pool, invariants checked every step | randomized |
| `kvcache_demo` | Smoke test: the demo must run to completion, covering scheduler termination and shutdown | 1 |

All of the above pass on **GCC 11 (Linux)** and **MSVC 19.51 (Windows)**, are **clean under ThreadSanitizer**, and the library builds without warnings under `-Wall -Wextra`.

Tests use the bundled `tests/test_util.h` (`CHECK` / `EXPECT_EQ` / `RUN_TEST`). `check_invariants()` verifies on every step that:

- each physical block's `ref_count` equals the number of active requests referencing it
- the number of blocks with `ref_count == 0` equals the free-list length
- a `RUNNING` request's `block_table` length matches its `sequence_length`
- a `WAITING` request (after preemption) has an empty `block_table`

## Repository layout

```
KV_Cache/
├── include/
│   └── kvcache.h          # Data structures and interfaces: PhysicalBlock / Request / BlockAllocator / BlockManager / Scheduler
├── src/
│   ├── allocator.cpp      # Physical block allocation and reference counting
│   ├── manager.cpp        # Chained prefix hashing, cache registration and matching, request release
│   ├── other.cpp          # prefill / append_slot (CoW) / append_token / fork_sequence / fake_sample
│   └── scheduler.cpp      # Four-phase step(), preemption, scheduler thread and worker pool
├── examples/
│   └── demo.cpp           # Executable demo: prefix reuse, CoW, cross-batch cache hits, preemption
├── tests/                 # Unit and stress tests; test_util.h provides assertions and invariant checks
├── docs/
│   ├── ARCHITECTURE.md    # Layers, data structures, four-phase scheduling, locking rules, invariants (Chinese)
│   ├── VLLM_MAPPING.md    # Symbol-by-symbol mapping from this project to vLLM's source (Chinese)
│   ├── DEVLOG.md          # Development log: daily goals, dead ends, leftovers (Chinese)
│   ├── demo.gif           # Recorded demo, embedded above
│   └── demo.tape          # VHS script that produces demo.gif
├── .clang-format
├── .github/workflows/ci.yml
└── CMakeLists.txt
```

## Documentation

| Document | Contents |
|---|---|
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Module layers, data structures, request lifecycle, four-phase `step()`, reference counting and CoW, concurrency and locking rules, the four invariants **(Chinese)** |
| [docs/VLLM_MAPPING.md](docs/VLLM_MAPPING.md) | Side-by-side comparison with vLLM's `BlockAllocator` / `PrefixCachingBlockAllocator` / `Scheduler`, plus what is deliberately not implemented **(Chinese)** |
| [docs/DEVLOG.md](docs/DEVLOG.md) | Seven-day development log explaining decisions such as "why `break` instead of `continue`" and "why `set_value` must happen outside the lock" **(Chinese)** |

## Code style

- **Comments are in Chinese.** Interfaces live in `include/kvcache.h`; implementations are split by responsibility under `src/`.
- Formatting uses the repository's [.clang-format](.clang-format), tuned to the existing style (4-space indent, Allman braces, no space before `(` in control statements, includes not reordered):

```bash
clang-format -i include/kvcache.h src/*.cpp tests/*.cpp tests/*.h examples/*.cpp
```

- CI enforces it with `clang-format --dry-run --Werror`, pinned to version `23.1.5`.

## Known limitations

This is a study project; the following are **deliberate simplifications**, not bugs waiting to be fixed:

- **No real KV data.** The copy-on-write branch of `append_slot()` only increments `BlockManager::num_cow_copies()` / `num_cow_tokens()`; no tensors are moved. Blocks carry metadata only.
- **Recompute-only preemption.** `SWAPPED` has been removed (matching vLLM v1); preemption releases blocks and lets `match_prefix()` revive any surviving cached blocks on resume.
- **Placeholder sampler.** `fake_sample()` is a deterministic hash so results can be compared token by token; no model is involved.
- **No hash-collision fallback.** The 64-bit polynomial hash makes collisions vanishingly unlikely, but they are not otherwise guarded.

## Benchmark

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

### 3. Metric Validation under Memory Pressure (`./build/kvcache_bench --phase0-sweep`)

Because paging removes **external** fragmentation by construction, block-size trade-offs only show up as two measurable quantities:

- **`hitT%`** — prefix hits weighted by *tokens* (`hit_blocks × block_size / prompt_tokens`). Block-level `hit%` is not comparable across block sizes: 100 blocks means 800 tokens at `bs=8` but 3200 at `bs=32`.
- **`waste%`** — tail-block waste, `Σ(block_table.size() × bs − num_computed_tokens) / Σ(block_table.size() × bs)`, time-weighted. This is the only fragmenting cost paging actually pays.
- **`pfill%`** — prefill amplification, `Σ(last_step_prefill_tokens) / Σ(prompt_len)`. `100` means every prompt token was computed exactly once; `<100` means the cache saved work; `>100` means preemption redo outweighed it.

Sweep: `chat` workload (8 sessions × 6 turns), `--watermark-ratio 0` so preemption is observable, capacity held **fixed in tokens** (`blocks = capacity / block_size`, otherwise a smaller block size silently means less VRAM), 3 seeds averaged:

| capacity (tok) | block size | prefix | hitT% | pfill% | waste% | evictions | preemptions | preempted tok |
|---:|---:|---|---:|---:|---:|---:|---:|---:|
| 4096 | 8 | `off` | 0.0% | 100.0% | 2.47% | 0 | 0.0 | 0 |
| 4096 | 8 | **on** | **78.1%** | **21.9%** | 2.47% | 0 | 0.0 | 0 |
| 4096 | 16 | `off` | 0.0% | 100.0% | 4.82% | 0 | 0.0 | 0 |
| 4096 | 16 | **on** | **75.8%** | **24.2%** | 4.82% | 0 | 0.0 | 0 |
| 4096 | 32 | `off` | 0.0% | 100.0% | 9.10% | 0 | 0.0 | 0 |
| 4096 | 32 | **on** | **72.2%** | **27.8%** | 9.10% | 0 | 0.0 | 0 |
| 1536 | 8 | `off` | 0.0% | 100.0% | 2.47% | 0 | 0.0 | 0 |
| 1536 | 8 | **on** | **47.1%** | **52.9%** | 2.47% | 349 | 0.0 | 0 |
| 1536 | 16 | `off` | 0.0% | 100.0% | 4.82% | 0 | 0.0 | 0 |
| 1536 | 16 | **on** | **43.7%** | **56.3%** | 4.82% | 180 | 0.0 | 0 |
| 1536 | 32 | `off` | 0.0% | 100.0% | 9.10% | 0 | 0.0 | 0 |
| 1536 | 32 | **on** | **40.9%** | **59.1%** | 9.10% | 88 | 0.0 | 0 |
| 1024 | 8 | `off` | 0.0% | 104.5% | 2.47% | 0 | 1.3 | 328 |
| 1024 | 8 | **on** | **19.3%** | **84.3%** | 2.47% | 697 | 1.3 | 328 |
| 1024 | 16 | `off` | 0.0% | 102.9% | 4.82% | 0 | 1.0 | 210 |
| 1024 | 16 | **on** | **18.3%** | **84.0%** | 4.82% | 337 | 1.0 | 210 |
| 1024 | 32 | `off` | 0.0% | 100.0% | 9.10% | 0 | 0.0 | 0 |
| 1024 | 32 | **on** | **14.7%** | **85.3%** | 9.10% | 162 | 0.0 | 0 |

Three identities hold exactly, which is what makes the numbers trustworthy rather than just plausible:

1. **No preemption ⇒ `pfill% + hitT% = 100`.** All six `capacity=1536` rows: `52.9 + 47.1`, `56.3 + 43.7`, `59.1 + 40.9`. Prefill work is exactly "prompt tokens minus cached tokens".
2. **`prefix off` ⇒ `pfill% = 100 + preempted_tok / ideal_tok`.** Verified on all 27 `off` rows to two decimals (e.g. `328/7152 = 4.6%` → `104.5%`). Nothing but redo can inflate prefill when no cache exists.
3. **`waste%` is monotone in block size and independent of the cache**: `2.47 / 4.82 / 9.10` at `bs = 8 / 16 / 32`, identical for `prefix on` and `off`.

What the data says:

- **Block-size trade-off is real and linear.** Larger blocks cost `(bs−1)/2` wasted slots per sequence (`2.47% → 9.10%`) but give a slightly worse hit rate (`78.1% → 72.2%`): a coarser granularity cannot match a partial prefix block. `bs=16` is the knee — which is exactly why vLLM defaults to 16.
- **Prefix caching's payoff collapses under pressure, not its hit mechanism.** Hit rate falls `78.1% → 47.1% → 19.3%` as capacity shrinks `4096 → 1536 → 1024`, and the work saved falls with it (`78.1 → 52.9 → 19.3` points). This contradicts the initial guess that tighter memory would make caching *more* valuable: a shrunken pool cannot retain the shared blocks long enough to revive them, so the cache thrashes.
- **Preemption count is a function of capacity, not of caching.** `on` and `off` produce identical preemption counts per seed, because admission control already refuses to over-admit — preemption only fires when the pool is exactly drained. What caching changes is the *cost* of the redo (`pfill%`), not the number of times it happens.
- **`mixed` is a clean negative control.** In table 2 every row reports `hitT = 0.0%` and `pfill = 100.0%`: no reuse means the cache neither helps nor hurts.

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

## Roadmap

- [x] `examples/demo.cpp`: demonstrate prefix reuse, copy-on-write and preemption
- [x] `docs/ARCHITECTURE.md` / `docs/VLLM_MAPPING.md` / `docs/DEVLOG.md`
- [x] GitHub Actions CI (Linux/GCC + Windows/MSVC + ThreadSanitizer + clang-format)
- [x] `include/` + `src/` layout with a unified clang-format style
- [x] Dynamic worker dispatch (shared atomic cursor) to remove tail idle time
- [x] Runtime-configurable `block_size`, `watermark` (absolute or ratio), and `enable_prefix_caching`
- [x] Zero-copy prefix hashing + O(1) incremental `register_block` and full `running_mutex_` lock coverage
- [x] O(1) intrusive free list and 3-state LRU eviction (CLEAN-first + CACHED LRU + eager hash cleanup)
- [x] Cache/eviction metrics and reproducible `bench/kvcache_bench.cpp` (FIFO vs LRU vs Prefix Off)
- [x] Decoupled `schedule()` / `execute()` (`SchedulerOutput`), removed `SWAPPED`, Chunked Prefill + Token Budget with TTFT/ITL benchmark
- [x] Metric-validity pass: token-weighted hit rate, tail-block waste, prefill amplification; capacity-fixed block-size sweep
- [x] Unified scheduling unit: decode is a 1-token chunk (`num_pending_tokens()`), no prefill/decode branch
- [x] Stage cost model + measured sched/exec baseline (77–86% scheduling), spin-only injection at 1.000 accuracy
- [x] Double-buffered pipeline offloading GPU occupancy — 0.90–0.99 efficiency when GPU-bound (Release, `--pipeline-sweep`)
- [x] Pipeline cost attribution (`--pipe-attr`); slot count 2 → 4 lifts the CPU-bound case 0.480 → 0.622

## Disclaimer

This is a personal study project, unaffiliated with the [vLLM](https://github.com/vllm-project/vllm) project. It contains no vLLM source code.

## License

[MIT](LICENSE)
