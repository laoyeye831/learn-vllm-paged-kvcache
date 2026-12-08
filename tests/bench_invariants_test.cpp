// tests/bench_invariants_test.cpp
// 基准结论的排序不变式（order invariants），刻意不做数字回归。
//
// 为什么不比绝对数字：命中率/步数会随编译器、标准库、CPU 漂移，锁死具体值会把 CI 变成
// 噪声检测器。但"谁应该大于谁"是结构性的、跨平台稳定的。
//
// 这里覆盖 docs/BENCHMARKS.md 中被当作结论引用的每一处比较。
#include "kvcache.h"
#include "test_util.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

namespace
{

struct Spec
{
    std::vector<int> prompt;
    int max_new{0};
};

struct Run
{
    int steps{0};
    double hit_tok_pct{0.0};  // 跨请求复用（token 加权）
    double self_tok_pct{0.0}; // 抢占后复用自己旧块
    double pfill_pct{0.0};    // 实际 prefill 计算量 / ideal
    double waste_pct{0.0};    // 尾块浪费（时间加权）
    uint64_t preemptions{0};
};

std::vector<int> range_tokens(int n, int base)
{
    std::vector<int> v(static_cast<size_t>(n));
    for(int i = 0; i < n; ++i)
        v[static_cast<size_t>(i)] = base + i;
    return v;
}

// chat 式多轮：同一会话的历史严格作为前缀增长 → 跨请求复用高
std::vector<Spec> chat_specs(int sessions, int turns, int base_hist)
{
    std::vector<Spec> specs;
    std::vector<std::vector<int>> hist(static_cast<size_t>(sessions), range_tokens(base_hist, 1));
    for(int t = 0; t < turns; ++t)
    {
        for(int s = 0; s < sessions; ++s)
        {
            auto& h = hist[static_cast<size_t>(s)];
            for(int i = 0; i < 20; ++i)
                h.push_back(900000 + t * 1000 + s * 40 + i); // 每轮追加互不相同的用户段
            specs.push_back(Spec{h, 8});
            for(int i = 0; i < 8; ++i)
                h.push_back(800000 + i); // 模拟已生成的回复，进入下一轮历史
        }
    }
    return specs;
}

// mixed 式：每条 prompt 独立随机 → 跨请求复用结构性为 0
std::vector<Spec> mixed_specs(int n)
{
    std::vector<Spec> specs;
    unsigned s = 12345u;
    for(int i = 0; i < n; ++i)
    {
        Spec sp;
        const int len = 40 + (i % 3) * 16;
        for(int k = 0; k < len; ++k)
        {
            s = s * 1103515245u + 12345u;
            sp.prompt.push_back(static_cast<int>(s % 100000u));
        }
        sp.max_new = 8;
        specs.push_back(std::move(sp));
    }
    return specs;
}

Run run_specs(const std::vector<Spec>& specs, int blocks, int block_size, bool prefix_on, int max_seqs,
              bool overcommit = false)
{
    BlockAllocator alloc(blocks, block_size, FreePolicy::LRU);
    BlockManager mgr(&alloc, BlockManagerConfig{prefix_on});
    SchedulerConfig cfg;
    cfg.max_num_seqs = max_seqs;
    cfg.enable_overcommit = overcommit; // 需要 max_seqs>0 才生效，否则会活锁
    cfg.watermark_ratio = 0.0;          // 观测抢占机制本身，不给安全余量
    Scheduler sched(mgr, cfg);
    sched.set_sampler(fake_sample);

    uint64_t waste = 0, allocd = 0, prefill_tokens = 0;
    sched.set_step_hook([&](const Scheduler& s)
                        {
        prefill_tokens += static_cast<uint64_t>(s.last_step_prefill_tokens());
        for(const auto& r : s.running())
        {
            const uint64_t slots = static_cast<uint64_t>(r->block_table.size()) * static_cast<uint64_t>(block_size);
            const uint64_t seq = static_cast<uint64_t>(r->num_computed_tokens);
            if(slots > seq)
            {
                waste += slots - seq;
                allocd += slots;
            }
        } });

    uint64_t ideal = 0;
    for(const auto& sp : specs)
    {
        ideal += static_cast<uint64_t>(sp.prompt.size());
        auto r = std::make_shared<Request>();
        r->all_tokens = sp.prompt;
        r->max_new_tokens = sp.max_new;
        sched.add_request(r);
    }
    const int steps = run_until_done(sched, 50000);
    CHECK(steps > 0); // 必须收敛

    Run out;
    out.steps = steps;
    out.preemptions = static_cast<uint64_t>(sched.num_preemptions());
    const uint64_t hits = mgr.prefix_cache_hits();
    const uint64_t self_hits = mgr.prefix_cache_self_hits();
    const uint64_t cross = hits - self_hits;
    const double bs = static_cast<double>(block_size);
    const double prompt_seen = static_cast<double>(mgr.prompt_tokens());
    out.hit_tok_pct = prompt_seen > 0 ? 100.0 * static_cast<double>(cross) * bs / prompt_seen : 0.0;
    out.self_tok_pct = prompt_seen > 0 ? 100.0 * static_cast<double>(self_hits) * bs / prompt_seen : 0.0;
    out.pfill_pct = ideal > 0 ? 100.0 * static_cast<double>(prefill_tokens) / static_cast<double>(ideal) : 100.0;
    out.waste_pct = allocd > 0 ? 100.0 * static_cast<double>(waste) / static_cast<double>(allocd) : 0.0;
    return out;
}

} // namespace

// 1) 阴性对照 + 自我复用分离：
//    两个互不共享前缀的请求，人为制造抢占，让被抢占者复活自己的旧块。
//    此时 cross hits 必须为 0（无跨请求复用），self hits 必须 > 0。
//    这条同时覆盖 docs/BENCHMARKS.md §3 的两个结论：
//      - mixed 负载的 hitT 结构性为 0；
//      - 自我复用真实存在，所以必须单列，否则会被误算成缓存收益。
void test_self_reuse_is_counted_separately()
{
    BlockAllocator alloc(8, 16, FreePolicy::LRU);
    BlockManager mgr(&alloc, BlockManagerConfig{true});
    SchedulerConfig cfg;
    cfg.watermark_ratio = 0.0;
    Scheduler sched(mgr, cfg);
    sched.set_sampler(fake_sample);

    auto make = [](int base, int max_new)
    {
        auto r = std::make_shared<Request>();
        r->all_tokens = range_tokens(16, base); // 恰好 1 个满块
        r->max_new_tokens = max_new;
        return r;
    };
    auto a = make(1000, 6);
    auto b = make(2000, 6); // 前缀与 a 完全不同 → 不可能跨请求命中
    sched.add_request(a);
    sched.add_request(b);

    sched.step(); // 两个请求各占 1 块
    EXPECT_EQ(alloc.num_free_blocks(), 6);

    // 外部占用把空闲压到 1
    for(int i = 0; i < 5; ++i)
        EXPECT_TRUE(mgr.allocate_block() >= 0);
    EXPECT_EQ(alloc.num_free_blocks(), 1);

    // 继续推进：空间不够 → 抢占队尾，被抢占者稍后复活自己的满块
    CHECK(run_until_done(sched, 5000) > 0);

    EXPECT_TRUE(sched.num_preemptions() > 0);      // 必须真的抢占过
    EXPECT_TRUE(mgr.prefix_cache_self_hits() > 0); // 自我复用必须被统计到
    EXPECT_EQ(mgr.prefix_cache_cross_hits(), 0);   // 无共享前缀 → 跨请求命中必须为 0
    EXPECT_EQ(mgr.prefix_cache_hits(), mgr.prefix_cache_self_hits());
}

// 2) 有复用负载：开缓存的跨请求命中严格高于关缓存（后者结构性为 0），
//    且实际 prefill 计算量严格更少。
void test_chat_prefix_beats_no_prefix()
{
    auto specs = chat_specs(4, 3, 32);
    Run on = run_specs(specs, 256, 16, /*prefix_on=*/true, 0);
    Run off = run_specs(specs, 256, 16, /*prefix_on=*/false, 0);

    EXPECT_TRUE(on.hit_tok_pct > 0.0);
    EXPECT_EQ(off.hit_tok_pct, 0.0);
    EXPECT_TRUE(on.pfill_pct < off.pfill_pct);
}

// 3) 容量越紧，跨请求命中越低：池子留不住共享块。
//    这是 §3 里 "78.1% → 47.0% → 15.9%" 那条结论的排序版。
void test_hit_rate_falls_with_capacity()
{
    auto specs = chat_specs(4, 3, 32);
    Run loose = run_specs(specs, 1024, 16, true, 0);
    Run tight = run_specs(specs, 128, 16, true, 0);
    EXPECT_TRUE(loose.hit_tok_pct >= tight.hit_tok_pct);
}

// 4) 尾块浪费随 block_size 单调递增，且与缓存无关。
//    §3 的 "2.47 / 4.86 / 9.21%" 是这条的绝对值版本，这里只锁排序与量级关系。
void test_waste_monotone_in_block_size()
{
    auto specs = chat_specs(3, 2, 32);
    for(bool prefix_on : {false, true})
    {
        // 容量统一 4096 token，只换粒度
        Run w8 = run_specs(specs, 512, 8, prefix_on, 0);
        Run w16 = run_specs(specs, 256, 16, prefix_on, 0);
        Run w32 = run_specs(specs, 128, 32, prefix_on, 0);
        if(!(w8.waste_pct <= w16.waste_pct + 0.05 && w16.waste_pct <= w32.waste_pct + 0.05))
        {
            fprintf(stderr, "    [invariant] waste not monotone (prefix=%d): %.2f / %.2f / %.2f\n",
                    prefix_on ? 1 : 0, w8.waste_pct, w16.waste_pct, w32.waste_pct);
            std::abort();
        }
        EXPECT_TRUE(w32.waste_pct > 2.0 * w8.waste_pct); // 粗粒度必然更浪费
    }
}

// 5) 恒等式：关缓存时 pfill% == 100 + 丢弃token/ideal。
//    没有缓存时能把 prefill 抬高的只可能是重算。
void test_no_prefix_pfill_equals_recompute()
{
    auto specs = chat_specs(4, 3, 32);
    BlockAllocator alloc(128, 16, FreePolicy::LRU);
    BlockManager mgr(&alloc, BlockManagerConfig{false});
    SchedulerConfig cfg;
    cfg.watermark_ratio = 0.0;
    Scheduler sched(mgr, cfg);
    sched.set_sampler(fake_sample);

    uint64_t prefill_tokens = 0;
    sched.set_step_hook([&](const Scheduler& s)
                        { prefill_tokens += static_cast<uint64_t>(s.last_step_prefill_tokens()); });

    uint64_t ideal = 0;
    for(const auto& sp : specs)
    {
        ideal += static_cast<uint64_t>(sp.prompt.size());
        auto r = std::make_shared<Request>();
        r->all_tokens = sp.prompt;
        r->max_new_tokens = sp.max_new;
        sched.add_request(r);
    }
    CHECK(run_until_done(sched, 50000) > 0);

    const double pfill = ideal > 0 ? 100.0 * static_cast<double>(prefill_tokens) / static_cast<double>(ideal) : 100.0;
    const double expect = 100.0 + 100.0 * static_cast<double>(sched.num_preempted_tokens()) / static_cast<double>(ideal);
    // 允许少量取整误差：prompt 末尾未满的块不参与查询，且 resumption 会重复计入
    if(std::abs(pfill - expect) > 0.1 * std::max(1.0, expect / 100.0))
    {
        fprintf(stderr, "    [invariant] pfill=%.2f%% expected=%.2f%%\n", pfill, expect);
        std::abort();
    }
}

int main()
{
    std::cout << "========== benchmark order invariants ==========\n";
    RUN_TEST(test_self_reuse_is_counted_separately);
    RUN_TEST(test_chat_prefix_beats_no_prefix);
    RUN_TEST(test_hit_rate_falls_with_capacity);
    RUN_TEST(test_waste_monotone_in_block_size);
    RUN_TEST(test_no_prefix_pfill_equals_recompute);

    if(g_fail_count == 0)
    {
        std::cout << "\n所有测试通过 ✅\n";
        return 0;
    }
    std::cout << "\n失败 " << g_fail_count << " 项 ❌\n";
    return 1;
}
