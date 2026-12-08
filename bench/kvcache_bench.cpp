// bench/kvcache_bench.cpp
// 可复现的前缀缓存与调度策略对照基准：
//   1) --sweep         : 对比 FIFO / LRU / prefix-off（sysprompt / chat / zipf）
//   2) --chunked-sweep : 对比 Chunked Prefill 改造前后的 TTFT、ITL p50、ITL p99 与吞吐量（mixed 混合长短请求负载）
//
// 用法示例：
//   ./build/kvcache_bench --sweep
//   ./build/kvcache_bench --chunked-sweep
//   ./build/kvcache_bench --workload mixed --blocks 256 --chunked on --budget 64

#include "kvcache.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <vector>

struct BenchOptions
{
    int blocks{32};
    int capacity_tokens{0}; // >0 时按容量反推 blocks = capacity_tokens / block_size（block_size 扫描必须用它）
    int block_size{16};
    int watermark{4};
    double watermark_ratio{-1.0}; // >=0 时优先于 watermark（绝对块数），保证不同 block_size 下水位占比一致
    FreePolicy policy{FreePolicy::LRU};
    bool prefix_on{true};
    bool chunked_prefill{false};
    int token_budget{0};
    int max_num_seqs{0};
    int waiting_reserve{0};
    bool overcommit{false};
    bool adaptive_admission{false};
    // 阶段成本注入（微秒）。全 0 = 关闭。
    // --cost-ratio R 会自动按"目标 sched:exec 比例"推导这四项，见 derive_cost_model()。
    int sched_base_us{0};
    int sched_per_req_us{0};
    int exec_base_us{0};
    int exec_per_token_us{0};
    int sample_per_req_us{0};  // 每个需采样请求的 GPU 侧采样开销
    double cost_ratio{-1.0};   // -1 表示不启用推导
    int cost_per_step_us{200}; // 注入的总量（µs/步）
    bool cost_sweep{false};
    bool pipeline{false}; // 开启双缓冲流水线
    bool pipeline_sweep{false};
    bool pipe_attr{false}; // 输出流水线开销归因
    bool sample_sweep{false};
    std::string workload{"zipf"};
    int num_requests{80};
    int sessions{8};
    int turns{6};
    uint32_t seed{42};
    int workers{1};
    bool csv{false};
    bool sweep{false};
    bool chunked_sweep{false};
    bool phase0_sweep{false};
    bool matrix_sweep{false};
    bool timed{false};
};

struct ReqSpec
{
    std::vector<int> prompt;
    int max_new_tokens{0};
};

struct BenchResult
{
    std::string workload;
    std::string policy_name;
    bool prefix_on{true};
    bool chunked_on{false};
    int budget{0};
    int blocks{0};
    int block_size{0};
    int capacity_tokens{0};
    uint64_t query_blocks{0};
    uint64_t hit_blocks{0};      // 总命中块（含自我复用）
    uint64_t self_hit_blocks{0}; // 其中"本请求自己登记"的块（重算副产物）
    double hit_pct{0.0};
    double hit_tok_pct{0.0};  // token 加权，仅跨请求复用
    double self_tok_pct{0.0}; // token 加权，自我复用
    uint64_t evictions{0};
    uint64_t revivals{0};
    int preemptions{0};
    uint64_t preempted_tokens{0}; // 抢占丢弃的已算 token 累计（重算上界）
    uint64_t cow_copies{0};
    // 口径修正后的新指标
    uint64_t prefill_tokens{0};  // 实际计算的 prefill token 总数（含重算，Σ 每步 last_step_prefill_tokens）
    uint64_t ideal_tokens{0};    // Σ 各请求 prompt 长度：无缓存、无抢占时需要的 prefill 工作量
    double prefill_amp_pct{0.0}; // 100 * prefill_tokens / ideal_tokens（<100 表示缓存省了功，>100 表示重算开销）
    uint64_t waste_tokens{0};    // 时间加权的尾块内部碎片 token 累计
    uint64_t alloc_tokens{0};    // 时间加权的已分配槽位累计（waste 的分母）
    double waste_pct{0.0};       // 100 * waste_tokens / alloc_tokens
    double peak_util_pct{0.0};
    double avg_util_pct{0.0};
    double avg_cached_pct{0.0};
    long long steps{0};
    long long gen_tokens{0};
    double tok_per_step{0.0};
    // 基于确定性 step-cost 模型（base + per_tok * scheduled_tokens）的模拟延迟指标（单位：ms）
    double avg_ttft_ms{0.0};
    double p99_ttft_ms{0.0};
    double itl_p50_ms{0.0};
    double itl_p99_ms{0.0};
    double throughput_tok_s{0.0};
    double wall_ms{0.0};
    double avg_running{0.0};      // 平均 running 请求数（用于推导成本模型）
    double avg_sched_tokens{0.0}; // 平均每步计算 token 数（cost 推导用）
    // 实测阶段耗时（来自 Scheduler 内部 steady_clock 计时，单位 µs/步）
    double sched_us_per_step{0.0};
    double exec_us_per_step{0.0};
    double work_us_per_step{0.0}; // execute_work（采样+提交），主线串行部分
    double wait_us_per_step{0.0}; // GPU 占用等待，可与下一步决策重叠
    // 流水线开销归因（µs/步）
    double bp_us_per_step{0.0};
    double disp_us_per_step{0.0};
    double idle_us_per_step{0.0};
    double handoff_us_per_step{0.0};
    double sample_us_per_step{0.0}; // 采样占用量
    double sched_pct{0.0};          // sched / (sched + exec) × 100
    // 成本注入精度：实际等待 / 请求等待（1.0 表示 blocking_wait 无偏差）
    double inject_ratio{0.0};
    long long inject_req_us{0};
    double bp_spins_per_step{0.0}; // 背压自旋轮数/步
};

static std::vector<int> random_tokens(std::mt19937& rng, int len, int lo = 1, int hi = 40000)
{
    std::uniform_int_distribution<int> dist(lo, hi);
    std::vector<int> out(static_cast<size_t>(len));
    for(int i = 0; i < len; ++i)
        out[static_cast<size_t>(i)] = dist(rng);
    return out;
}

static double percentile(std::vector<double>& vals, double p)
{
    if(vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    size_t idx = std::min(vals.size() - 1, static_cast<size_t>(std::ceil(p * static_cast<double>(vals.size()))) - 1);
    return vals[idx];
}

// 1) sysprompt：共享长 system prompt + 独立短问题（中间穿插无前缀冷请求）
//    注意：prompt 长度必须与 block_size 解耦，否则 block_size 扫描时 workload 本身也在变，结论不可比
static std::vector<ReqSpec> gen_sysprompt(const BenchOptions& opt)
{
    std::mt19937 rng(opt.seed);
    constexpr int kSysPromptTokens = 96; // 等价于旧版 block_size(16) * 6
    std::vector<std::vector<int>> sys_prompts = {
        random_tokens(rng, kSysPromptTokens, 1, 10000),
        random_tokens(rng, kSysPromptTokens, 10001, 20000)};

    std::uniform_int_distribution<int> q_len(12, 40);
    std::uniform_int_distribution<int> gen_len(8, 20);
    std::uniform_int_distribution<int> kind(0, 9);

    std::vector<ReqSpec> specs;
    specs.reserve(static_cast<size_t>(opt.num_requests));
    for(int i = 0; i < opt.num_requests; ++i)
    {
        ReqSpec s;
        int k = kind(rng);
        if(k < 6)
            s.prompt = sys_prompts[0];
        else if(k < 8)
            s.prompt = sys_prompts[1];
        auto q = random_tokens(rng, q_len(rng), 20001, 49000);
        s.prompt.insert(s.prompt.end(), q.begin(), q.end());
        s.max_new_tokens = gen_len(rng);
        specs.push_back(std::move(s));
    }
    return specs;
}

// 2) chat：多会话多轮对话，离线推演每轮完整历史 prompt（完全确定性）
//    初始历史固定 32 token（= 旧版 block_size(16) * 2），与 block_size 解耦
static std::vector<ReqSpec> gen_chat(const BenchOptions& opt)
{
    std::mt19937 rng(opt.seed);
    constexpr int kInitialHistoryTokens = 32;
    std::uniform_int_distribution<int> user_len(16, 32);
    std::uniform_int_distribution<int> reply_len(10, 18);

    std::vector<std::vector<int>> history(static_cast<size_t>(opt.sessions));
    for(int s = 0; s < opt.sessions; ++s)
        history[static_cast<size_t>(s)] = random_tokens(rng, kInitialHistoryTokens, 1, 30000);

    std::vector<ReqSpec> specs;
    specs.reserve(static_cast<size_t>(opt.sessions * opt.turns));
    for(int t = 0; t < opt.turns; ++t)
    {
        for(int s = 0; s < opt.sessions; ++s)
        {
            auto& h = history[static_cast<size_t>(s)];
            auto u = random_tokens(rng, user_len(rng), 1, 45000);
            h.insert(h.end(), u.begin(), u.end());

            int g = reply_len(rng);
            ReqSpec spec;
            spec.prompt = h;
            spec.max_new_tokens = g;
            specs.push_back(std::move(spec));

            Request sim;
            sim.all_tokens = h;
            sim.sequence_length = static_cast<int>(h.size());
            for(int k = 0; k < g; ++k)
            {
                int tok = fake_sample(sim);
                sim.all_tokens.push_back(tok);
                sim.sequence_length += 1;
            }
            h = std::move(sim.all_tokens);
        }
    }
    return specs;
}

// 3) zipf：K 个文档前缀按 Zipf(s=1.2) 分布抽取 + 独立后缀（LRU 经典热点场景）
static std::vector<ReqSpec> gen_zipf(const BenchOptions& opt)
{
    std::mt19937 rng(opt.seed);
    constexpr int kDocs = 16;
    constexpr int kDocTokens = 64; // 等价于旧版 block_size(16) * 4
    std::vector<std::vector<int>> docs;
    docs.reserve(kDocs);
    for(int d = 0; d < kDocs; ++d)
        docs.push_back(random_tokens(rng, kDocTokens, 1 + d * 2000, 1999 + d * 2000));

    std::vector<double> weights(kDocs);
    for(int d = 0; d < kDocs; ++d)
        weights[static_cast<size_t>(d)] = 1.0 / std::pow(static_cast<double>(d + 1), 1.2);
    std::discrete_distribution<int> doc_dist(weights.begin(), weights.end());
    std::uniform_int_distribution<int> q_len(8, 24);
    std::uniform_int_distribution<int> gen_len(8, 16);

    std::vector<ReqSpec> specs;
    specs.reserve(static_cast<size_t>(opt.num_requests));
    for(int i = 0; i < opt.num_requests; ++i)
    {
        int doc_id = doc_dist(rng);
        ReqSpec s;
        s.prompt = docs[static_cast<size_t>(doc_id)];
        auto q = random_tokens(rng, q_len(rng), 35000, 49000);
        s.prompt.insert(s.prompt.end(), q.begin(), q.end());
        s.max_new_tokens = gen_len(rng);
        specs.push_back(std::move(s));
    }
    return specs;
}

// 4) mixed：Sarathi-Serve / vLLM v1 经典长短混合负载
//    约 80% 短 prompt（24~48 token，长 decode 32~48 token）+ 20% 超长 prompt（384~512 token）
//    用于量化 Chunked Prefill 对 decode ITL p50/p99 与 TTFT 的影响
static std::vector<ReqSpec> gen_mixed(const BenchOptions& opt)
{
    std::mt19937 rng(opt.seed);
    std::uniform_int_distribution<int> short_p(24, 48);
    std::uniform_int_distribution<int> short_g(32, 48);
    std::uniform_int_distribution<int> long_p(384, 512);
    std::uniform_int_distribution<int> long_g(16, 24);

    std::vector<ReqSpec> specs;
    specs.reserve(static_cast<size_t>(opt.num_requests));
    for(int i = 0; i < opt.num_requests; ++i)
    {
        ReqSpec s;
        if(i % 5 == 3)
        {
            s.prompt = random_tokens(rng, long_p(rng), 1, 49000);
            s.max_new_tokens = long_g(rng);
        }
        else
        {
            s.prompt = random_tokens(rng, short_p(rng), 1, 49000);
            s.max_new_tokens = short_g(rng);
        }
        specs.push_back(std::move(s));
    }
    return specs;
}

static std::vector<ReqSpec> build_workload(const BenchOptions& opt)
{
    if(opt.workload == "sysprompt") return gen_sysprompt(opt);
    if(opt.workload == "chat") return gen_chat(opt);
    if(opt.workload == "mixed") return gen_mixed(opt);
    return gen_zipf(opt);
}

// 按"目标 sched:exec 比例"推导注入参数。
// 参数化方式：固定每步注入总量 T（µs），再按比例切成 sched 份额与 exec 份额。
//   - sched 份额摊到"每个 running 请求"上（决策成本随请求数增长）
//   - exec 份额摊到"每个计算 token"上（前向成本随 token 数增长）
// 这样比例与 batch 规模无关，扫描时结论干净。
// ratio ∈ (0,1) 表示 sched 占比；例如 0.20 ≈ 真实引擎的典型值。
static void derive_cost_model(BenchOptions& o, double ratio, int total_us_per_step, int avg_seqs, int avg_tokens)
{
    if(ratio < 0.0 || ratio > 1.0) return;
    const int seqs = std::max(1, avg_seqs);
    const int toks = std::max(1, avg_tokens);
    const double sched_share = static_cast<double>(total_us_per_step) * ratio;
    const double exec_share = static_cast<double>(total_us_per_step) * (1.0 - ratio);
    o.sched_base_us = 0;
    o.sched_per_req_us = std::max(1, static_cast<int>(sched_share / seqs + 0.5));
    o.exec_base_us = 0;
    o.exec_per_token_us = std::max(1, static_cast<int>(exec_share / toks + 0.5));
    o.cost_ratio = ratio;
}

static BenchResult run_once(const BenchOptions& opt, const std::vector<ReqSpec>& specs)
{
    BlockAllocator alloc(opt.blocks, opt.block_size, opt.policy);
    BlockManager mgr(&alloc, BlockManagerConfig{opt.prefix_on});
    SchedulerConfig scfg;
    scfg.num_workers = opt.workers;
    scfg.watermark_blocks = std::min(opt.watermark, std::max(0, opt.blocks / 4));
    // block_size 扫描时必须用比例水位：绝对块数在 bs=8/16/32 下的占比完全不同
    if(opt.watermark_ratio >= 0.0) scfg.watermark_ratio = opt.watermark_ratio;
    scfg.max_num_batched_tokens = opt.chunked_prefill ? opt.token_budget : 0;
    scfg.enable_chunked_prefill = opt.chunked_prefill;
    scfg.max_num_seqs = opt.max_num_seqs;
    scfg.waiting_token_reserve = opt.waiting_reserve;
    scfg.enable_overcommit = opt.overcommit;
    scfg.enable_adaptive_admission = opt.adaptive_admission;
    scfg.cost.sched_base_us = opt.sched_base_us;
    scfg.cost.sched_per_req_us = opt.sched_per_req_us;
    scfg.cost.exec_base_us = opt.exec_base_us;
    scfg.cost.exec_per_token_us = opt.exec_per_token_us;
    scfg.cost.sample_per_req_us = opt.sample_per_req_us;
    scfg.enable_pipeline = opt.pipeline;
    Scheduler sched(mgr, scfg);
    sched.set_sampler(fake_sample);
    if(std::getenv("KV_PIPE_TRACE") != nullptr) sched.set_pipe_trace(true);

    struct ReqTrace
    {
        std::shared_ptr<Request> req;
        double arrival_ms{0.0};
        double last_tok_ms{-1.0};
        int prev_gen{0};
    };
    std::vector<ReqTrace> traces;
    traces.reserve(specs.size());

    // 确定性 step-cost 模拟时钟：每步耗时 = 基础开销 5ms + 0.25ms * 本步计算总 token 数
    // 该模型反映真实推理中「大 prefill 步拉长全批迭代时间」的物理特性
    constexpr double kBaseStepMs = 5.0;
    constexpr double kPerTokenMs = 0.25;
    double sim_time_ms = 0.0;

    std::vector<double> ttfts_ms;
    std::vector<double> itls_ms;

    int peak_used = 0;
    long long sum_used = 0;
    long long sum_cached_free = 0;
    long long hook_samples = 0;
    long long sum_running = 0;
    long long sum_sched_tokens = 0;
    uint64_t prefill_tokens = 0;
    uint64_t waste_tokens = 0;
    uint64_t alloc_tokens = 0;
    sched.set_step_hook([&](const Scheduler& s)
                        {
        int used = alloc.num_blocks() - alloc.num_free_blocks();
        if(used > peak_used) peak_used = used;
        sum_used += used;
        sum_cached_free += alloc.num_free_cached();
        ++hook_samples;
        sum_running += static_cast<long long>(s.running().size());
        sum_sched_tokens += static_cast<long long>(s.last_step_scheduled_tokens());

        // 实际 prefill 计算量（分块只计本 chunk，抢占重算会计入，正是我们要度量的）
        prefill_tokens += static_cast<uint64_t>(s.last_step_prefill_tokens());

        // 尾块内部碎片：PagedAttention 消除了外部碎片，唯一会变的是每个序列最后一个块的槽位浪费
        // 只统计活跃请求（被抢占的已 release，block_table 为空，天然不贡献浪费）
        for(const auto& req : s.running())
        {
            const uint64_t slots = static_cast<uint64_t>(req->block_table.size()) * static_cast<uint64_t>(opt.block_size);
            const uint64_t seq = static_cast<uint64_t>(req->num_computed_tokens);
            if(slots > seq)
            {
                waste_tokens += slots - seq;
                alloc_tokens += slots;
            }
        }

        const int step_tokens = s.last_step_scheduled_tokens();
        sim_time_ms += kBaseStepMs + kPerTokenMs * static_cast<double>(step_tokens);

        for(auto& tr : traces)
        {
            int cur_gen = tr.req->num_generated_tokens;
            if(cur_gen > tr.prev_gen)
            {
                if(tr.prev_gen == 0)
                    ttfts_ms.push_back(sim_time_ms - tr.arrival_ms);
                else
                    itls_ms.push_back(sim_time_ms - tr.last_tok_ms);
                tr.last_tok_ms = sim_time_ms;
                tr.prev_gen = cur_gen;
            }
        } });

    if(opt.workers > 1) sched.start_pool();

    auto t0 = std::chrono::steady_clock::now();
    const size_t stride = 2;
    size_t idx = 0;
    while(idx < specs.size() || sched.has_work())
    {
        for(size_t k = 0; k < stride && idx < specs.size(); ++k, ++idx)
        {
            auto r = std::make_shared<Request>();
            r->all_tokens = specs[idx].prompt;
            r->max_new_tokens = specs[idx].max_new_tokens;
            traces.push_back(ReqTrace{r, sim_time_ms, -1.0, 0});
            sched.add_request(r);
        }
        int burst = (idx < specs.size()) ? 6 : 100000;
        for(int s = 0; s < burst && sched.has_work(); ++s)
            sched.step();
    }
    auto t1 = std::chrono::steady_clock::now();

    if(opt.workers > 1) sched.stop_pool();
    if(opt.pipeline) sched.stop_pipeline_thread(); // 等完在飞的 GPU 占用，否则计时偏小

    BenchResult res;
    res.workload = opt.workload;
    res.policy_name = (opt.policy == FreePolicy::LRU) ? "lru" : "fifo";
    res.prefix_on = opt.prefix_on;
    res.chunked_on = opt.chunked_prefill;
    res.budget = opt.chunked_prefill ? opt.token_budget : 0;
    res.blocks = opt.blocks;
    res.block_size = opt.block_size;
    res.capacity_tokens = opt.blocks * opt.block_size;
    res.query_blocks = mgr.prefix_cache_queries();
    res.hit_blocks = mgr.prefix_cache_hits();
    res.self_hit_blocks = mgr.prefix_cache_self_hits();
    // 块命中率：保留"总命中"口径，便于与历史数据对比
    res.hit_pct = res.query_blocks > 0
                      ? 100.0 * static_cast<double>(res.hit_blocks) / static_cast<double>(res.query_blocks)
                      : 0.0;
    // token 加权命中率只算"跨请求复用"：抢占后复用自己旧块是重算机制的副产物，
    // 不是前缀缓存的收益。把它单列成 self_tok_pct。
    const uint64_t cross_blocks = res.hit_blocks - res.self_hit_blocks;
    const double bs = static_cast<double>(opt.block_size);
    res.hit_tok_pct = mgr.prompt_tokens() > 0
                          ? 100.0 * static_cast<double>(cross_blocks) * bs / static_cast<double>(mgr.prompt_tokens())
                          : 0.0;
    res.self_tok_pct = mgr.prompt_tokens() > 0
                           ? 100.0 * static_cast<double>(res.self_hit_blocks) * bs /
                                 static_cast<double>(mgr.prompt_tokens())
                           : 0.0;
    res.evictions = alloc.num_evictions();
    res.revivals = alloc.num_revivals();
    res.preemptions = sched.num_preemptions();
    res.preempted_tokens = sched.num_preempted_tokens();
    res.cow_copies = mgr.num_cow_copies();
    res.prefill_tokens = prefill_tokens;
    for(const auto& sp : specs)
        res.ideal_tokens += static_cast<uint64_t>(sp.prompt.size());
    res.prefill_amp_pct = res.ideal_tokens > 0
                              ? 100.0 * static_cast<double>(res.prefill_tokens) / static_cast<double>(res.ideal_tokens)
                              : 0.0;
    res.waste_tokens = waste_tokens;
    res.alloc_tokens = alloc_tokens;
    res.waste_pct = alloc_tokens > 0
                        ? 100.0 * static_cast<double>(waste_tokens) / static_cast<double>(alloc_tokens)
                        : 0.0;
    res.peak_util_pct = 100.0 * static_cast<double>(peak_used) / static_cast<double>(opt.blocks);
    res.avg_util_pct = hook_samples > 0
                           ? 100.0 * static_cast<double>(sum_used) /
                                 (static_cast<double>(hook_samples) * static_cast<double>(opt.blocks))
                           : 0.0;
    res.avg_cached_pct = hook_samples > 0
                             ? 100.0 * static_cast<double>(sum_cached_free) /
                                   (static_cast<double>(hook_samples) * static_cast<double>(opt.blocks))
                             : 0.0;
    res.steps = sched.num_steps();

    for(const auto& tr : traces)
    {
        if(tr.req->s == ReqState::FINISHED) res.gen_tokens += tr.req->num_generated_tokens;
    }
    res.tok_per_step = res.steps > 0 ? static_cast<double>(res.gen_tokens) / static_cast<double>(res.steps) : 0.0;
    if(!ttfts_ms.empty())
    {
        res.avg_ttft_ms = std::accumulate(ttfts_ms.begin(), ttfts_ms.end(), 0.0) / static_cast<double>(ttfts_ms.size());
        res.p99_ttft_ms = percentile(ttfts_ms, 0.99);
    }
    res.itl_p50_ms = percentile(itls_ms, 0.50);
    res.itl_p99_ms = percentile(itls_ms, 0.99);
    res.throughput_tok_s = sim_time_ms > 0.0 ? static_cast<double>(res.gen_tokens) / (sim_time_ms / 1000.0) : 0.0;
    res.wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // 实测阶段耗时：直接取 Scheduler 内部的 steady_clock 累计值
    const long long steps = sched.num_steps();
    if(steps > 0)
    {
        res.sched_us_per_step = static_cast<double>(sched.total_sched_ns()) / static_cast<double>(steps) / 1000.0;
        res.exec_us_per_step = static_cast<double>(sched.total_exec_ns()) / static_cast<double>(steps) / 1000.0;
        const double tot = res.sched_us_per_step + res.exec_us_per_step;
        res.sched_pct = tot > 0.0 ? 100.0 * res.sched_us_per_step / tot : 0.0;
        res.work_us_per_step = static_cast<double>(sched.total_work_ns()) / static_cast<double>(steps) / 1000.0;
        res.wait_us_per_step = static_cast<double>(sched.total_wait_ns()) / static_cast<double>(steps) / 1000.0;
        res.bp_us_per_step = static_cast<double>(sched.pipe_backpressure_ns()) / static_cast<double>(steps) / 1000.0;
        res.disp_us_per_step = static_cast<double>(sched.pipe_dispatch_ns()) / static_cast<double>(steps) / 1000.0;
        res.idle_us_per_step = static_cast<double>(sched.pipe_idle_ns()) / static_cast<double>(steps) / 1000.0;
        res.handoff_us_per_step = static_cast<double>(sched.pipe_handoff_ns()) / static_cast<double>(steps) / 1000.0;
        res.sample_us_per_step = static_cast<double>(sched.sample_us_total()) / static_cast<double>(steps);
        res.bp_spins_per_step = static_cast<double>(sched.pipe_bp_spins()) / static_cast<double>(steps);
    }

    // 成本注入精度（实际等待 / 请求等待）
    const long long req_us = sched.injected_sched_us_requested() + sched.injected_exec_us_requested();
    const long long act_us = sched.injected_sched_us_achieved() + sched.injected_exec_us_achieved();
    res.inject_req_us = req_us;
    res.inject_ratio = req_us > 0 ? static_cast<double>(act_us) / static_cast<double>(req_us) : 1.0;
    res.avg_running = hook_samples > 0 ? static_cast<double>(sum_running) / static_cast<double>(hook_samples) : 0.0;
    res.avg_sched_tokens = hook_samples > 0
                               ? static_cast<double>(sum_sched_tokens) / static_cast<double>(hook_samples)
                               : 0.0;
    return res;
}

static void print_header(bool csv, bool timed)
{
    if(csv)
    {
        printf("workload,policy,prefix,chunked,budget,blocks,block_size,capacity_tokens,q_blk,hit_blk,hit_pct,evict,revive,preempt,peak_util,steps,gen_tok,tok_per_step,avg_ttft_ms,p99_ttft_ms,itl_p50_ms,itl_p99_ms,throughput_tok_s,hit_tok_pct,self_tok_pct,prefill_tok,ideal_tok,pfill_amp_pct,preempted_tok,waste_pct,sched_us,exec_us,sched_pct,inject_req_us,inject_ratio%s\n",
               timed ? ",wall_ms" : "");
    }
    else
    {
        printf("%-9s %-4s %-3s %-3s %4s %4s %6s %6s %5s %5s %4s %6s %6s %7s %7s %7s %7s %8s %7s %6s %6s %7s %7s %7s %6s %8s %5s%s\n",
               "workload", "pol", "pre", "chk", "bgt", "blks", "hit%", "evict", "rev", "preem",
               "stps", "tok/st", "ttft", "ttft99", "itl50", "itl99", "tok/s", "peak%",
               "hitT%", "self%", "waste%", "pfill%", "sch_us", "exe_us", "sch%", "inj_us", "inj_r", timed ? "   ms" : "");
    }
}

static void print_row(const BenchResult& r, bool csv, bool timed)
{
    if(csv)
    {
        printf("%s,%s,%s,%s,%d,%d,%d,%d,%llu,%llu,%.2f,%llu,%llu,%d,%.2f,%lld,%lld,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,%llu,%.2f,%llu,%.2f,%.2f,%.2f,%.1f,%lld,%.3f",
               r.workload.c_str(), r.policy_name.c_str(), r.prefix_on ? "on" : "off",
               r.chunked_on ? "on" : "off", r.budget, r.blocks, r.block_size, r.capacity_tokens,
               static_cast<unsigned long long>(r.query_blocks), static_cast<unsigned long long>(r.hit_blocks),
               r.hit_pct, static_cast<unsigned long long>(r.evictions),
               static_cast<unsigned long long>(r.revivals), r.preemptions, r.peak_util_pct,
               r.steps, r.gen_tokens, r.tok_per_step,
               r.avg_ttft_ms, r.p99_ttft_ms, r.itl_p50_ms, r.itl_p99_ms, r.throughput_tok_s,
               r.hit_tok_pct, r.self_tok_pct,
               static_cast<unsigned long long>(r.prefill_tokens),
               static_cast<unsigned long long>(r.ideal_tokens), r.prefill_amp_pct,
               static_cast<unsigned long long>(r.preempted_tokens), r.waste_pct,
               r.sched_us_per_step, r.exec_us_per_step, r.sched_pct,
               r.inject_req_us, r.inject_ratio);
        if(timed) printf(",%.2f", r.wall_ms);
        printf("\n");
    }
    else
    {
        printf("%-9s %-4s %-3s %-3s %4d %4d %5.1f%% %6llu %5llu %5d %4lld %6.2f %6.1f %7.1f %7.1f %7.1f %7.1f %7.1f%% %6.1f%% %5.2f%% %6.1f%% %7.2f %7.2f %5.1f%%",
               r.workload.c_str(), r.policy_name.c_str(), r.prefix_on ? "on" : "off",
               r.chunked_on ? "on" : "off", r.budget, r.blocks,
               r.hit_pct, static_cast<unsigned long long>(r.evictions),
               static_cast<unsigned long long>(r.revivals), r.preemptions,
               r.steps, r.tok_per_step,
               r.avg_ttft_ms, r.p99_ttft_ms, r.itl_p50_ms, r.itl_p99_ms, r.throughput_tok_s,
               r.peak_util_pct, r.hit_tok_pct, r.self_tok_pct, r.waste_pct, r.prefill_amp_pct,
               r.sched_us_per_step, r.exec_us_per_step, r.sched_pct,
               (double)r.inject_req_us, r.inject_ratio);
        if(timed) printf(" %6.1f", r.wall_ms);
        printf("\n");
    }
}

static void usage(const char* argv0)
{
    printf("usage: %s [options]\n", argv0);
    printf("  --workload <sysprompt|chat|zipf|mixed>  workload type (default: zipf)\n");
    printf("  --blocks N                              physical block pool size (default: 32)\n");
    printf("  --capacity-tokens N                     derive blocks = N / block_size (overrides --blocks)\n");
    printf("  --block-size N                          tokens per block (default: 16)\n");
    printf("  --watermark-ratio R                     watermark as a ratio of total blocks (e.g. 0.1);\n");
    printf("                                          overrides --watermark, required for block-size sweeps\n");
    printf("  --policy <fifo|lru>                     free block eviction policy (default: lru)\n");
    printf("  --prefix <on|off>                       enable prefix caching (default: on)\n");
    printf("  --chunked <on|off>                      enable chunked prefill (default: off)\n");
    printf("  --budget N                              max_num_batched_tokens when chunked=on\n");
    printf("  --max-seqs N                            max_num_seqs limit (0=unlimited)\n");
    printf("  --reserve N                             waiting_token_reserve (default: 0)\n");
    printf("  --overcommit <on|off>                   admit by preempting running tail instead of blocking\n");
    printf("                                          (needs --max-seqs N > 0; default: off)\n");
    printf("  --adaptive-admission <on|off>           shrink this step's chunk to fit instead of\n");
    printf("                                          refusing the request (default: off)\n");
    printf("  --cost-ratio R                          inject stage cost so that sched:exec = R:(1-R)\n");
    printf("                                          (e.g. 0.05 / 0.20 / 0.50; default: off)\n");
    printf("  --cost-per-step-us N                    total injected cost per step (default: 200)\n");
    printf("  --sched-base-us / --sched-per-req-us N  explicit cost model, overrides --cost-ratio\n");
    printf("  --exec-base-us / --exec-per-token-us N  explicit cost model, overrides --cost-ratio\n");
    printf("  --cost-sweep                            sweep sched ratio 5%% / 20%% / 50%% (needs Release)\n");
    printf("  --pipeline <on|off>                     double-buffered pipeline (offload GPU occupancy)\n");
    printf("  --pipeline-sweep                        serial vs pipelined at ratio 5%%/20%%/50%%\n");
    printf("  --sample-per-req-us N                   per-request GPU sampling cost (default: 0)\n");
    printf("  --sample-sweep                          serial vs pipelined while sampling gets expensive\n");
    printf("  --pipe-attr                             attribute per-step pipeline overhead\n");
    printf("  --requests N                            requests for sysprompt/zipf/mixed (default: 80)\n");
    printf("  --sessions N                            sessions for chat (default: 8)\n");
    printf("  --turns N                               turns per session for chat (default: 6)\n");
    printf("  --seed N                                RNG seed (default: 42)\n");
    printf("  --workers N                             worker threads (default: 1)\n");
    printf("  --sweep                                 run FIFO vs LRU vs prefix-off sweep\n");
    printf("  --chunked-sweep                         run chunked prefill off vs on (TTFT/ITL/throughput)\n");
    printf("  --matrix-sweep                          full matrix: {chat,mixed} x {8,16,32} x {on,off} x 3 caps x 5 seeds\n");
    printf("  --phase0-sweep                          legacy subset of --matrix-sweep (chat only, 3 seeds)\n");
    printf("  --csv                                   CSV output\n");
    printf("  --timed                                 include wall-clock milliseconds\n");
}

int main(int argc, char** argv)
{
    BenchOptions opt;
    for(int i = 1; i < argc; ++i)
    {
        auto next_arg = [&]() -> const char*
        {
            if(i + 1 >= argc)
            {
                fprintf(stderr, "missing value for %s\n", argv[i]);
                std::exit(2);
            }
            return argv[++i];
        };

        if(std::strcmp(argv[i], "--blocks") == 0)
            opt.blocks = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--capacity-tokens") == 0)
            opt.capacity_tokens = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--block-size") == 0)
            opt.block_size = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--watermark-ratio") == 0)
            opt.watermark_ratio = std::atof(next_arg());
        else if(std::strcmp(argv[i], "--policy") == 0)
        {
            const char* p = next_arg();
            opt.policy = (std::strcmp(p, "fifo") == 0) ? FreePolicy::FIFO : FreePolicy::LRU;
        }
        else if(std::strcmp(argv[i], "--prefix") == 0)
        {
            const char* p = next_arg();
            opt.prefix_on = (std::strcmp(p, "off") != 0);
        }
        else if(std::strcmp(argv[i], "--chunked") == 0)
        {
            const char* p = next_arg();
            opt.chunked_prefill = (std::strcmp(p, "on") == 0);
        }
        else if(std::strcmp(argv[i], "--budget") == 0)
            opt.token_budget = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--max-seqs") == 0)
            opt.max_num_seqs = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--reserve") == 0)
            opt.waiting_reserve = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--overcommit") == 0)
        {
            const char* p = next_arg();
            opt.overcommit = (std::strcmp(p, "off") != 0);
        }
        else if(std::strcmp(argv[i], "--adaptive-admission") == 0)
        {
            const char* p = next_arg();
            opt.adaptive_admission = (std::strcmp(p, "off") != 0);
        }
        else if(std::strcmp(argv[i], "--cost-ratio") == 0)
            opt.cost_ratio = std::atof(next_arg());
        else if(std::strcmp(argv[i], "--cost-per-step-us") == 0)
            opt.cost_per_step_us = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--sched-base-us") == 0)
            opt.sched_base_us = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--sched-per-req-us") == 0)
            opt.sched_per_req_us = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--exec-base-us") == 0)
            opt.exec_base_us = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--exec-per-token-us") == 0)
            opt.exec_per_token_us = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--sample-per-req-us") == 0)
            opt.sample_per_req_us = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--sample-sweep") == 0)
            opt.sample_sweep = true;
        else if(std::strcmp(argv[i], "--cost-sweep") == 0)
            opt.cost_sweep = true;
        else if(std::strcmp(argv[i], "--pipeline") == 0)
        {
            const char* p = next_arg();
            opt.pipeline = (std::strcmp(p, "off") != 0);
        }
        else if(std::strcmp(argv[i], "--pipeline-sweep") == 0)
            opt.pipeline_sweep = true;
        else if(std::strcmp(argv[i], "--pipe-attr") == 0)
            opt.pipe_attr = true;
        else if(std::strcmp(argv[i], "--workload") == 0)
            opt.workload = next_arg();
        else if(std::strcmp(argv[i], "--requests") == 0)
            opt.num_requests = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--sessions") == 0)
            opt.sessions = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--turns") == 0)
            opt.turns = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--seed") == 0)
            opt.seed = static_cast<uint32_t>(std::strtoul(next_arg(), nullptr, 10));
        else if(std::strcmp(argv[i], "--workers") == 0)
            opt.workers = std::atoi(next_arg());
        else if(std::strcmp(argv[i], "--csv") == 0)
            opt.csv = true;
        else if(std::strcmp(argv[i], "--sweep") == 0)
            opt.sweep = true;
        else if(std::strcmp(argv[i], "--chunked-sweep") == 0)
            opt.chunked_sweep = true;
        else if(std::strcmp(argv[i], "--phase0-sweep") == 0)
            opt.phase0_sweep = true;
        else if(std::strcmp(argv[i], "--matrix-sweep") == 0)
            opt.matrix_sweep = true;
        else if(std::strcmp(argv[i], "--timed") == 0)
            opt.timed = true;
        else if(std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0)
        {
            usage(argv[0]);
            return 0;
        }
        else
        {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    // 按容量反推块数：block_size 扫描必须固定 token 容量，否则"更细的块"= "更少的显存"，结论反了
    auto apply_capacity = [](BenchOptions& o)
    {
        if(o.capacity_tokens > 0 && o.block_size > 0)
            o.blocks = std::max(1, o.capacity_tokens / o.block_size);
        return o;
    };
    opt = apply_capacity(opt);

    if(opt.sample_sweep)
    {
        // 采样成本扫描：固定 sched 比例 20%，让采样从 0 涨到 200µs/请求，
        // 看串行与流水线的墙钟如何分叉。这是"异步调度是否值得"的直接判据。
        BenchOptions base = opt;
        base.sample_sweep = false;
        base.cost_ratio = -1.0;
        base.sched_base_us = base.sched_per_req_us = 0;
        base.exec_base_us = base.exec_per_token_us = 0;
        base.sample_per_req_us = 0;
        BenchResult probe = run_once(base, build_workload(base));

        const int seqs = std::max(1, static_cast<int>(probe.avg_running + 0.5));
        const int toks = std::max(1, static_cast<int>(probe.avg_sched_tokens + 0.5));

        printf("sample_us/req  serial     pipelined   saved      saved%%   sched%%   efficiency\n");
        for(int smp : {0, 20, 50, 100, 200})
        {
            BenchOptions o = base;
            o.exec_per_token_us = std::max(1, opt.cost_per_step_us / toks);
            o.exec_base_us = 0;
            o.sched_per_req_us = std::max(1, static_cast<int>(static_cast<double>(opt.cost_per_step_us) * 0.20 / seqs + 0.5));
            o.sample_per_req_us = smp;

            BenchOptions o_serial = o;
            o_serial.pipeline = false;
            BenchResult rs = run_once(o_serial, build_workload(o_serial));

            BenchOptions o_pipe = o;
            o_pipe.pipeline = true;
            BenchResult rp = run_once(o_pipe, build_workload(o_pipe));

            const double steps = static_cast<double>(rs.steps);
            const double ssum = rs.sched_us_per_step * steps / 1000.0;
            const double wsum = rs.work_us_per_step * steps / 1000.0;
            const double esum = rs.wait_us_per_step * steps / 1000.0;
            const double bound = std::min(ssum + wsum, esum);
            const double saved = rs.wall_ms - rp.wall_ms;
            const double eff = bound > 0.0 ? saved / bound : 0.0;

            if(opt.csv)
            {
                printf("sample-sweep,%d,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%.1f,%.1f,%.3f\n",
                       smp, rs.wall_ms, rp.wall_ms, saved, bound,
                       rs.wall_ms > 0.0 ? 100.0 * saved / rs.wall_ms : 0.0,
                       rs.sched_us_per_step, rs.sample_us_per_step,
                       rs.wait_us_per_step - rs.sample_us_per_step, eff);
            }
            else
            {
                printf("%6d        %8.2fms %8.2fms  %7.2fms  %5.1f%%   %5.1f%%    %.3f  "
                       "[sched=%.0f sample=%.0f fwd=%.0f]\n",
                       smp, rs.wall_ms, rp.wall_ms, saved,
                       rs.wall_ms > 0.0 ? 100.0 * saved / rs.wall_ms : 0.0,
                       rs.sched_pct, eff,
                       rs.sched_us_per_step, rs.sample_us_per_step,
                       rs.wait_us_per_step - rs.sample_us_per_step);
            }
        }
        return 0;
    }

    if(opt.pipe_attr)
    {
        // 开销归因：同一注入配置下分别跑 serial / pipelined，把每步耗时拆开
        BenchOptions base = opt;
        base.pipe_attr = false;
        base.cost_ratio = -1.0;
        base.sched_base_us = base.sched_per_req_us = 0;
        base.exec_base_us = base.exec_per_token_us = 0;
        BenchResult probe = run_once(base, build_workload(base));

        BenchOptions o = base;
        derive_cost_model(o, opt.cost_ratio >= 0.0 ? opt.cost_ratio : 0.50, opt.cost_per_step_us,
                          static_cast<int>(probe.avg_running + 0.5),
                          static_cast<int>(probe.avg_sched_tokens + 0.5));

        BenchOptions o_serial = o;
        o_serial.pipeline = false;
        BenchResult rs = run_once(o_serial, build_workload(o_serial));

        BenchOptions o_pipe = o;
        o_pipe.pipeline = true;
        BenchResult rp = run_once(o_pipe, build_workload(o_pipe));

        const double steps = static_cast<double>(rs.steps);
        printf("=== pipeline attribution (ratio=%.2f, %lld steps) ===\n",
               o.cost_ratio, rs.steps);
        printf("serial   : wall=%8.2fms  sched=%7.2fus  work=%5.2fus  wait=%8.2fus  (of which sample=%7.2fus)\n",
               rs.wall_ms, rs.sched_us_per_step, rs.work_us_per_step, rs.wait_us_per_step, rs.sample_us_per_step);
        printf("           per-step total = %.2fus  (sched+work+wait)\n",
               rs.sched_us_per_step + rs.work_us_per_step + rs.wait_us_per_step);
        printf("pipelined: wall=%8.2fms  sched=%7.2fus  work=%5.2fus  wait=%8.2fus\n",
               rp.wall_ms, rp.sched_us_per_step, rp.work_us_per_step, rp.wait_us_per_step);
        printf("           per-step total = %.2fus  (main thread only)\n",
               rp.sched_us_per_step + rp.work_us_per_step);
        printf("pipeline overhead per step:\n");
        printf("  dispatch total   = %7.2fus  (of which backpressure = %7.2fus)\n",
               rp.disp_us_per_step, rp.bp_us_per_step);
        printf("  backpressure spins= %6.0f/step  (<10 => 是线程被抢占，不是真等 worker)\n",
               rp.bp_spins_per_step);
        printf("  exec wait actual = %7.2fus  (requested = %7.2fus, overshoot = %+.1f%%)\n",
               rp.exec_us_per_step, rp.wait_us_per_step,
               rp.wait_us_per_step > 0 ? 100.0 * (rp.exec_us_per_step / rp.wait_us_per_step - 1.0) : 0.0);
        printf("  worker idle      = %7.2fus  (time waiting for FILLED)\n", rp.idle_us_per_step);
        printf("  wakeup handoff   = %7.2fus  (fill timestamp -> worker acquires)\n", rp.handoff_us_per_step);
        printf("  unattributed gap = %7.2fus\n",
               rp.wall_ms * 1000.0 / steps - rp.sched_us_per_step - rp.work_us_per_step);
        printf("ideal pipelined  = %8.2fms  (max(Σsched+Σwork, Σwait))\n",
               std::max((rs.sched_us_per_step + rs.work_us_per_step) * steps,
                        rs.wait_us_per_step * steps) /
                   1000.0);
        return 0;
    }

    if(opt.pipeline_sweep)
    {
        // 串行 vs 流水线对照：同一注入量、同一 workload，只切换 in-flight 的执行方式。
        // efficiency = (串行 - 流水线) / min(Σsched, Σexec)，理论上限 1.0。
        BenchOptions base = opt;
        base.pipeline_sweep = false;
        base.cost_ratio = -1.0;
        base.sched_base_us = base.sched_per_req_us = 0;
        base.exec_base_us = base.exec_per_token_us = 0;
        BenchResult probe = run_once(base, build_workload(base));

        for(double ratio : {0.05, 0.20, 0.50})
        {
            BenchOptions o = base;
            derive_cost_model(o, ratio, opt.cost_per_step_us,
                              static_cast<int>(probe.avg_running + 0.5),
                              static_cast<int>(probe.avg_sched_tokens + 0.5));

            BenchOptions o_serial = o;
            o_serial.pipeline = false;
            BenchResult rs = run_once(o_serial, build_workload(o_serial));

            BenchOptions o_pipe = o;
            o_pipe.pipeline = true;
            BenchResult rp = run_once(o_pipe, build_workload(o_pipe));

            // 上界必须用"主线串行部分"（sched + work）与"可重叠部分"（wait）取小。
            // 只算 sched 会高估 —— 采样/提交也在主线上，无法与 GPU 重叠。
            const double ssum = rs.sched_us_per_step * static_cast<double>(rs.steps) / 1000.0;
            const double wsum = rs.work_us_per_step * static_cast<double>(rs.steps) / 1000.0;
            const double esum = rs.wait_us_per_step * static_cast<double>(rs.steps) / 1000.0;
            const double bound = std::min(ssum + wsum, esum);
            const double save = rs.wall_ms - rp.wall_ms;
            const double eff = bound > 0.0 ? save / bound : 0.0;

            if(opt.csv)
            {
                printf("pipe-sweep,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%.1f,%.3f,%.2f,%.2f,%.1f,%.1f\n",
                       ratio, rs.wall_ms, rp.wall_ms, save, bound, ssum, wsum, esum, eff,
                       rs.steps > 0 ? 100.0 * ssum / (ssum + wsum + esum) : 0.0,
                       rp.sched_pct, rs.work_us_per_step, rs.wait_us_per_step);
            }
            else
            {
                printf("ratio=%.2f  serial=%8.2fms  pipelined=%8.2fms  saved=%7.2fms  "
                       "bound=%7.2fms  efficiency=%5.3f  [sched=%.1f work=%.1f wait=%.1f ms]\n",
                       ratio, rs.wall_ms, rp.wall_ms, save, bound, eff, ssum, wsum, esum);
            }
        }
        return 0;
    }

    print_header(opt.csv, opt.timed);

    if(opt.cost_sweep)
    {
#ifndef NDEBUG
        fprintf(stderr, "[cost] WARNING: Debug build detected — CPU side is ~10x slower than\n"
                        "       Release, so measured ratios are distorted. Use -DCMAKE_BUILD_TYPE=Release.\n");
#endif
        // 比例扫描：先在无注入下跑一遍拿到 avg_running / tok_per_step，再按目标比例推导注入参数。
        // 注意：必须在 Release 下跑，Debug 会把真实 sched 开销放大 10 倍，比例失真。
        BenchOptions base = opt;
        base.cost_sweep = false;
        base.cost_ratio = -1.0;
        base.sched_base_us = base.sched_per_req_us = 0;
        base.exec_base_us = base.exec_per_token_us = 0;
        auto specs = build_workload(base);
        BenchResult baseline = run_once(base, specs);

        const int total_us = opt.cost_per_step_us;
        for(double ratio : {0.05, 0.20, 0.50})
        {
            BenchOptions o = opt;
            o.cost_sweep = false;
            derive_cost_model(o, ratio, total_us,
                              static_cast<int>(baseline.avg_running + 0.5),
                              static_cast<int>(baseline.avg_sched_tokens + 0.5));
            BenchResult r = run_once(o, build_workload(o));
            print_row(r, opt.csv, opt.timed);
        }
        return 0;
    }

    if(opt.cost_ratio >= 0.0)
    {
        // 单点：先跑基线拿到规模，再推导注入参数
        BenchOptions probe = opt;
        probe.cost_ratio = -1.0;
        BenchResult baseline = run_once(probe, build_workload(probe));
        opt.sched_base_us = opt.sched_per_req_us = 0;
        opt.exec_base_us = opt.exec_per_token_us = 0;
        derive_cost_model(opt, opt.cost_ratio, opt.cost_per_step_us,
                          static_cast<int>(baseline.avg_running + 0.5),
                          static_cast<int>(baseline.avg_sched_tokens + 0.5));
        if(!opt.csv)
        {
            fprintf(stderr, "[cost] ratio=%.2f  avg_running=%.1f  avg_tokens/step=%.1f  "
                            "-> sched_per_req=%dus  exec_per_token=%dus\n",
                    opt.cost_ratio, baseline.avg_running, baseline.avg_sched_tokens,
                    opt.sched_per_req_us, opt.exec_per_token_us);
        }
    }

    if(opt.matrix_sweep)
    {
        // 完整矩阵：workload × 容量 × block_size × prefix × seed
        //   chat  = 实验组（多轮对话，跨请求前缀复用高）
        //   mixed = 阴性对照（每条 prompt 独立随机，跨请求复用应恒为 0）
        // watermark_ratio=0 是故意的：水位的作用本就是"避免抢占"，要观测抢占机制本身
        // 就不能给余量；宽松档 peak 仅 ~37%，水位取值不影响该档结果。
        const std::vector<std::string> wls = {"chat", "mixed"};
        const std::vector<int> caps = {4096, 1536, 1024};
        const std::vector<int> bss = {8, 16, 32};
        const std::vector<uint32_t> seeds = {42, 123, 2024, 9999, 65535};
        for(const auto& wl : wls)
        {
            for(uint32_t sd : seeds)
            {
                for(int cap : caps)
                {
                    for(int bs : bss)
                    {
                        for(int pre = 0; pre < 2; ++pre)
                        {
                            BenchOptions o = opt;
                            o.workload = wl;
                            o.seed = sd;
                            o.capacity_tokens = cap;
                            o.block_size = bs;
                            o.policy = FreePolicy::LRU;
                            o.prefix_on = (pre == 1);
                            o.watermark_ratio = 0.0;
                            o.chunked_prefill = false;
                            o.token_budget = 0;
                            o.max_num_seqs = 0;
                            o.waiting_reserve = 0;
                            o = apply_capacity(o);
                            auto specs = build_workload(o);
                            print_row(run_once(o, specs), opt.csv, opt.timed);
                        }
                    }
                }
            }
        }
        return 0;
    }

    if(opt.phase0_sweep)
    {
        // 向后兼容：旧的 Phase 0 子集（仅 chat / 3 seed）
        const std::vector<int> caps = {4096, 1536, 1024};
        const std::vector<int> bss = {8, 16, 32};
        const std::vector<uint32_t> seeds = {42, 123, 2024};
        for(uint32_t sd : seeds)
        {
            for(int cap : caps)
            {
                for(int bs : bss)
                {
                    for(int pre = 0; pre < 2; ++pre)
                    {
                        BenchOptions o = opt;
                        o.workload = "chat";
                        o.seed = sd;
                        o.capacity_tokens = cap;
                        o.block_size = bs;
                        o.policy = FreePolicy::LRU;
                        o.prefix_on = (pre == 1);
                        o.watermark_ratio = 0.0;
                        o.chunked_prefill = false;
                        o.token_budget = 0;
                        o.max_num_seqs = 0;
                        o.waiting_reserve = 0;
                        o = apply_capacity(o);
                        auto specs = build_workload(o);
                        print_row(run_once(o, specs), opt.csv, opt.timed);
                    }
                }
            }
        }
        return 0;
    }

    if(opt.chunked_sweep)
    {
        BenchOptions base = opt;
        base.workload = "mixed";
        base.blocks = 256;
        base.num_requests = 50;
        base.policy = FreePolicy::LRU;
        base.prefix_on = true;
        base.max_num_seqs = 16;
        auto specs = build_workload(base);

        // 改造前：关闭 chunked prefill（整条长 prompt 一步算完，阻塞同批 decode）
        BenchOptions o_off = base;
        o_off.chunked_prefill = false;
        o_off.token_budget = 0;
        print_row(run_once(o_off, specs), opt.csv, opt.timed);

        // 改造后：开启 chunked prefill，对比不同 token budget（32 / 64 / 128）
        for(int bgt : {32, 64, 128})
        {
            BenchOptions o_on = base;
            o_on.chunked_prefill = true;
            o_on.token_budget = bgt;
            o_on.waiting_reserve = std::min(16, bgt / 4);
            print_row(run_once(o_on, specs), opt.csv, opt.timed);
        }
        return 0;
    }

    if(opt.sweep)
    {
        const std::vector<std::string> workloads = {"sysprompt", "chat", "zipf"};
        const std::vector<int> pool_sizes = {24, 32, 48, 64};
        for(const auto& wl : workloads)
        {
            BenchOptions base = opt;
            base.workload = wl;
            auto specs = build_workload(base);

            for(int blocks : pool_sizes)
            {
                BenchOptions o_off = base;
                o_off.blocks = blocks;
                o_off.policy = FreePolicy::LRU;
                o_off.prefix_on = false;
                print_row(run_once(o_off, specs), opt.csv, opt.timed);

                BenchOptions o_fifo = base;
                o_fifo.blocks = blocks;
                o_fifo.policy = FreePolicy::FIFO;
                o_fifo.prefix_on = true;
                print_row(run_once(o_fifo, specs), opt.csv, opt.timed);

                BenchOptions o_lru = base;
                o_lru.blocks = blocks;
                o_lru.policy = FreePolicy::LRU;
                o_lru.prefix_on = true;
                print_row(run_once(o_lru, specs), opt.csv, opt.timed);
            }
        }
        return 0;
    }

    auto specs = build_workload(opt);
    print_row(run_once(opt, specs), opt.csv, opt.timed);
    return 0;
}
