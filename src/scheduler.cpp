#include "kvcache.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <memory>
#include <string>
#include <cassert>
#include <functional>
#include <stdexcept>
#include <thread>

namespace
{
using SteadyClock = std::chrono::steady_clock;

inline long long ns_since(SteadyClock::time_point t0)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - t0).count();
}

// 当前时刻的 steady_clock 纳秒时间戳（用于跨线程比较两次打点）
inline long long now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch()).count();
}

// 阻塞等待指定微秒数（成本注入用）。
//
// 只做纯自旋，刻意不用 sleep_for：
//   Windows 的默认定时器粒度约 15.6ms，任何走 sleep 的路径一旦触发就必然超一个 tick。
//   实测（VS2022 / Win11，20 次平均）：
//     want=1000us  sleep+spin=1000us  纯spin=1000us
//     want=2000us  sleep+spin=13457us 纯spin=2003us
//     want=5000us  sleep+spin=10613us 纯spin=5002us
//   即 sleep 路径在 >1ms 时偏差达 5–7 倍，会让"注入比例"完全失真。
//   纯自旋在 50us–20ms 全量程内偏差 ≤3us。
//
// 代价是这段时间占用一个核。这里的语义本来就是"GPU 正在算、CPU 在等"，
// 在 ≥2 核的机器上与真实情况一致；单核环境下请把 --cost-per-step-us 调小。
inline void blocking_wait_us(long long us)
{
    if(us <= 0) return;
    const auto deadline = SteadyClock::now() + std::chrono::microseconds(us);
    while(SteadyClock::now() < deadline)
    {
        // 纯 CPU 自旋，不调 yield()/SwitchToThread()：
        // 后者是系统调用（~100-200ns），在需要上千次迭代的等待里会显著放大偏差，
        // 也会把时间片让给别的线程从而破坏注入精度。
    }
}
} // namespace

// ====== 调度策略 ======
Scheduler::Scheduler(BlockManager& manager, int num_workers)
    : Scheduler(manager, SchedulerConfig{num_workers, DEFAULT_WATER_MARK, -1.0, 0, 0, true, 0}) {}

Scheduler::Scheduler(BlockManager& manager, SchedulerConfig config)
    : manager_(manager), config_(config), num_workers_(config.num_workers > 0 ? config.num_workers : 1)
{
    config_.num_workers = num_workers_;
    if(config_.watermark_blocks < 0) config_.watermark_blocks = 0;
    if(config_.max_num_batched_tokens < 0) config_.max_num_batched_tokens = 0;
    if(config_.max_num_seqs < 0) config_.max_num_seqs = 0;
    if(config_.waiting_token_reserve < 0) config_.waiting_token_reserve = 0;
    if(config_.cost.sched_base_us < 0) config_.cost.sched_base_us = 0;
    if(config_.cost.sched_per_req_us < 0) config_.cost.sched_per_req_us = 0;
    if(config_.cost.exec_base_us < 0) config_.cost.exec_base_us = 0;
    if(config_.cost.exec_per_token_us < 0) config_.cost.exec_per_token_us = 0;
    if(config_.cost.sample_per_req_us < 0) config_.cost.sample_per_req_us = 0;
}

int Scheduler::watermark_blocks() const
{
    const int total = manager_.get_allocator()->num_blocks();
    if(config_.watermark_ratio >= 0.0)
    {
        int wm = static_cast<int>(std::ceil(static_cast<double>(total) * config_.watermark_ratio));
        return std::max(0, std::min(wm, std::max(0, total - 1)));
    }
    return config_.watermark_blocks;
}

// 采样器在运行前设置好，取消加锁，防止死锁
int Scheduler::run_sample(const Request& req)
{
    std::function<int(const Request&)> fn;
    {
        fn = sample_func_;
    }
    if(!fn)
    {
        throw std::runtime_error(
            "Scheduler::run_sample: sample_func not set, call set_sampler() first");
    }
    return fn(req);
}

void Scheduler::set_sampler(std::function<int(const Request&)> sampler)
{
    // 采样器只允许在启动前设置：Worker 会并发只读 sample_func_，运行中替换是数据竞争
    assert(!started_.load() && "set_sampler() must be called before start()");
    std::lock_guard<std::mutex> lock(state_mutex_);
    sample_func_ = std::move(sampler);
}

void Scheduler::set_step_hook(std::function<void(const Scheduler&)> hook)
{
    // 回调在调度线程里执行，运行中被替换同样是数据竞争
    assert(!started_.load() && "set_step_hook() must be called before start()");
    std::lock_guard<std::mutex> lock(state_mutex_);
    step_hook_ = std::move(hook);
}

std::future<void> Scheduler::add_request(std::shared_ptr<Request> req)
{
    // 已请求停机：不再接收，直接返回一个已完成、状态 ABORTED 的 future
    if(stop_flag_.load() || req->all_tokens.empty() || req->max_new_tokens <= 0)
    {
        req->s = ReqState::ABORTED;
        std::promise<void> p;
        auto f = p.get_future();
        p.set_value();
        return f;
    }

    // 对 inbox_ / pending_ 的操作共用 state_mutex_
    std::unique_lock<std::mutex> lock(state_mutex_);
    if(stop_flag_.load()) // 拿锁期间可能刚好被 stop
    {
        lock.unlock();
        req->s = ReqState::ABORTED;
        std::promise<void> p;
        auto f = p.get_future();
        p.set_value();
        return f;
    }
    int id = next_arrival_id_++;
    req->arrival_id = id;
    auto [it, ok] = pending_.try_emplace(id);
    assert(ok && "add_request: duplicated arrival_id");
    inbox_.push_back(req);
    unfinished++;
    sched_cv_.notify_all();
    return it->second.done.get_future();
}

// 判断请求是否能继续decode
bool Scheduler::can_append(std::shared_ptr<Request> req)
{
    const int blk_size = manager_.block_size();
    int offset = req->sequence_length % blk_size;

    // 是否需要分配新物理块（新增 / 写时复制）
    bool if_new;
    if(offset == 0 || req->block_table.empty())
    {
        // 新块边界：必然要新块
        // block_table 为空（防御 seq_len == 0 或外部误用）：没有尾块可写，同样要新块
        if_new = true;
    }
    else
    {
        int tail_block_physical_id = req->block_table.back();
        auto& tail_block = manager_.get_allocator()->get_block(tail_block_physical_id);
        if_new = (tail_block.ref_count > 1);
    }

    bool if_add = (!if_new || manager_.get_allocator()->num_free_blocks() >= 1);
    return if_add;
}

int Scheduler::blocks_needed_for_prefill(std::shared_ptr<Request> req)
{
    const int blk_size = manager_.block_size();
    int total = (static_cast<int>(req->all_tokens.size()) + blk_size - 1) / blk_size;
    auto match = manager_.match_prefix(req->all_tokens);
    auto allocator_ = manager_.get_allocator();
    int match_block_num{0};
    for(auto it : match.cached_blocks) // 只有命中且ref_count > 0 的块才不占空间
    {
        const auto& block = allocator_->get_block(it);
        if(block.ref_count > 0) match_block_num++;
    }

    int block_needed = total - match_block_num;
    return block_needed;
}

Request* Scheduler::preempt(int skip_admit_step)
{
    // 从队尾向前挑牺牲者
    int idx = -1;
    for(int i = static_cast<int>(running_queue_.size()) - 1; i >= 0; --i)
    {
        const auto& r = running_queue_[static_cast<size_t>(i)];
        if(skip_admit_step >= 0 && r->admit_step == skip_admit_step) continue; // 本步刚准入，别动它
        idx = i;
        break;
    }
    if(idx < 0) return nullptr;

    // 分块预填充下，running_queue_ 中的请求可能处于“prefill 到一半”状态
    // （num_computed_tokens < all_tokens.size()），因此前置条件为 num_computed_tokens <= all_tokens.size()。
    // 抢占只释放物理块并清零 num_computed_tokens；已登记进前缀缓存的满块仍留在 CACHED 空闲链表中，
    // 下次恢复时 match_prefix() 会自动复用存活块并从断点续算剩余 chunk。
    auto victim = running_queue_[static_cast<size_t>(idx)];
    assert(victim->num_computed_tokens <= static_cast<int>(victim->all_tokens.size()) &&
           "preempt: victim cannot be recomputed, invalid precondition");

    // 必须在 release() 之前取走进度：release() 会把 num_computed_tokens 清零
    const uint64_t discarded_tokens = static_cast<uint64_t>(victim->num_computed_tokens);

    // 释放victim的资源（append_slot 在本步刚给它分配的新块也会被 dec_ref 掉，无需单独回滚）
    manager_.release(*victim);
    victim->s = ReqState::WAITING;
    running_queue_.erase(running_queue_.begin() + idx);
    waiting_queue_.push_front(victim); // 放入队首，以便下次调度时优先执行
    ++num_preemptions_;
    num_preempted_tokens_ += discarded_tokens;
    return victim.get();
}

void Scheduler::scrub_scheduled(SchedulerOutput& output, const Request* victim)
{
    if(victim == nullptr) return;

    auto& w = output.work;
    auto wit = std::find_if(w.begin(), w.end(),
                            [victim](const SchedulerOutput::ScheduledWork& x)
                            { return x.req.get() == victim; });
    if(wit != w.end())
    {
        output.num_prefill_tokens -= wit->num_prompt_tokens;
        output.num_decode_tokens -= (wit->num_tokens - wit->num_prompt_tokens);
        w.erase(wit);
    }

    auto& s = output.sample_reqs;
    auto sit = std::find_if(s.begin(), s.end(),
                            [victim](const std::shared_ptr<Request>& p)
                            { return p.get() == victim; });
    if(sit != s.end()) s.erase(sit);
}

// "再算 num_new 个 token"所需的增量物理块数。
// 与阶段三的准入公式不同：running 请求已持有 block_table，所以这里只算增量。
// 只依赖快照视图（不含活 Request），使决策逻辑可以脱离活状态求值。
int Scheduler::chunk_extra_blocks(const RequestView& view, int num_new, int block_size)
{
    const int old_len = view.num_computed_tokens;
    const int target_blocks = (old_len + num_new + block_size - 1) / block_size;
    int extra = std::max(0, target_blocks - view.blocks_held);
    // 尾块未满且被共享（前缀缓存命中/CoW 场景）：需要额外一块做写时复制
    if(old_len % block_size != 0 && view.blocks_held > 0 && view.tail_block_ref > 1)
    {
        ++extra;
    }
    return extra;
}

ScheduleSnapshot Scheduler::take_snapshot_locked() const
{
    const BlockAllocator* allocator = manager_.get_allocator();
    const int blk_size = manager_.block_size();

    ScheduleSnapshot snap;
    snap.block_size = blk_size;
    snap.num_blocks = allocator->num_blocks();
    snap.num_free_blocks = allocator->num_free_blocks();
    snap.watermark = watermark_blocks();
    snap.cur_step = static_cast<int>(num_steps_.load());
    snap.chunked = (config_.max_num_batched_tokens > 0 && config_.enable_chunked_prefill);
    snap.token_budget = config_.max_num_batched_tokens;
    snap.max_num_seqs = config_.max_num_seqs;
    snap.waiting_reserve = config_.waiting_token_reserve;
    snap.running_size = running_queue_.size();
    snap.waiting_size = waiting_queue_.size();
    snap.waiting = waiting_queue_;

    snap.running.reserve(running_queue_.size());
    for(const auto& r : running_queue_)
    {
        RequestView v;
        v.req = r;
        v.all_tokens = static_cast<int>(r->all_tokens.size());
        v.num_computed_tokens = r->num_computed_tokens;
        v.num_prompt_tokens = r->num_prompt_tokens;
        v.blocks_held = static_cast<int>(r->block_table.size());
        v.tail_block_ref = r->block_table.empty()
                               ? 0
                               : allocator->get_block(r->block_table.back()).ref_count;
        v.admit_step = r->admit_step;
        snap.running.push_back(std::move(v));
    }
    return snap;
}

void Scheduler::worker_loop(int id)
{
    (void)id;
    uint64_t seen = 0; // 该 Worker 已完成到第几轮；局部变量，每个线程各一份

    while(true)
    {
        const std::vector<std::shared_ptr<Request>>* batch = nullptr;
        std::vector<int>* out = nullptr;
        size_t batch_size = 0;

        {
            std::unique_lock<std::mutex> lock(pool_mutex_);
            task_cv_.wait(lock, [&]
                          { return workers_stop_.load() || round_ != seen; });
            if(round_ == seen) return; // 只可能是停机
            seen = round_;
            batch = cur_batch_;
            out = cur_out_;
            batch_size = cur_batch_size_;
        }

        // 动态分发：共享原子游标按需领取任务，消除静态分片的长尾空等
        while(batch && out)
        {
            size_t i = next_task_idx_.fetch_add(1, std::memory_order_relaxed);
            if(i >= batch_size) break;
            try
            {
                (*out)[i] = run_sample(*(*batch)[i]);
            }
            catch(...)
            {
                std::lock_guard<std::mutex> lk(pool_mutex_);
                if(!worker_error_) worker_error_ = std::current_exception();
            }
        }

        {
            std::lock_guard<std::mutex> lock(pool_mutex_);
            if(--remaining_ == 0) done_cv_.notify_one();
        }
    }
}

void Scheduler::sample_batch_parallel(const std::vector<std::shared_ptr<Request>>& batch, std::vector<int>& out)
{
    out.assign(batch.size(), 0);
    if(batch.empty()) return; // 空批次不翻牌，否则 remaining_ 与唤醒次数对不上

    const size_t n = batch.size();

    // 单 Worker、池未启动或单请求批次：直接串行，避免无意义的线程唤醒开销
    if(num_workers_ <= 1 || !pool_running_ || n == 1)
    {
        for(size_t i = 0; i < n; ++i)
            out[i] = run_sample(*batch[i]);
        return;
    }

    std::unique_lock<std::mutex> lock(pool_mutex_);
    cur_batch_ = &batch;
    cur_out_ = &out;
    cur_batch_size_ = n;
    next_task_idx_.store(0, std::memory_order_relaxed);

    worker_error_ = nullptr;
    remaining_ = num_workers_; // 必须在 notify 之前设好；没领到任务的 Worker 也会减
    ++round_;                  // 翻牌
    task_cv_.notify_all();
    done_cv_.wait(lock, [&]
                  { return remaining_ == 0; });

    cur_batch_ = nullptr;
    cur_out_ = nullptr;
    cur_batch_size_ = 0;

    if(worker_error_)
    {
        auto e = worker_error_;
        worker_error_ = nullptr;
        std::rethrow_exception(e);
    }
}
SchedulerOutput Scheduler::schedule()
{
    std::lock_guard<std::mutex> step_lock(step_mutex_);
    return schedule_locked();
}

void Scheduler::execute(SchedulerOutput& output)
{
    std::lock_guard<std::mutex> step_lock(step_mutex_);
    execute_locked(output);
}

void Scheduler::step()
{
    std::lock_guard<std::mutex> step_lock(step_mutex_); // 同一时刻只允许一个线程推进调度
    if(config_.enable_pipeline)
    {
        // 流水线模式：本步只做决策 + 提交，GPU 占用交给执行线程
        start_pipeline();
        SchedulerOutput output = schedule_locked();
        execute_work_locked(output);
        pipeline_dispatch(output);
        return;
    }
    SchedulerOutput output = schedule_locked();
    execute_locked(output);
}

SchedulerOutput Scheduler::schedule_locked()
{
    // 阶段计时（仅观测）：覆盖整个决策阶段，含取快照、抢占与准入
    struct StageTimer
    {
        std::atomic<long long>* last;
        std::atomic<long long>* total;
        SteadyClock::time_point t0;
        ~StageTimer()
        {
            const long long ns = ns_since(t0);
            last->store(ns, std::memory_order_relaxed);
            total->fetch_add(ns, std::memory_order_relaxed);
        }
    } sched_timer{&last_sched_ns_, &total_sched_ns_, SteadyClock::now()};

    // 成本注入（概念：CPU 侧的调度开销）。注入量计入上面的 sched 计时，因此
    // 报出的 sched_us 是"真实决策 + 注入开销"，可以直接跟 exec_us 比比例。
    if(config_.cost.sched_base_us > 0 || config_.cost.sched_per_req_us > 0)
    {
        long long want = static_cast<long long>(config_.cost.sched_base_us) +
                         static_cast<long long>(config_.cost.sched_per_req_us) *
                             static_cast<long long>(running_queue_.size());
        if(want > 0)
        {
            const SteadyClock::time_point t0 = SteadyClock::now();
            blocking_wait_us(want);
            inject_sched_us_req_.fetch_add(want, std::memory_order_relaxed);
            inject_sched_us_act_.fetch_add(ns_since(t0) / 1000, std::memory_order_relaxed);
        }
    }

    SchedulerOutput output;
    BlockAllocator* allocator = manager_.get_allocator();
    const int num_blocks = allocator->num_blocks();
    const int blk_size = manager_.block_size();
    const int watermark = watermark_blocks();
    const int cur_step = static_cast<int>(num_steps_.load());

    const bool has_token_budget = (config_.max_num_batched_tokens > 0);
    const bool chunked = (has_token_budget && config_.enable_chunked_prefill);
    // 阶段一：先清空收件箱进入 waiting_queue_
    // 本步内准入拒绝的 promise 放入 output.aborted_promises，统一由 execute_locked 在 step_hook_ 之后锁外唤醒
    {
        std::unique_lock<std::mutex> lock(state_mutex_); // inbox_ / pending_ / waiting_queue_
        while(!inbox_.empty())
        {
            auto temp = inbox_.begin();
            int N = static_cast<int>((*temp)->all_tokens.size());
            int max_ = (*temp)->max_new_tokens;
            if((N + max_ + blk_size - 1) / blk_size > num_blocks - watermark)
            {
                int id = (*temp)->arrival_id;
                (*temp)->s = ReqState::ABORTED;
                auto node = pending_.extract(id);
                if(!node.empty()) output.aborted_promises.push_back(std::move(node.mapped().done));
                inbox_.erase(temp);
                unfinished--;
                continue;
            }
            waiting_queue_.push_back(*temp);
            inbox_.erase(temp);
        }
    }

    int remaining_budget = chunked ? config_.max_num_batched_tokens : INT_MAX;

    // 取本步决策输入快照（3a）。
    // 时点很关键：阶段一已把 inbox_ 清空、等待队列就绪，阶段二尚未改动任何 running 请求，
    // 因此这份拷贝精确等于"决策应该看到的状态"。
    // 注意：之后的所有写（prefill_chunk / allocate_block / preempt）仍作用于活对象，
    // 凡是写后需要再判断的地方一律重读活值，并标注「活值」。
    ScheduleSnapshot snap;
    {
        std::unique_lock<std::mutex> lock(state_mutex_);
        snap = take_snapshot_locked();
    }

    // 阶段二：running 优先（处理正在 decode 或续算 chunked prefill 的请求，必要时抢占队尾）
    {
        std::unique_lock<std::mutex> lock(state_mutex_);

        // 若配置了 waiting_token_reserve 且 waiting 队列有资格准入，为新请求保留一小份预算防饥饿
        int reserve = 0;
        if(chunked && config_.waiting_token_reserve > 0 && snap.waiting_size > 0 &&
           (config_.max_num_seqs <= 0 || snap.running_size < static_cast<size_t>(config_.max_num_seqs)))
        {
            reserve = std::min(config_.waiting_token_reserve, std::max(0, config_.max_num_batched_tokens - 1));
        }
        int running_budget = chunked ? (remaining_budget - reserve) : INT_MAX;

        for(size_t i = 0; i < running_queue_.size(); ++i)
        {
            if(chunked && running_budget <= 0) break;

            // 决策读取走快照，不读活的 Request；抢占只从队尾移出元素，
            // 因此 i 之前的元素下标与快照保持一一对应。
            const RequestView& view = snap.running[i];
            auto req = view.req;
            assert(req == running_queue_[i] && "snapshot must mirror running_queue_ at phase-2 entry");

            // ===== 统一调度单元（vLLM v1 的 num_scheduled_tokens）=====
            // 每个 running 请求本步要算的 token 数 = 待算 token 与预算取小。
            // decode 请求的待算数恰为 1（上一步采样、尚未算 KV 的那个 token），
            // 因此这里不再有 prefill / decode 两个分支。
            const int pending = view.num_pending();
            if(pending <= 0) continue;
            const int num_new = chunked ? std::min(pending, running_budget) : pending;
            if(num_new <= 0) continue;

            const int extra_blocks = chunk_extra_blocks(view, num_new, blk_size);
            while(allocator->num_free_blocks() < extra_blocks)
            {
                if(preempt() == nullptr) break;
                output.preempted = true;
                ++output.num_preemptions;
                if(i >= running_queue_.size()) break;
            }
            if(i >= running_queue_.size()) break;
            if(allocator->num_free_blocks() < extra_blocks) continue; // 抢不出块，本步跳过它

            // 按位置把本次计算拆成 prompt 部分 / 生成 token 部分（含抢占重算）。
            // 下面两处必须读活值：prefill_chunk() 会推进 num_computed_tokens。
            const int prompt_before = std::min(req->num_computed_tokens, req->num_prompt_tokens);
            int computed = 0;
            bool ok = prefill_chunk(*req, num_new, manager_, nullptr, nullptr, &computed);
            assert(ok);
            const int prompt_after = std::min(req->num_computed_tokens, req->num_prompt_tokens);
            const int prompt_part = std::max(0, prompt_after - prompt_before);

            output.work.push_back(SchedulerOutput::ScheduledWork{req, 0, computed, prompt_part, false});
            output.num_prefill_tokens += prompt_part;
            output.num_decode_tokens += computed - prompt_part;
            if(chunked)
            {
                running_budget -= computed;
                remaining_budget -= computed;
            }

            // 已把已知 token 全部算完 → 本步可以采样
            if(req->num_pending_tokens() == 0) output.sample_reqs.push_back(req);
        }
    }

    // 阶段三：准入新请求（仅在阶段二未发生抢占时执行，同时受 max_num_seqs 与 token budget 约束）
    // 超额准入（overcommit）：空闲块不足时先抢占 running 队尾腾块再准入，而不是把新请求挡回去。
    // 必须要求 max_num_seqs > 0：没有并发上限时新老请求会互相抢占形成活锁。
    const bool overcommit = config_.enable_overcommit && config_.max_num_seqs > 0;
    if(!output.preempted)
    {
        std::unique_lock<std::mutex> lock(state_mutex_);

        while(!waiting_queue_.empty())
        {
            if(config_.max_num_seqs > 0 && static_cast<int>(running_queue_.size()) >= config_.max_num_seqs)
                break;

            // 先摘出队列：抢占会把牺牲者 push_front，留在队列里会让后面的出队摘错元素
            auto temp = waiting_queue_.front();
            waiting_queue_.pop_front();

            const int total_prompt = static_cast<int>(temp->all_tokens.size());
            // 只算一次 match_prefix，复用到 prefill_chunk() 避免重复哈希。
            // 传 arrival_id 才能区分"跨请求复用"与"抢占后复用自己旧块"。
            auto match = manager_.match_prefix(temp->all_tokens, temp->arrival_id);

            // 由前缀匹配结果推导本步 chunk 大小与所需块数。
            // 返回 -1 表示 token 预算已耗尽。
            int chunk_new = 0;
            // 给定 chunk 大小，算这次准入需要多少空闲块（前缀命中且仍被引用的块不占新空间）
            auto need_for = [&](const BlockManager::PrefixMatch& m, int chunk) -> int
            {
                const int new_len = m.num_matched_tokens + chunk;
                const int target_blocks = (new_len + blk_size - 1) / blk_size;
                int active_hit = 0;
                for(int id : m.cached_blocks)
                {
                    if(allocator->get_block(id).ref_count > 0) ++active_hit;
                }
                return target_blocks - active_hit;
            };
            auto compute_need = [&](const BlockManager::PrefixMatch& m) -> int
            {
                const int uncached = std::max(0, total_prompt - m.num_matched_tokens);
                if(chunked && uncached > 0 && remaining_budget <= 0) return -1;
                chunk_new = chunked ? std::min(uncached, remaining_budget) : uncached;
                return need_for(m, chunk_new);
            };

            // 把本步 chunk 收缩到"可用块装得下的最大值"，而不是把整条请求退回队列。
            // 新准入请求的 block_table 为空、命中块要重新 inc_ref，因此不存在真正的"增量需求"：
            // 前缀部分必须一次性落地，可压缩的只有本步新算的 chunk。
            // 于是需求从 O(前缀 + 完整 chunk) 降到 O(前缀 + 最小可装 chunk)，削掉准入的块需求突刺。
            auto shrink_to_fit = [&](const BlockManager::PrefixMatch& m, int avail) -> bool
            {
                const int floor_blocks = (m.num_matched_tokens + blk_size - 1) / blk_size;
                int active_hit = 0;
                for(int id : m.cached_blocks)
                {
                    if(allocator->get_block(id).ref_count > 0) ++active_hit;
                }
                const int max_target = avail + active_hit;
                if(max_target < floor_blocks) return false; // 连前缀都放不下
                const int max_chunk = max_target * blk_size - m.num_matched_tokens;
                if(max_chunk < 1) return false; // 一个 token 都塞不进
                chunk_new = std::min(chunk_new, max_chunk);
                return chunk_new > 0;
            };

            int block_needed = compute_need(match);
            bool preempted_here = false;
            while(overcommit && block_needed > 0 &&
                  block_needed + watermark > allocator->num_free_blocks())
            {
                // 每次抢占都会把牺牲者的块归还为空闲，空闲块数单调增加，循环必然终止。
                // 牺牲者可能已经在本步的 batch 里（阶段二调度过），必须同时把它摘出来，
                // 否则 execute 会对已 release 的请求再采样（token 流会缺一个）。
                Request* victim = preempt(cur_step);
                if(victim == nullptr) break;
                preempted_here = true;
                ++output.num_preemptions;
                scrub_scheduled(output, victim);
                // 抢占可能让"原本被他人共享的命中块"变成空闲块，active_hit 随之改变，必须重算
                match = manager_.match_prefix(temp->all_tokens, temp->arrival_id);
                block_needed = compute_need(match);
            }

            // 装不下时先尝试缩小本步 chunk（而不是把整条请求退回去）
            if(config_.enable_adaptive_admission && chunked && block_needed > 0 &&
               block_needed + watermark > allocator->num_free_blocks())
            {
                if(!shrink_to_fit(match, allocator->num_free_blocks() - watermark))
                {
                    waiting_queue_.push_front(temp);
                    break;
                }
                // 注意：必须用收缩后的 chunk_new 重新算需求，不能调 compute_need()
                // —— 后者会按预算把 chunk_new 重新放大，收缩就白做了
                block_needed = need_for(match, chunk_new);
            }

            // 预算耗尽 / 池子真的装不下（连抢占都腾不出来）：放回队首，等下一轮
            if(block_needed < 0 || block_needed + watermark > allocator->num_free_blocks())
            {
                waiting_queue_.push_front(temp);
                break;
            }

            int out_cached = 0;
            int out_computed = 0;
            bool ok = prefill_chunk(*temp, chunk_new, manager_, &match, &out_cached, &out_computed);
            if(!ok) // 理论上块已预留，失败说明被外部占用，安全退回等待队列
            {
                waiting_queue_.push_front(temp);
                break;
            }
            temp->s = ReqState::RUNNING;
            if(temp->admit_step < 0) temp->admit_step = cur_step;
            running_queue_.push_back(temp);

            // 新准入的这一 chunk 全部落在 prompt 范围内（前缀命中部分不计入计算量）
            output.work.push_back(
                SchedulerOutput::ScheduledWork{temp, out_cached, out_computed, out_computed, true});
            output.num_prefill_tokens += out_computed;
            if(chunked) remaining_budget -= out_computed;
            if(temp->num_pending_tokens() == 0) output.sample_reqs.push_back(temp);

            if(preempted_here)
            {
                // 本步已为这次准入牺牲了在跑的请求：停止继续准入，避免同一步内来回抢
                output.preempted = true;
                break;
            }
        }
    }

    return output;
}

void Scheduler::execute_locked(SchedulerOutput& output)
{
    // 阶段计时（仅观测）：统计到 step_hook_ 之前为止。
    // 刻意排除 step_hook_：那是 bench 的观测回调，不属于引擎的执行成本。
    const SteadyClock::time_point t_exec0 = SteadyClock::now();

    // 先做工作（采样 + 提交 token），再承担 GPU 占用。
    // 顺序很关键：busy_us 是纯占位延迟、不产出任何数据，而 schedule(N+1) 需要
    // 本步提交的 token。因此把占用等待放到最后，才能把它挪到别的线程去重叠。
    execute_work_locked(output);
    const long long work_ns = ns_since(t_exec0);
    total_work_ns_.fetch_add(work_ns, std::memory_order_relaxed);

    const SteadyClock::time_point t_wait0 = SteadyClock::now();
    blocking_wait_us(output.busy_us);
    total_wait_ns_.fetch_add(ns_since(t_wait0), std::memory_order_relaxed);

    {
        const long long ns = ns_since(t_exec0);
        last_exec_ns_.store(ns, std::memory_order_relaxed);
        total_exec_ns_.fetch_add(ns, std::memory_order_relaxed);
    }
}

void Scheduler::execute_work_locked(SchedulerOutput& output)
{
    const int cur_step = static_cast<int>(num_steps_.load());

    // 计算本步的 GPU 占用时长（不在这里等待——等待由 execute_locked 串行执行，
    // 或由流水线的执行线程并行承担）。
    const SteadyClock::time_point t_work0 = SteadyClock::now();
    struct WorkTimer
    {
        std::atomic<long long>* total;
        SteadyClock::time_point t0;
        ~WorkTimer() { total->fetch_add(ns_since(t0), std::memory_order_relaxed); }
    } work_timer{&total_work_ns_, t_work0};

    if(config_.cost.exec_base_us > 0 || config_.cost.exec_per_token_us > 0 ||
       config_.cost.sample_per_req_us > 0)
    {
        const long long tokens = static_cast<long long>(output.num_prefill_tokens) +
                                 static_cast<long long>(output.num_decode_tokens);
        const long long fwd = static_cast<long long>(config_.cost.exec_base_us) +
                              static_cast<long long>(config_.cost.exec_per_token_us) * tokens;
        // 采样按"请求数"计费：prefill 中途的步骤不采样，成本自然为 0
        const long long smp = static_cast<long long>(config_.cost.sample_per_req_us) *
                              static_cast<long long>(output.sample_reqs.size());
        output.forward_us = std::max(0LL, fwd);
        output.sample_us = std::max(0LL, smp);
        output.busy_us = output.forward_us + output.sample_us;
        if(output.busy_us > 0) inject_exec_us_req_.fetch_add(output.busy_us, std::memory_order_relaxed);
        if(output.sample_us > 0) sample_us_total_.fetch_add(output.sample_us, std::memory_order_relaxed);
    }

    // 阶段四：先跑并行采样（不持任何锁，Worker 只读 sample_reqs、各写各的下标）
    std::vector<int> new_tokens;
    sample_batch_parallel(output.sample_reqs, new_tokens);

    std::vector<std::promise<void>> finished;
    for(auto& p : output.aborted_promises)
        finished.push_back(std::move(p));
    output.aborted_promises.clear();

    {
        std::unique_lock<std::mutex> lock(state_mutex_); // pending_ 与 running_queue_

        for(int i = 0; i < static_cast<int>(output.sample_reqs.size()); i++)
        {
            auto& req = output.sample_reqs[i];
            int new_token = new_tokens[i];
            if(req->first_token_step < 0) req->first_token_step = cur_step;
            // 只登记 token，不算 KV —— 它的 KV 在下一步作为 1 token 的 chunk 计算，
            // 这样 prefill 与 decode 走完全相同的调度/计算路径（vLLM v1 模型）
            commit_sampled_token(*req, new_token);
            req->num_generated_tokens++;

            if(req->num_generated_tokens >= req->max_new_tokens)
            {
                req->finish_step = cur_step;
                req->s = ReqState::FINISHED;
                manager_.release(*req); // 内部只用 alloc_mutex_，不冲突

                auto it = std::find(running_queue_.begin(), running_queue_.end(), req);
                if(it != running_queue_.end()) running_queue_.erase(it);
                unfinished--; // 结束就一定减，与队列无关

                auto node = pending_.extract(req->arrival_id);
                if(!node.empty()) finished.push_back(std::move(node.mapped().done));
            }
        }
    }
    // state_mutex_ 在这里析构释放

    last_step_prefill_tokens_.store(output.num_prefill_tokens, std::memory_order_relaxed);
    last_step_decode_tokens_.store(output.num_decode_tokens, std::memory_order_relaxed);

    // 本步到此结束：Worker 已全部收工、锁已释放，可以安全地做检查/统计
    ++num_steps_;
    if(step_hook_) step_hook_(*this);

    // 锁外 set_value：唤醒不再堵 add_request。
    // 必须放在 step_hook_ 之后，保证本步的全部写入都 happens-before 调用方 wait() 返回
    for(auto& p : finished)
    {
        p.set_value();
    }
    if(!finished.empty() && unfinished.load() == 0) sched_cv_.notify_all();
}

void Scheduler::start_pipeline()
{
    std::lock_guard<std::mutex> lk(pipe_mutex_);
    if(pipe_thread_.joinable()) return;
    pipe_stop_ = false;
    pipe_write_idx_ = 0;
    pipe_stride_ = 0;
    pipe_total_busy_us_ = 0;
    for(auto& s : pipe_slots_)
        s.state.store(static_cast<int>(PipeState::FREE), std::memory_order_relaxed);
    pipe_thread_ = std::thread(&Scheduler::pipeline_worker, this);
}

void Scheduler::stop_pipeline()
{
    {
        std::lock_guard<std::mutex> lk(pipe_mutex_);
        if(!pipe_thread_.joinable()) return;
        pipe_stop_ = true;
    }
    pipe_thread_.join();
    pipeline_drain();
}

void Scheduler::pipeline_dispatch(SchedulerOutput& output)
{
    const SteadyClock::time_point t_disp0 = SteadyClock::now();
    auto& slot = pipe_slots_[pipe_write_idx_];

    // 背压：自旋等槽位空出（DONE/FREE）。纯自旋，理由见 PipelineSlot 的注释。
    const SteadyClock::time_point t_bp0 = SteadyClock::now();
    long long bp_spins = 0;
    while(!pipe_stop_.load(std::memory_order_relaxed))
    {
        const int st = slot.state.load(std::memory_order_acquire);
        if(st == static_cast<int>(PipeState::FREE) || st == static_cast<int>(PipeState::DONE)) break;
        ++bp_spins;
    }
    const long long bp_ns = ns_since(t_bp0);
    pipe_backpressure_ns_.fetch_add(bp_ns, std::memory_order_relaxed);
    pipe_bp_spins_.fetch_add(bp_spins, std::memory_order_relaxed);
    if(pipe_stop_.load(std::memory_order_relaxed))
    {
        pipe_dispatch_ns_.fetch_add(ns_since(t_disp0), std::memory_order_relaxed);
        return;
    }

    slot.busy_us = output.busy_us;
    pipe_fill_ns_[pipe_write_idx_].store(now_ns(), std::memory_order_relaxed);
    slot.state.store(static_cast<int>(PipeState::FILLED), std::memory_order_release);
    if(pipe_trace_ && pipe_trace_left_ > 0)
    {
        --pipe_trace_left_;
        fprintf(stderr, "[t=%lld] main FILL slot%d busy=%lld\n", now_ns() / 1000, pipe_write_idx_, output.busy_us);
    }
    pipe_write_idx_ = (pipe_write_idx_ + 1) % kPipeSlots;
    pipe_dispatch_ns_.fetch_add(ns_since(t_disp0), std::memory_order_relaxed);
}

void Scheduler::pipeline_worker()
{
    while(true)
    {
        auto& slot = pipe_slots_[pipe_stride_];

        // 自旋等 FILLED（同样避开 cv 唤醒延迟）
        const SteadyClock::time_point t_idle0 = SteadyClock::now();
        while(true)
        {
            if(pipe_stop_.load(std::memory_order_relaxed)) return;
            if(slot.state.load(std::memory_order_acquire) == static_cast<int>(PipeState::FILLED)) break;
        }
        pipe_idle_ns_.fetch_add(ns_since(t_idle0), std::memory_order_relaxed);
        pipe_handoff_ns_.fetch_add(now_ns() - pipe_fill_ns_[pipe_stride_].load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);

        const long long busy = slot.busy_us;
        slot.state.store(static_cast<int>(PipeState::RUNNING), std::memory_order_relaxed);
        if(pipe_trace_)
            fprintf(stderr, "[t=%lld]   wk RUN  slot%d busy=%lld\n", now_ns() / 1000, pipe_stride_, busy);

        // 这里就是"GPU 在算"的那段时间：与主线的下一步决策重叠
        if(busy > 0)
        {
            const SteadyClock::time_point t0 = SteadyClock::now();
            blocking_wait_us(busy);
            const long long actual_ns = ns_since(t0);
            pipe_total_busy_us_ += busy;
            inject_exec_us_act_.fetch_add(actual_ns / 1000, std::memory_order_relaxed);
            last_exec_ns_.store(actual_ns, std::memory_order_relaxed);
            total_exec_ns_.fetch_add(actual_ns, std::memory_order_relaxed);
        }

        slot.state.store(static_cast<int>(PipeState::DONE), std::memory_order_release);
        if(pipe_trace_ && pipe_trace_left_ > 0)
        {
            --pipe_trace_left_;
            fprintf(stderr, "[t=%lld]   wk DONE slot%d\n", now_ns() / 1000, pipe_stride_);
        }
        pipe_stride_ = (pipe_stride_ + 1) % kPipeSlots;
    }
}

void Scheduler::pipeline_drain()
{
    // 等两个槽都不在 RUNNING/FILLED（即已消费完），再复位为 FREE。
    // 自旋等待；停机路径上总耗时不超过一次 GPU 占用。
    for(auto& s : pipe_slots_)
    {
        while(!pipe_stop_.load(std::memory_order_relaxed))
        {
            const int st = s.state.load(std::memory_order_acquire);
            if(st != static_cast<int>(PipeState::FILLED) && st != static_cast<int>(PipeState::RUNNING)) break;
        }
        s.state.store(static_cast<int>(PipeState::FREE), std::memory_order_release);
    }
}

void Scheduler::run()
{
    // 流水线模式：主线只做"决策 + 提交 token"，GPU 占用交给执行线程。
    if(config_.enable_pipeline)
    {
        start_pipeline();
        while(true)
        {
            {
                std::unique_lock<std::mutex> lk(state_mutex_);
                sched_cv_.wait(lk, [&]
                               { return stop_flag_.load() || unfinished.load() > 0; });
                if(stop_flag_.load()) break;
            }
            {
                std::lock_guard<std::mutex> step_lock(step_mutex_);
                SchedulerOutput output = schedule_locked();
                execute_work_locked(output); // 采样 + 提交（不等待）
                pipeline_dispatch(output);   // GPU 占用交给执行线程
            }
        }
        pipeline_drain();
        stop_pipeline();
        abort_all_pending();
        return;
    }

    while(true)
    {
        {
            std::unique_lock<std::mutex> lk(state_mutex_);
            sched_cv_.wait(lk, [&]
                           { return stop_flag_.load() || unfinished.load() > 0; });
            if(stop_flag_.load()) break;
        } // 释放 state_mutex_，因为 step 的阶段一要用
        step();
    }
    // 停机后不再有线程修改队列/pending_，统一清理
    abort_all_pending();
}

void Scheduler::start_pool()
{
    std::lock_guard<std::mutex> lock(pool_mutex_);
    if(num_workers_ <= 1 || pool_running_) return; // 单 Worker 走串行，无需池

    pool_running_ = true;
    workers_stop_ = false;
    round_ = 0;
    remaining_ = 0;
    cur_batch_size_ = 0;
    next_task_idx_.store(0, std::memory_order_relaxed);
    workers_.reserve(num_workers_);
    for(int i = 0; i < num_workers_; ++i)
        workers_.emplace_back(&Scheduler::worker_loop, this, i);
}

void Scheduler::stop_pool()
{
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        if(!pool_running_) return;
        workers_stop_ = true;
    }
    task_cv_.notify_all();
    for(auto& t : workers_)
        if(t.joinable()) t.join();
    workers_.clear();
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        pool_running_ = false;
        remaining_ = 0;
    }
}

void Scheduler::start()
{
    if(sched_thread_.joinable()) return; // 已经启动过
    assert(sample_func_ && "start(): sampler not set, call set_sampler() first");
    started_ = true;

    // 先启动 Worker 池：调度线程一启动就可能调用 step() 派活
    start_pool();
    sched_thread_ = std::thread(&Scheduler::run, this);
}

void Scheduler::stop(bool drain)
{
    {
        std::unique_lock<std::mutex> lk(state_mutex_);
        if(!stop_flag_.load())
        {
            if(drain && sched_thread_.joinable())
            {
                // 等待调度线程把已提交的请求跑完（run() 会在 unfinished>0 时继续 step）
                sched_cv_.wait(lk, [&]
                               { return unfinished.load() == 0; });
            }
            stop_flag_ = true;
        }
    }
    sched_cv_.notify_all();

    // 顺序很重要：先停调度线程（它可能正卡在 done_cv_ 上等 Worker 收工）
    if(sched_thread_.joinable() && sched_thread_.get_id() != std::this_thread::get_id())
        sched_thread_.join();

    // 再停 Worker 池
    stop_pool();

    // 未启动线程时（纯 step() 驱动），也要保证 pending_ 被清空
    abort_all_pending();
}

Scheduler::~Scheduler()
{
    stop(true);
}

void Scheduler::abort_all_pending()
{
    std::vector<PendingCompletion> to_fire;
    {
        std::unique_lock<std::mutex> lock(state_mutex_);

        for(auto& req : running_queue_)
        {
            if(req->s != ReqState::FINISHED)
            {
                manager_.release(*req);
                req->s = ReqState::ABORTED;
            }
        }
        for(auto& req : waiting_queue_)
        {
            if(req->s != ReqState::FINISHED) req->s = ReqState::ABORTED;
        }
        for(auto& req : inbox_) // 还没进入等待队列的也算未完成
        {
            if(req->s != ReqState::FINISHED) req->s = ReqState::ABORTED;
        }
        running_queue_.clear();
        waiting_queue_.clear();
        inbox_.clear();

        for(auto& kv : pending_)
        {
            to_fire.push_back(std::move(kv.second));
        }
        pending_.clear();
        unfinished.store(0);
    }
    for(auto& pc : to_fire)
        pc.done.set_value();
    sched_cv_.notify_all();
}
