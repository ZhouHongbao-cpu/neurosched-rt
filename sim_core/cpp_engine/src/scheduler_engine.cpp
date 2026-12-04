#include "scheduler_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <unordered_map>

namespace neurosim {

namespace {

constexpr uint64_t kUs = 1000ULL;
constexpr uint64_t kMs = 1000000ULL;
constexpr uint64_t kCtxSwitchNs = 4000ULL;      // 4 us 基础上下文切换开销
constexpr uint64_t kSameLlcMigNs = 12000ULL;    // 12 us 同 LLC 跨核 L1/L2 冷迁移开销
constexpr uint64_t kCrossLlcMigNs = 35000ULL;   // 35 us 跨 LLC/NUMA L3 冷迁移开销
constexpr uint64_t kDvfsRampNs = 1000000ULL;    // 1.0 ms schedutil 调频爬坡窗口 [P1-04]
constexpr uint64_t kDvfsDownDelayNs = 5000000ULL; // 5.0 ms schedutil 空闲降频滞回窗口 [P1-04]
constexpr uint32_t kDvfsIdleQ10 = 800U;         // 0.78x 空闲/低优节能档位 [P1-04]
constexpr uint32_t kDvfsFullQ10 = 1024U;        // 1.00x 满频档位

// EEVDF 权重（对应 Linux nice -5, -2, 0, +5）与真实参数
constexpr uint32_t kEevdfWeights[NEURO_MAX_TIERS] = {3121U, 1586U, 1024U, 335U};
constexpr uint64_t kEevdfBaseSliceNs = 3000000ULL;  // Linux 6.6+ 默认 3 ms base_slice
constexpr uint64_t kEevdfMinGranNs = 750000ULL;     // Linux EEVDF RUN_TO_PARITY 最小唤醒抢占保护 0.75 ms

struct ThreadPersistState {
    uint16_t last_cpu = kInvalidCpu;
    uint64_t last_run_at_ns = 0;
    uint64_t last_mig_ns = 0;
    uint64_t win_runtime_ns = 0;
    uint64_t debt_ns = 0;
    uint32_t aps_epoch = 0;
    uint32_t flags = 0;
};

double percentile_sorted(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    if (sorted.size() == 1) return sorted[0];
    double idx = (p / 100.0) * static_cast<double>(sorted.size() - 1);
    size_t lo = static_cast<size_t>(std::floor(idx));
    size_t hi = static_cast<size_t>(std::ceil(idx));
    double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

LatencyStats compute_latency_stats(std::vector<double>& vals) {
    LatencyStats st;
    if (vals.empty()) return st;
    std::sort(vals.begin(), vals.end());
    double sum = 0.0;
    for (double v : vals) sum += v;
    st.avg_ms = sum / static_cast<double>(vals.size());
    st.p50_ms = percentile_sorted(vals, 50.0);
    st.p95_ms = percentile_sorted(vals, 95.0);
    st.p99_ms = percentile_sorted(vals, 99.0);
    st.p999_ms = percentile_sorted(vals, 99.9);
    st.max_ms = vals.back();
    return st;
}

// 模拟核内部状态机封装
class SimRuntimeImpl {
public:
    SimRuntimeImpl(const SimConfig& sim_cfg, const neuro_sched_cfg& sched_cfg, const WorkloadBundle& bundle)
        : sim_cfg_(sim_cfg), cfg_(sched_cfg), bundle_(bundle) {
        nr_cpus_ = cfg_.nr_cpus;
        nr_llcs_ = cfg_.nr_llc_domains;

        cpus_.resize(nr_cpus_);
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            cpus_[c].ctx.cpu_id = c;
            cpus_[c].ctx.llc_id = (c * nr_llcs_) / nr_cpus_;
            cpus_[c].ctx.curr_pid = 0;
            cpus_[c].ctx.curr_tier = 0xFF;
            cpus_[c].ctx.is_idle = 1;
            cpus_[c].perf_level_q10 = kDvfsIdleQ10;
        }

        buckets_.resize(nr_llcs_);
        for (uint32_t l = 0; l < nr_llcs_; ++l) {
            neuro_bw_bucket_init(&buckets_[l], &cfg_, l, 0ULL);
        }

        std::memset(&aps_, 0, sizeof(aps_));
        std::memset(&gstats_, 0, sizeof(gstats_));

        locks_.resize(bundle_.nr_locks + 1);
        for (uint32_t i = 1; i <= bundle_.nr_locks; ++i) {
            locks_[i].ctx.lock_id = i;
            locks_[i].ctx.lock_class = (i < bundle_.lock_classes.size())
                ? bundle_.lock_classes[i]
                : static_cast<uint8_t>(NEURO_LOCK_GENERIC);
        }

        // 任务索引 1..N（索引 0 留空，匹配 pid=0 表示无效）
        tasks_.resize(bundle_.tasks.size() + 1);
        for (size_t i = 0; i < bundle_.tasks.size(); ++i) {
            const auto& sp = bundle_.tasks[i];
            auto& rt = tasks_[i + 1];
            rt.spec = sp;
            rt.ctx.pid = sp.task_id;
            rt.ctx.tgid = (sp.thread_id != 0) ? sp.thread_id : sp.task_id;
            rt.ctx.tier = sp.tier & 3U;
            rt.ctx.state = NEURO_TS_CREATED;
            rt.ctx.llc_home = static_cast<uint8_t>(sp.home_llc % nr_llcs_);
            rt.ctx.base_prio = cfg_.base_prio[rt.ctx.tier];
            rt.ctx.eff_prio = rt.ctx.base_prio;
            rt.ctx.pip_prio = 0;
            rt.ctx.last_cpu = sp.preferred_cpu;
            rt.ctx.flags = sp.explicit_hint ? NEURO_TF_EXPLICIT_TIER : 0U;
            rt.ctx.bw_weight_per_ms = (sp.bw_weight_per_ms > 0)
                ? sp.bw_weight_per_ms
                : ((rt.ctx.tier == NEURO_TIER_AI_PREFILL) ? cfg_.bw_default_prefill_cost_per_ms : 512U);
            rt.ctx.slice_rem_ns = cfg_.base_slice_ns[rt.ctx.tier];

            rt.work_done_ns = 0;
            rt.work_rem_ns = sp.total_work_ns;
            rt.eevdf_weight = kEevdfWeights[rt.ctx.tier];
            rt.eevdf_slice_ns = kEevdfBaseSliceNs;
            rt.eevdf_slice_rem_ns = kEevdfBaseSliceNs;
        }

        dsq_decode_.resize(nr_llcs_);
        dsq_prefill_norm_.resize(nr_llcs_);
        dsq_prefill_throt_.resize(nr_llcs_);
        sched_overhead_samples_.reserve(4096);
    }

    SimResult execute() {
        auto wall_t0 = std::chrono::steady_clock::now();

        const uint64_t horizon_ns = bundle_.default_duration_ms * kMs + 250ULL * kMs;
        size_t next_arrival_idx = 1; // 1-based into tasks_
        const size_t total_tasks = tasks_.size() - 1;
        uint64_t completed_cnt = 0;

        uint64_t next_tick_ns = 1ULL * kMs; // 1 ms 周期性调度器巡检

        // 事件驱动主循环
        while (completed_cnt < total_tasks && now_ns_ <= horizon_ns) {
            // 1. 处理当前时刻所有到达的新任务
            while (next_arrival_idx <= total_tasks &&
                   tasks_[next_arrival_idx].spec.arrival_ns <= now_ns_) {
                on_task_arrive(static_cast<uint32_t>(next_arrival_idx));
                next_arrival_idx++;
            }

            // 2. 处理当前时刻到期的上下文切换完成
            for (uint32_t c = 0; c < nr_cpus_; ++c) {
                if (cpus_[c].pending_task_id != kInvalidTaskId &&
                    cpus_[c].ctx_switch_until_ns <= now_ns_) {
                    finish_ctx_switch(c);
                }
            }

            // 3. 若处于周期性 tick 检查点，执行 APS 窗口滚动、带宽重估、防饥饿巡检、切片/抢占复检
            if (now_ns_ >= next_tick_ns) {
                on_periodic_tick();
                next_tick_ns = now_ns_ + 1ULL * kMs;
            }

            // 4. 处理 RT Throttling 解除点 (仅 FIFO)
            if (sim_cfg_.policy == PolicyType::kFifo &&
                sim_cfg_.fifo_rt_throttling &&
                rt_throttled_until_ns_ > 0 &&
                now_ns_ >= rt_throttled_until_ns_) {
                rt_throttled_until_ns_ = 0;
                rt_period_start_ns_ = now_ns_;
                rt_period_used_ns_ = 0;
                try_dispatch_all_idle();
            }

            // 5. 确保所有空闲核尝试拉取可运行任务
            try_dispatch_all_idle();

            // 6. 寻找下一个离散事件时间戳
            uint64_t next_ev = horizon_ns + 1;
            if (next_arrival_idx <= total_tasks) {
                next_ev = std::min(next_ev, tasks_[next_arrival_idx].spec.arrival_ns);
            }

            bool any_active = false;
            for (uint32_t c = 0; c < nr_cpus_; ++c) {
                if (cpus_[c].pending_task_id != kInvalidTaskId) {
                    any_active = true;
                    next_ev = std::min(next_ev, cpus_[c].ctx_switch_until_ns);
                } else if (cpus_[c].running_task_id != kInvalidTaskId) {
                    any_active = true;
                    uint64_t cpu_ev = compute_next_cpu_event_ns(c);
                    next_ev = std::min(next_ev, cpu_ev);
                }
            }

            if (sim_cfg_.policy == PolicyType::kFifo &&
                sim_cfg_.fifo_rt_throttling &&
                rt_throttled_until_ns_ > now_ns_) {
                any_active = true;
                next_ev = std::min(next_ev, rt_throttled_until_ns_);
            }

            if (any_active || has_any_queued_tasks()) {
                next_ev = std::min(next_ev, next_tick_ns);
            } else if (next_arrival_idx > total_tasks) {
                // 全部到达且全部空闲且队列空
                break;
            }

            if (next_ev > horizon_ns) {
                if (now_ns_ < horizon_ns && (any_active || has_any_queued_tasks())) {
                    next_ev = horizon_ns;
                } else {
                    break;
                }
            }

            if (next_ev <= now_ns_) {
                next_ev = now_ns_ + 1ULL;
            }

            // 7. 将物理时间从 now_ns_ 精确推进至 next_ev
            uint64_t dt = next_ev - now_ns_;
            advance_all_cpus(dt, next_ev, completed_cnt);
            now_ns_ = next_ev;

            // 若推进至 horizon 且已经处理完毕，则退出
            if (now_ns_ >= horizon_ns && next_arrival_idx > total_tasks) {
                break;
            }
        }

        auto wall_t1 = std::chrono::steady_clock::now();
        double wall_ms = std::chrono::duration<double, std::milli>(wall_t1 - wall_t0).count();

        return build_result(wall_ms);
    }

private:
    // ---------- 基础拓扑辅助 ----------
    uint32_t cpu_llc(uint32_t cpu) const {
        return cpus_[cpu].ctx.llc_id;
    }

    uint32_t smt_sibling(uint32_t cpu) const {
        uint32_t sib = cpu ^ 1U;
        return (sib < nr_cpus_) ? sib : cpu;
    }

    bool is_cpu_truly_idle(uint32_t cpu) const {
        return cpus_[cpu].running_task_id == kInvalidTaskId &&
               cpus_[cpu].pending_task_id == kInvalidTaskId;
    }

    bool is_phys_core_fully_idle(uint32_t cpu) const {
        uint32_t sib = smt_sibling(cpu);
        return is_cpu_truly_idle(cpu) && (sib == cpu || is_cpu_truly_idle(sib));
    }

    bool is_sibling_running_high_tier(uint32_t cpu) const {
        uint32_t sib = smt_sibling(cpu);
        if (sib == cpu) return false;
        uint32_t stid = (cpus_[sib].running_task_id != kInvalidTaskId)
            ? cpus_[sib].running_task_id
            : cpus_[sib].pending_task_id;
        if (stid == kInvalidTaskId) return false;
        uint8_t stier = tasks_[stid].ctx.tier;
        return (stier == NEURO_TIER_RT_CRITICAL || stier == NEURO_TIER_AI_DECODE);
    }

    // ---------- 调度决策开销计时采样 ----------
    template <typename Fn>
    void timed_sched_decision(Fn&& fn) {
        gstats_.nr_dispatches++;
        // 每 8 次采样一次高精度纳秒计时（大幅降低高频 clock_gettime 本身开销，同时保持数千真实样本）
        if ((gstats_.nr_dispatches & 7ULL) == 0ULL && sched_overhead_samples_.size() < 20000) {
            auto t0 = std::chrono::steady_clock::now();
            fn();
            auto t1 = std::chrono::steady_clock::now();
            uint64_t ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            sched_overhead_samples_.push_back(static_cast<double>(ns));
        } else {
            fn();
        }
    }

    // ---------- 轨迹记录 ----------
    void emit_trace(uint64_t start_ns, uint64_t end_ns, uint32_t cpu, uint32_t tid,
                    uint8_t tier, const char* ev, uint16_t eff_prio) {
        if (!sim_cfg_.record_trace) return;
        if (traces_.size() >= sim_cfg_.max_trace_records) return;
        if (end_ns < sim_cfg_.trace_start_ns || start_ns > sim_cfg_.trace_end_ns) return;
        uint32_t llc = cpu_llc(cpu);
        TraceRecord rec;
        rec.start_ns = start_ns;
        rec.end_ns = end_ns;
        rec.cpu = cpu;
        rec.llc = llc;
        rec.task_id = tid;
        rec.tier = tier;
        rec.event_type = ev;
        rec.eff_prio = eff_prio;
        rec.bw_state = buckets_[llc].bw_state;
        rec.bw_tokens = buckets_[llc].tokens;
        rec.active_prefill = buckets_[llc].active_prefill_cnt;
        traces_.push_back(rec);
    }

    // ---------- APS 窗口滚动 ----------
    void maybe_advance_aps_window() {
        if (sim_cfg_.policy != PolicyType::kNeuroSchedRt) return;
        if (!(cfg_.flags & NEURO_CFG_F_ENABLE_APS)) return;
        if (now_ns_ < aps_.win_start_ns + cfg_.aps_window_ns) return;

        uint64_t steps = (now_ns_ - aps_.win_start_ns) / cfg_.aps_window_ns;
        aps_.win_start_ns += steps * cfg_.aps_window_ns;
        aps_.aps_epoch += static_cast<uint32_t>(steps);
        aps_.over_budget_mask = 0U;
        for (uint32_t d = 0; d < NEURO_MAX_TIERS; ++d) {
            aps_.used_ns[d] = 0ULL;
        }
    }

    // ---------- 任务到达 ----------
    void on_task_arrive(uint32_t tid) {
        auto& t = tasks_[tid];
        t.ctx.ready_since_ns = now_ns_;
        t.last_enqueued_ns = now_ns_;
        t.ctx.state = NEURO_TS_QUEUED;

        // 持久线程继承历史亲和核/迁移时间/APS 窗口记账与债务
        if (t.spec.thread_id != 0) {
            auto it = thread_state_.find(t.spec.thread_id);
            if (it != thread_state_.end()) {
                const auto& st = it->second;
                if (st.last_cpu != kInvalidCpu && st.last_cpu < nr_cpus_) {
                    t.ctx.last_cpu = st.last_cpu;
                }
                t.ctx.last_run_at_ns = st.last_run_at_ns;
                t.ctx.last_mig_ns = st.last_mig_ns;
                t.ctx.aps_epoch = st.aps_epoch;
                t.ctx.win_runtime_ns = (st.aps_epoch == aps_.aps_epoch) ? st.win_runtime_ns : 0ULL;
                t.ctx.debt_ns = st.debt_ns;
                t.ctx.flags |= (st.flags & (NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT));
            }
        }

        // 累加 LLC 活跃 RT/Decode 压力计数（供带宽令牌桶实时感知）
        uint32_t llc = t.ctx.llc_home;
        if (t.ctx.tier == NEURO_TIER_RT_CRITICAL) {
            buckets_[llc].active_rt_cnt++;
        } else if (t.ctx.tier == NEURO_TIER_AI_DECODE) {
            buckets_[llc].active_decode_cnt++;
        }

        enqueue_task(tid, /*is_wakeup=*/true);
    }

    // ---------- 统一入队入口（按策略分派） ----------
    void enqueue_task(uint32_t tid, bool is_wakeup, bool allow_preempt_and_fast = true) {
        timed_sched_decision([&]() {
            gstats_.nr_enqueues++;
            auto& t = tasks_[tid];
            t.ctx.state = NEURO_TS_QUEUED;
            t.last_enqueued_ns = now_ns_;

            switch (sim_cfg_.policy) {
                case PolicyType::kFifo:
                    enqueue_fifo(tid, allow_preempt_and_fast);
                    break;
                case PolicyType::kEevdf:
                    enqueue_eevdf(tid, is_wakeup, allow_preempt_and_fast);
                    break;
                case PolicyType::kStaticPrio:
                    enqueue_static_prio(tid, allow_preempt_and_fast);
                    break;
                case PolicyType::kNeuroSchedRt:
                    enqueue_neurosched(tid, is_wakeup, allow_preempt_and_fast);
                    break;
            }
        });
    }

    // ---------- 策略 1: FIFO (含 Linux 950ms/1000ms RT Throttling) ----------
    void enqueue_fifo(uint32_t tid, bool allow_preempt) {
        auto& t = tasks_[tid];
        uint8_t d = t.ctx.tier;
        if (!t.in_dsq) {
            fifo_queues_[d].push_back(tid);
            t.in_dsq = true;
            t.current_dsq = d;
        }
        if (!allow_preempt) return;
        // 非节流态下：高优可立即抢占低优核
        bool rt_blocked = (sim_cfg_.fifo_rt_throttling &&
                           rt_throttled_until_ns_ > now_ns_ &&
                           d <= NEURO_TIER_AI_DECODE);
        if (!rt_blocked) {
            // 优先找空闲核，其次找运行更低 tier 的核直接抢占
            uint32_t victim_cpu = nr_cpus_;
            uint8_t worst_tier = d;
            for (uint32_t c = 0; c < nr_cpus_; ++c) {
                if (is_cpu_truly_idle(c)) {
                    dispatch_cpu(c);
                    return;
                }
                uint32_t rtid = cpus_[c].running_task_id;
                if (rtid != kInvalidTaskId && tasks_[rtid].ctx.tier > worst_tier) {
                    worst_tier = tasks_[rtid].ctx.tier;
                    victim_cpu = c;
                }
            }
            if (victim_cpu < nr_cpus_) {
                preempt_cpu(victim_cpu);
                dispatch_cpu(victim_cpu);
            }
        }
    }

    // ---------- 策略 2: 忠实还原真实 Linux 6.6+ EEVDF [P0-10] ----------
    int64_t eevdf_curr_vruntime_now(uint32_t cpu) const {
        uint32_t rtid = cpus_[cpu].running_task_id;
        if (rtid == kInvalidTaskId) return cpus_[cpu].eevdf_avg_vruntime;
        const auto& rt = tasks_[rtid];
        uint64_t elapsed = (now_ns_ > rt.cur_run_start_ns) ? (now_ns_ - rt.cur_run_start_ns) : 0ULL;
        int64_t dv = static_cast<int64_t>((elapsed * 1024ULL) / rt.eevdf_weight);
        return rt.eevdf_vruntime + dv;
    }

    void eevdf_update_avg_vruntime(uint32_t cpu) {
        auto& c = cpus_[cpu];
        int64_t weighted_sum = 0;
        int64_t total_w = 0;
        if (c.running_task_id != kInvalidTaskId) {
            auto& rt = tasks_[c.running_task_id];
            int64_t curr_vr = eevdf_curr_vruntime_now(cpu);
            weighted_sum += curr_vr * static_cast<int64_t>(rt.eevdf_weight);
            total_w += static_cast<int64_t>(rt.eevdf_weight);
        }
        for (uint32_t qtid : c.local_dsq) {
            auto& qt = tasks_[qtid];
            weighted_sum += qt.eevdf_vruntime * static_cast<int64_t>(qt.eevdf_weight);
            total_w += static_cast<int64_t>(qt.eevdf_weight);
        }
        if (total_w > 0) {
            c.eevdf_avg_vruntime = weighted_sum / total_w;
        }
        c.eevdf_last_update_ns = now_ns_;
    }

    // 忠实实现 Linux select_task_rq_fair: 优先 last_cpu 空闲 -> 同 LLC 空闲 -> 全局空闲 -> 同 LLC 轻载核
    uint32_t eevdf_select_cpu(const SimTaskRuntime& t) const {
        uint32_t home_llc = t.ctx.llc_home;
        if (t.ctx.last_cpu < nr_cpus_ && is_cpu_truly_idle(t.ctx.last_cpu)) {
            return t.ctx.last_cpu;
        }
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (cpu_llc(c) == home_llc && is_cpu_truly_idle(c)) return c;
        }
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (is_cpu_truly_idle(c)) return c;
        }
        uint32_t best_cpu = (t.ctx.last_cpu < nr_cpus_) ? t.ctx.last_cpu : 0U;
        size_t best_load = cpus_[best_cpu].local_dsq.size() + (is_cpu_truly_idle(best_cpu) ? 0 : 1);
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            size_t load = cpus_[c].local_dsq.size() + (is_cpu_truly_idle(c) ? 0 : 1);
            bool better = (load + 1 < best_load) ||
                          (load < best_load && cpu_llc(c) == home_llc);
            if (better) {
                best_load = load;
                best_cpu = c;
            }
        }
        return best_cpu;
    }

    void enqueue_eevdf(uint32_t tid, bool is_wakeup, bool allow_dispatch) {
        auto& t = tasks_[tid];
        uint32_t target_cpu = eevdf_select_cpu(t);

        eevdf_update_avg_vruntime(target_cpu);
        int64_t avg_v = cpus_[target_cpu].eevdf_avg_vruntime;
        int64_t v_slice = static_cast<int64_t>((kEevdfBaseSliceNs * 1024ULL) / t.eevdf_weight);

        if (is_wakeup || t.ctx.last_cpu != target_cpu) {
            // PLACE_LAG / 跨核重基址归一化：始终锚定目标核 avg_vruntime，绝不产生跨核漂移失步！
            t.eevdf_vruntime = avg_v - std::clamp(t.eevdf_vlag, -v_slice, v_slice);
            if (is_wakeup) {
                t.eevdf_slice_rem_ns = kEevdfBaseSliceNs;
            }
        }
        t.eevdf_vdeadline = t.eevdf_vruntime + v_slice;

        if (!t.in_dsq) {
            cpus_[target_cpu].local_dsq.push_back(tid);
            t.in_dsq = true;
            t.current_dsq = target_cpu;
        }
        eevdf_update_avg_vruntime(target_cpu);

        if (!allow_dispatch) return;
        if (is_cpu_truly_idle(target_cpu)) {
            dispatch_cpu(target_cpu);
            return;
        }

        // 忠实实现 Linux 6.6+ check_preempt_wakeup_fair() 唤醒抢占 [P0-10]
        if (is_wakeup && cpus_[target_cpu].running_task_id != kInvalidTaskId) {
            uint32_t curr_id = cpus_[target_cpu].running_task_id;
            const auto& curr = tasks_[curr_id];
            uint64_t ran_ns = (now_ns_ > curr.cur_run_start_ns) ? (now_ns_ - curr.cur_run_start_ns) : 0ULL;
            int64_t new_avg = cpus_[target_cpu].eevdf_avg_vruntime;
            // 若新唤醒任务具备资格 (vruntime <= avg_v) 且其虚拟截止期严格早于当前任务（满足最小粒度保护）
            if (ran_ns >= kEevdfMinGranNs &&
                t.eevdf_vruntime <= new_avg &&
                t.eevdf_vdeadline < curr.eevdf_vdeadline) {
                preempt_cpu(target_cpu);
                dispatch_cpu(target_cpu);
            }
        }
    }

    // ---------- 策略 3: 传统静态优先级 (无 PIP / 无老化 / 无带宽桶 / 无冷却) ----------
    void enqueue_static_prio(uint32_t tid, bool allow_preempt) {
        auto& t = tasks_[tid];
        t.ctx.eff_prio = cfg_.base_prio[t.ctx.tier];
        t.ctx.vtime_key = neuro_encode_vtime_key(t.ctx.eff_prio, now_ns_);
        if (!t.in_dsq) {
            insert_sorted_vtime(static_global_dsq_, tid);
            t.in_dsq = true;
            t.current_dsq = 0x999ULL;
        }
        if (!allow_preempt) return;

        // 若有空闲核直接派发，否则若存在比自己优先级低的核则触发抢占
        uint32_t victim_cpu = nr_cpus_;
        uint16_t lowest_prio = t.ctx.eff_prio;
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (is_cpu_truly_idle(c)) {
                dispatch_cpu(c);
                return;
            }
            uint32_t rtid = cpus_[c].running_task_id;
            if (rtid != kInvalidTaskId && tasks_[rtid].ctx.eff_prio < lowest_prio) {
                lowest_prio = tasks_[rtid].ctx.eff_prio;
                victim_cpu = c;
            }
        }
        if (victim_cpu < nr_cpus_) {
            preempt_cpu(victim_cpu);
            dispatch_cpu(victim_cpu);
        }
    }

    // ---------- 策略 4: NeuroSched-RT (严格 1:1 RFC-001 全部 7 大机制) ----------
    uint32_t neuro_select_cpu(uint32_t tid, bool& out_fast_idle) {
        out_fast_idle = false;
        auto& t = tasks_[tid];
        uint8_t d = t.ctx.tier;
        uint32_t home_llc = t.ctx.llc_home;
        bool use_anti_pp = (cfg_.flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG) != 0;
        bool use_smt = (cfg_.flags & NEURO_CFG_F_ENABLE_SMT_ISOLATION) != 0;

        bool is_cache_hot = (t.ctx.last_cpu < nr_cpus_) &&
                            (t.ctx.last_run_at_ns > 0) &&
                            (now_ns_ > t.ctx.last_run_at_ns) &&
                            ((now_ns_ - t.ctx.last_run_at_ns) < cfg_.cache_hot_ns[d]);

        bool in_cooldown = use_anti_pp &&
                           (t.ctx.last_cpu < nr_cpus_) &&
                           (t.ctx.last_mig_ns > 0) &&
                           (now_ns_ > t.ctx.last_mig_ns) &&
                           ((now_ns_ - t.ctx.last_mig_ns) < cfg_.mig_cooldown_ns);

        // 1. 若启用防乒乓且原核热/冷却：优先原地复用原核 [P1-05]
        if (use_anti_pp && t.ctx.last_cpu < nr_cpus_) {
            uint32_t prev = t.ctx.last_cpu;
            if (is_cpu_truly_idle(prev)) {
                bool smt_ok = true;
                if (use_smt) {
                    if (d <= NEURO_TIER_AI_DECODE) {
                        smt_ok = is_phys_core_fully_idle(prev);
                    } else if (!(t.ctx.flags & (NEURO_TF_PIP_BOOSTED | NEURO_TF_STARVATION_RESCUE))) {
                        smt_ok = !is_sibling_running_high_tier(prev);
                    }
                }
                if (smt_ok || in_cooldown) {
                    out_fast_idle = true;
                    if (use_smt && d <= NEURO_TIER_AI_DECODE && is_phys_core_fully_idle(prev)) {
                        gstats_.nr_smt_isolated_picks++;
                    }
                    return prev;
                }
            } else if (in_cooldown && d >= NEURO_TIER_AI_PREFILL) {
                // [P1-05] 分级冷却：仅低优 Prefill/BE 在冷却期原核忙时拦截迁出；
                // Tier-0/1 允许在同 LLC 内落位至全空闲物理核（保留 L3 热点、零额外排队！）
                gstats_.nr_mig_blocked_cooldown++;
                cpus_[prev].ctx.mig_blocked_cooldown_cnt++;
                return prev;
            }
        }

        // 2. Tier-0 / Tier-1：优先在同 LLC 寻找整颗物理核全空闲的核 (SMT 物理核隔离)
        // [P1-05] 冷却期内仅允许同 LLC 落位（pass == 0），拦截跨 LLC 迁移！
        if (use_smt && d <= NEURO_TIER_AI_DECODE) {
            for (int pass = 0; pass < 2; ++pass) {
                if (pass == 1 && in_cooldown && d != NEURO_TIER_RT_CRITICAL) {
                    gstats_.nr_mig_blocked_cooldown++;
                    if (t.ctx.last_cpu < nr_cpus_) cpus_[t.ctx.last_cpu].ctx.mig_blocked_cooldown_cnt++;
                    break;
                }
                for (uint32_t c = 0; c < nr_cpus_; ++c) {
                    if (pass == 0 && cpu_llc(c) != home_llc) continue;
                    if (pass == 1 && cpu_llc(c) == home_llc) continue;
                    if (is_phys_core_fully_idle(c)) {
                        out_fast_idle = true;
                        gstats_.nr_smt_isolated_picks++;
                        return c;
                    }
                }
            }
        }

        // 3. 寻找普通空闲核（启用防乒乓时优先同 LLC 且冷却期拦截跨 LLC；关闭时轮转贪心）
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1 && use_anti_pp && (in_cooldown || (is_cache_hot && d >= NEURO_TIER_AI_PREFILL))) {
                if (in_cooldown) {
                    gstats_.nr_mig_blocked_cooldown++;
                    if (t.ctx.last_cpu < nr_cpus_) cpus_[t.ctx.last_cpu].ctx.mig_blocked_cooldown_cnt++;
                }
                break;
            }
            for (uint32_t step = 0; step < nr_cpus_; ++step) {
                uint32_t c = use_anti_pp ? step : ((rr_cpu_cursor_ + step) % nr_cpus_);
                if (use_anti_pp) {
                    if (pass == 0 && cpu_llc(c) != home_llc) continue;
                    if (pass == 1 && cpu_llc(c) == home_llc) continue;
                } else if (pass == 1) {
                    break;
                }
                if (!is_cpu_truly_idle(c)) continue;
                if (use_smt && d >= NEURO_TIER_AI_PREFILL &&
                    !(t.ctx.flags & (NEURO_TF_PIP_BOOSTED | NEURO_TF_STARVATION_RESCUE)) &&
                    is_sibling_running_high_tier(c)) {
                    continue;
                }
                out_fast_idle = true;
                if (!use_anti_pp) rr_cpu_cursor_ = (c + 1U) % nr_cpus_;
                return c;
            }
        }

        // 返回亲和建议核
        if (t.ctx.last_cpu < nr_cpus_) return t.ctx.last_cpu;
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (cpu_llc(c) == home_llc) return c;
        }
        return 0;
    }

    void enqueue_neurosched(uint32_t tid, bool is_wakeup, bool allow_preempt_and_fast) {
        maybe_advance_aps_window();

        auto& t = tasks_[tid];
        // 对齐真实内核单 task_struct 状态：若所属持久线程已触发 Bankruptcy 或背负债务，实时同步至排队分身 [P1-QA-04]
        if (t.spec.thread_id != 0) {
            auto it = thread_state_.find(t.spec.thread_id);
            if (it != thread_state_.end()) {
                const auto& st = it->second;
                if (st.aps_epoch == aps_.aps_epoch) {
                    if (st.win_runtime_ns > t.ctx.win_runtime_ns) t.ctx.win_runtime_ns = st.win_runtime_ns;
                    if (st.flags & (NEURO_TF_BANKRUPT | NEURO_TF_APS_PENALIZED)) {
                        t.ctx.flags |= (st.flags & (NEURO_TF_BANKRUPT | NEURO_TF_APS_PENALIZED));
                        if (st.flags & NEURO_TF_BANKRUPT) t.ever_bankrupt = true;
                    }
                }
                if (st.debt_ns > t.ctx.debt_ns) t.ctx.debt_ns = st.debt_ns;
            }
        }

        uint8_t d = t.ctx.tier;
        uint32_t llc = t.ctx.llc_home;

        // 惰性步进本 LLC 带宽令牌桶
        int32_t bw_tr = neuro_bw_step_state(&buckets_[llc], &cfg_, now_ns_);
        if (bw_tr == 1 && allow_preempt_and_fast) {
            on_bw_unthrottle_wake(llc);
        } else if (bw_tr == -1) {
            gstats_.nr_bw_throttles++;
            emit_trace(now_ns_, now_ns_ + 1000ULL, llc * (nr_cpus_ / nr_llcs_),
                       tid, d, "BW_THROTTLE", t.ctx.eff_prio);
        }

        // 计算精确有效优先级（首次唤醒/入队应用债务指数衰减）
        neuro_calc_eff_prio_ex(&t.ctx, &cfg_, now_ns_, is_wakeup ? 1U : 0U);
        t.ctx.vtime_key = neuro_encode_vtime_key(t.ctx.eff_prio, now_ns_);

        // 计算时间片（考虑 Bankruptcy 折半与 Prefill 节流短片）
        uint64_t slice = cfg_.base_slice_ns[d];
        if (t.ctx.flags & NEURO_TF_STARVATION_RESCUE) {
            slice = cfg_.rescue_slice_ns;
        } else if (d == NEURO_TIER_AI_PREFILL &&
                   (cfg_.flags & NEURO_CFG_F_ENABLE_BW_TB) &&
                   buckets_[llc].bw_state == NEURO_BW_THROTTLED) {
            slice = cfg_.prefill_throttled_slice_ns;
        }
        if ((cfg_.flags & NEURO_CFG_F_ENABLE_APS) && (t.ctx.flags & NEURO_TF_APS_PENALIZED)) {
            slice = std::max(slice >> 1, cfg_.min_granularity_ns);
        }
        bool is_bankrupt = ((cfg_.flags & NEURO_CFG_F_ENABLE_APS) &&
                            (t.ctx.flags & NEURO_TF_BANKRUPT) &&
                            !(t.ctx.flags & NEURO_TF_PIP_BOOSTED));
        if (is_bankrupt) {
            // 破产流氓降级至 Liveness Floor (prio=10)，赋予温和 2ms 切片避免 0.5ms 碎片化切换/迁移风暴，
            // 守规高优与 BE 仍可无条件抢占或 2ms 内平滑消费 [P1-QA-04]
            slice = std::max(slice, 2ULL * kMs);
        }
        t.ctx.slice_rem_ns = slice;

        // 尝试 select_cpu 快路径
        bool fast_idle = false;
        uint32_t target_cpu = neuro_select_cpu(tid, fast_idle);

        // 若带宽处于节流态且 Prefill 已达并发门控上限，不走空闲核直通，必须入节流隔离队列！
        bool prefill_gated = (d == NEURO_TIER_AI_PREFILL &&
                              (cfg_.flags & NEURO_CFG_F_ENABLE_BW_TB) &&
                              buckets_[llc].bw_state == NEURO_BW_THROTTLED &&
                              !(t.ctx.flags & (NEURO_TF_PIP_BOOSTED | NEURO_TF_STARVATION_RESCUE)) &&
                              neuro_bw_pressure_load(&buckets_[llc]) > 0U &&
                              buckets_[llc].active_prefill_cnt >= buckets_[llc].max_throttled_conc);

        // 仅当 Prefill 超支且 BE 具备 APS_GUARANTEED 排队等待时，禁止 Prefill 跳过仲裁直通
        bool aps_yield = false;
        if ((cfg_.flags & NEURO_CFG_F_ENABLE_APS) &&
            d == NEURO_TIER_AI_PREFILL &&
            (aps_.over_budget_mask & (1U << d)) &&
            !(t.ctx.flags & (NEURO_TF_PIP_BOOSTED | NEURO_TF_STARVATION_RESCUE)) &&
            aps_.queued_cnt[NEURO_TIER_BEST_EFFORT] > 0 &&
            !(aps_.over_budget_mask & (1U << NEURO_TIER_BEST_EFFORT))) {
            aps_yield = true;
        }

        if (allow_preempt_and_fast && fast_idle && !prefill_gated && !aps_yield && !is_bankrupt) {
            // 直通目标核 SCX_DSQ_LOCAL 快路径
            gstats_.nr_local_fast_paths++;
            cpus_[target_cpu].ctx.local_dispatch_cnt++;
            start_task_on_cpu(target_cpu, tid);
            return;
        }

        // 路由至对应的分级自定义 DSQ (全部使用 vtime_key 有序插入 [V-14])
        if (is_bankrupt) {
            // Bankruptcy 软熔断降级至 DSQ_BE_FALLBACK 队尾 (Liveness 优先级 10 < 守规 BE 150) [V-10]
            t.ctx.vtime_key = neuro_encode_vtime_key(10U, now_ns_);
            push_neuro_dsq(NEURO_DSQ_BE_FALLBACK, tid);
        } else if (t.ctx.flags & NEURO_TF_STARVATION_RESCUE) {
            push_neuro_dsq(NEURO_DSQ_RESCUE, tid);
        } else if (d == NEURO_TIER_RT_CRITICAL ||
                   ((t.ctx.flags & NEURO_TF_PIP_BOOSTED) && t.ctx.eff_prio >= cfg_.base_prio[NEURO_TIER_RT_CRITICAL])) {
            push_neuro_dsq(NEURO_DSQ_RT_OVERFLOW, tid);
        } else if (d == NEURO_TIER_AI_DECODE ||
                   ((t.ctx.flags & NEURO_TF_PIP_BOOSTED) && t.ctx.eff_prio >= cfg_.base_prio[NEURO_TIER_AI_DECODE])) {
            push_neuro_dsq(NEURO_DSQ_DECODE_SHARED(llc), tid);
        } else if (d == NEURO_TIER_AI_PREFILL) {
            if ((cfg_.flags & NEURO_CFG_F_ENABLE_BW_TB) && buckets_[llc].bw_state == NEURO_BW_THROTTLED) {
                t.ctx.flags |= NEURO_TF_BW_THROTTLED;
                push_neuro_dsq(NEURO_DSQ_PREFILL_THROTTLED(llc), tid);
            } else {
                t.ctx.flags &= ~NEURO_TF_BW_THROTTLED;
                push_neuro_dsq(NEURO_DSQ_PREFILL_NORMAL(llc), tid);
            }
        } else {
            push_neuro_dsq(NEURO_DSQ_BE_FALLBACK, tid);
        }

        // 高优抢占 IPI (SCX_KICK_PREEMPT)：Tier-0 / Tier-1 / PIP 提权 / 饥饿救济可立即抢占更低优核
        bool can_preempt = allow_preempt_and_fast && !is_bankrupt && !aps_yield &&
                           (d <= NEURO_TIER_AI_DECODE ||
                            (t.ctx.flags & (NEURO_TF_PIP_BOOSTED | NEURO_TF_STARVATION_RESCUE)));
        if (can_preempt) {
            uint32_t victim = find_preempt_victim_cpu(t.ctx.eff_prio, llc, d);
            if (victim < nr_cpus_) {
                gstats_.nr_preempt_kicks++;
                cpus_[victim].ctx.preempt_kick_cnt++;
                preempt_cpu(victim);
                dispatch_cpu(victim);
            }
        }
    }

    uint32_t find_preempt_victim_cpu(uint16_t incoming_prio, uint32_t pref_llc, uint8_t incoming_tier) const {
        bool use_smt = (cfg_.flags & NEURO_CFG_F_ENABLE_SMT_ISOLATION) != 0;
        uint32_t best_cpu = nr_cpus_;
        uint16_t lowest_prio = incoming_prio;
        bool best_same_llc = false;

        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (is_cpu_truly_idle(c)) return c; // 理论上已被 fast_idle 拦截，保底处理
            uint32_t rtid = cpus_[c].running_task_id;
            if (rtid == kInvalidTaskId) continue; // 正在切换中不重复打断
            const auto& rt = tasks_[rtid];
            if (rt.ctx.eff_prio >= incoming_prio) continue;
            // 同为非 RT 的情况下，尊重极短最小粒度（防止刚跑几微秒来回抖动），但 Tier-0 和 PIP 绝对零等待抢占！
            if (incoming_tier != NEURO_TIER_RT_CRITICAL &&
                !(incoming_prio >= cfg_.rescue_prio) &&
                rt.ctx.tier == incoming_tier &&
                now_ns_ < rt.cur_run_start_ns + cfg_.min_granularity_ns) {
                continue;
            }
            // SMT 隔离偏好：尽量抢占“兄弟核未在跑 RT/Decode”的核
            bool sib_high = use_smt && is_sibling_running_high_tier(c);
            uint16_t score_prio = rt.ctx.eff_prio + (sib_high ? 100U : 0U);
            bool same_llc = (cpu_llc(c) == pref_llc);
            if (best_cpu == nr_cpus_ ||
                (same_llc && !best_same_llc && score_prio <= lowest_prio + 50U) ||
                score_prio < lowest_prio) {
                lowest_prio = score_prio;
                best_cpu = c;
                best_same_llc = same_llc;
            }
        }
        return best_cpu;
    }

    // ---------- DSQ 辅助容器操作 ----------
    std::vector<uint32_t>* resolve_neuro_dsq(uint64_t dsq_id) {
        if (dsq_id == NEURO_DSQ_RT_OVERFLOW) return &dsq_rt_overflow_;
        if (dsq_id == NEURO_DSQ_RESCUE) return &dsq_rescue_;
        if (dsq_id == NEURO_DSQ_BE_FALLBACK) return &dsq_be_fallback_;
        if (dsq_id >= NEURO_DSQ_DECODE_BASE && dsq_id < NEURO_DSQ_DECODE_BASE + nr_llcs_) {
            return &dsq_decode_[dsq_id - NEURO_DSQ_DECODE_BASE];
        }
        if (dsq_id >= NEURO_DSQ_PREFILL_NORM_BASE && dsq_id < NEURO_DSQ_PREFILL_NORM_BASE + nr_llcs_) {
            return &dsq_prefill_norm_[dsq_id - NEURO_DSQ_PREFILL_NORM_BASE];
        }
        if (dsq_id >= NEURO_DSQ_PREFILL_THROT_BASE && dsq_id < NEURO_DSQ_PREFILL_THROT_BASE + nr_llcs_) {
            return &dsq_prefill_throt_[dsq_id - NEURO_DSQ_PREFILL_THROT_BASE];
        }
        return &dsq_be_fallback_;
    }

    void insert_sorted_vtime(std::vector<uint32_t>& q, uint32_t tid) {
        uint64_t key = tasks_[tid].ctx.vtime_key;
        auto it = std::upper_bound(q.begin(), q.end(), key,
                                   [this](uint64_t k, uint32_t other_id) {
                                       return k < tasks_[other_id].ctx.vtime_key;
                                   });
        q.insert(it, tid);
    }

    void push_neuro_dsq(uint64_t dsq_id, uint32_t tid) {
        auto& t = tasks_[tid];
        if (t.in_dsq) {
            remove_from_current_dsq(tid);
        }
        auto* q = resolve_neuro_dsq(dsq_id);
        insert_sorted_vtime(*q, tid);
        t.in_dsq = true;
        t.current_dsq = dsq_id;
        aps_.queued_cnt[t.ctx.tier & 3U]++;
    }

    void remove_from_current_dsq(uint32_t tid) {
        auto& t = tasks_[tid];
        if (!t.in_dsq) return;
        if (sim_cfg_.policy == PolicyType::kNeuroSchedRt) {
            auto* q = resolve_neuro_dsq(t.current_dsq);
            auto it = std::find(q->begin(), q->end(), tid);
            if (it != q->end()) q->erase(it);
            uint32_t d = t.ctx.tier & 3U;
            if (aps_.queued_cnt[d] > 0) aps_.queued_cnt[d]--;
        } else if (sim_cfg_.policy == PolicyType::kStaticPrio) {
            auto it = std::find(static_global_dsq_.begin(), static_global_dsq_.end(), tid);
            if (it != static_global_dsq_.end()) static_global_dsq_.erase(it);
        } else if (sim_cfg_.policy == PolicyType::kFifo) {
            auto& q = fifo_queues_[t.current_dsq & 3U];
            auto it = std::find(q.begin(), q.end(), tid);
            if (it != q.end()) q.erase(it);
        } else if (sim_cfg_.policy == PolicyType::kEevdf) {
            auto& q = cpus_[t.current_dsq].local_dsq;
            auto it = std::find(q.begin(), q.end(), tid);
            if (it != q.end()) q.erase(it);
        }
        t.in_dsq = false;
    }

    uint32_t pop_neuro_dsq(uint64_t dsq_id, uint32_t target_cpu, bool enforce_cooldown) {
        auto* q = resolve_neuro_dsq(dsq_id);
        if (q->empty()) return kInvalidTaskId;

        bool anti_pp_enabled = (cfg_.flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG) != 0;
        // [P0-11/P1-05/P1-QA-04] 同域本地消费开启防乒乓时，有界扫描队头同优先级任务优先命中 last_cpu == target_cpu 消除冷迁移！
        if (!enforce_cooldown && anti_pp_enabled && q->size() > 1) {
            uint16_t head_prio = tasks_[(*q)[0]].ctx.eff_prio;
            bool head_bankrupt = (tasks_[(*q)[0]].ctx.flags & NEURO_TF_BANKRUPT) != 0;
            size_t max_probe = (dsq_id == NEURO_DSQ_BE_FALLBACK && head_bankrupt) ? 16U : 4U;
            size_t probe_lim = std::min<size_t>(q->size(), max_probe);
            for (size_t i = 0; i < probe_lim; ++i) {
                uint32_t tid = (*q)[i];
                auto& t = tasks_[tid];
                if (head_bankrupt) {
                    if (!(t.ctx.flags & NEURO_TF_BANKRUPT)) break;
                } else if (t.ctx.eff_prio + 16U < head_prio) {
                    break;
                }
                if (t.ctx.last_cpu == target_cpu) {
                    q->erase(q->begin() + static_cast<std::ptrdiff_t>(i));
                    t.in_dsq = false;
                    if (aps_.queued_cnt[t.ctx.tier] > 0) aps_.queued_cnt[t.ctx.tier]--;
                    return tid;
                }
            }
        }

        bool use_anti_pp = enforce_cooldown && anti_pp_enabled;
        for (size_t i = 0; i < q->size(); ++i) {
            uint32_t tid = (*q)[i];
            auto& t = tasks_[tid];
            if (use_anti_pp &&
                t.ctx.last_cpu < nr_cpus_ &&
                t.ctx.last_cpu != target_cpu &&
                t.ctx.last_mig_ns > 0 &&
                now_ns_ > t.ctx.last_mig_ns &&
                (now_ns_ - t.ctx.last_mig_ns) < cfg_.mig_cooldown_ns) {
                uint64_t waited = (now_ns_ > t.ctx.ready_since_ns) ? (now_ns_ - t.ctx.ready_since_ns) : 0ULL;
                if (t.ctx.tier != NEURO_TIER_RT_CRITICAL &&
                    waited < 3ULL * cfg_.cache_hot_ns[t.ctx.tier]) {
                    gstats_.nr_mig_blocked_cooldown++;
                    cpus_[target_cpu].ctx.mig_blocked_cooldown_cnt++;
                    continue;
                }
            }
            q->erase(q->begin() + static_cast<std::ptrdiff_t>(i));
            t.in_dsq = false;
            if (aps_.queued_cnt[t.ctx.tier] > 0) aps_.queued_cnt[t.ctx.tier]--;
            return tid;
        }
        return kInvalidTaskId;
    }

    bool has_any_queued_tasks() const {
        if (sim_cfg_.policy == PolicyType::kFifo) {
            for (const auto& q : fifo_queues_) if (!q.empty()) return true;
            return false;
        }
        if (sim_cfg_.policy == PolicyType::kEevdf) {
            for (const auto& c : cpus_) if (!c.local_dsq.empty()) return true;
            return false;
        }
        if (sim_cfg_.policy == PolicyType::kStaticPrio) {
            return !static_global_dsq_.empty();
        }
        if (!dsq_rt_overflow_.empty() || !dsq_rescue_.empty() || !dsq_be_fallback_.empty()) return true;
        for (uint32_t l = 0; l < nr_llcs_; ++l) {
            if (!dsq_decode_[l].empty() || !dsq_prefill_norm_[l].empty() || !dsq_prefill_throt_[l].empty()) {
                return true;
            }
        }
        return false;
    }

    // ---------- 调度派发 dispatch(cpu) ----------
    void try_dispatch_all_idle() {
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (is_cpu_truly_idle(c)) {
                dispatch_cpu(c);
            }
        }
    }

    void dispatch_cpu(uint32_t cpu) {
        if (!is_cpu_truly_idle(cpu)) return;
        timed_sched_decision([&]() {
            switch (sim_cfg_.policy) {
                case PolicyType::kFifo:
                    dispatch_fifo(cpu);
                    break;
                case PolicyType::kEevdf:
                    dispatch_eevdf(cpu);
                    break;
                case PolicyType::kStaticPrio:
                    dispatch_static_prio(cpu);
                    break;
                case PolicyType::kNeuroSchedRt:
                    dispatch_neurosched(cpu);
                    break;
            }
        });
    }

    void dispatch_fifo(uint32_t cpu) {
        bool rt_throttled = (sim_cfg_.fifo_rt_throttling && rt_throttled_until_ns_ > now_ns_);
        uint32_t start_d = rt_throttled ? NEURO_TIER_AI_PREFILL : NEURO_TIER_RT_CRITICAL;
        for (uint32_t d = start_d; d < NEURO_MAX_TIERS; ++d) {
            if (!fifo_queues_[d].empty()) {
                uint32_t tid = fifo_queues_[d].front();
                fifo_queues_[d].erase(fifo_queues_[d].begin());
                tasks_[tid].in_dsq = false;
                start_task_on_cpu(cpu, tid);
                return;
            }
        }
    }

    void dispatch_eevdf(uint32_t cpu) {
        // 若本地队列为空，执行无冷却负载窃取（从最长队列拉取）
        if (cpus_[cpu].local_dsq.empty()) {
            uint32_t busiest = nr_cpus_;
            size_t max_q = 0;
            for (uint32_t c = 0; c < nr_cpus_; ++c) {
                if (c == cpu) continue;
                if (cpus_[c].local_dsq.size() > max_q) {
                    max_q = cpus_[c].local_dsq.size();
                    busiest = c;
                }
            }
            if (busiest < nr_cpus_ && max_q > 0) {
                // [P0-10] 忠实实现 EEVDF 跨核窃取：先在源核计算 vlag，迁入目标核后按目标核 avg_vruntime 重基址归一化！
                eevdf_update_avg_vruntime(busiest);
                uint32_t stolen = cpus_[busiest].local_dsq.back();
                cpus_[busiest].local_dsq.pop_back();
                auto& st = tasks_[stolen];
                st.eevdf_vlag = cpus_[busiest].eevdf_avg_vruntime - st.eevdf_vruntime;
                eevdf_update_avg_vruntime(busiest);

                eevdf_update_avg_vruntime(cpu);
                int64_t v_slice = static_cast<int64_t>((kEevdfBaseSliceNs * 1024ULL) / st.eevdf_weight);
                st.eevdf_vruntime = cpus_[cpu].eevdf_avg_vruntime - std::clamp(st.eevdf_vlag, -v_slice, v_slice);
                st.eevdf_vdeadline = st.eevdf_vruntime + v_slice;
                st.current_dsq = cpu;
                cpus_[cpu].local_dsq.push_back(stolen);
                gstats_.nr_steal_success++;
            }
        }
        if (cpus_[cpu].local_dsq.empty()) return;

        eevdf_update_avg_vruntime(cpu);
        int64_t avg_v = cpus_[cpu].eevdf_avg_vruntime;

        // __pick_eevdf(): 在所有 eligible (vruntime <= avg_v) 任务中选最早 vdeadline；若无 eligible 则选最小 vruntime
        size_t best_idx = SIZE_MAX;
        int64_t best_vd = std::numeric_limits<int64_t>::max();
        for (size_t i = 0; i < cpus_[cpu].local_dsq.size(); ++i) {
            auto& t = tasks_[cpus_[cpu].local_dsq[i]];
            if (t.eevdf_vruntime <= avg_v) {
                if (t.eevdf_vdeadline < best_vd) {
                    best_vd = t.eevdf_vdeadline;
                    best_idx = i;
                }
            }
        }
        if (best_idx == SIZE_MAX) {
            int64_t min_vr = std::numeric_limits<int64_t>::max();
            for (size_t i = 0; i < cpus_[cpu].local_dsq.size(); ++i) {
                auto& t = tasks_[cpus_[cpu].local_dsq[i]];
                if (t.eevdf_vruntime < min_vr) {
                    min_vr = t.eevdf_vruntime;
                    best_idx = i;
                }
            }
        }

        uint32_t tid = cpus_[cpu].local_dsq[best_idx];
        cpus_[cpu].local_dsq.erase(cpus_[cpu].local_dsq.begin() + static_cast<std::ptrdiff_t>(best_idx));
        tasks_[tid].in_dsq = false;
        tasks_[tid].eevdf_slice_rem_ns = kEevdfBaseSliceNs;
        start_task_on_cpu(cpu, tid);
    }

    void dispatch_static_prio(uint32_t cpu) {
        if (static_global_dsq_.empty()) return;
        uint32_t tid = static_global_dsq_.front();
        static_global_dsq_.erase(static_global_dsq_.begin());
        tasks_[tid].in_dsq = false;
        tasks_[tid].ctx.slice_rem_ns = 2ULL * kMs;
        start_task_on_cpu(cpu, tid);
    }

    // RFC-001 §6.3 P1~P6 确定性消费序位
    void dispatch_neurosched(uint32_t cpu) {
        maybe_advance_aps_window();
        uint32_t llc = cpu_llc(cpu);
        bool use_aps = (cfg_.flags & NEURO_CFG_F_ENABLE_APS) != 0;
        bool use_bw  = (cfg_.flags & NEURO_CFG_F_ENABLE_BW_TB) != 0;
        bool use_smt = (cfg_.flags & NEURO_CFG_F_ENABLE_SMT_ISOLATION) != 0;
        bool use_anti_pp = (cfg_.flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG) != 0;

        int32_t bw_tr = neuro_bw_step_state(&buckets_[llc], &cfg_, now_ns_);
        if (bw_tr == 1) {
            // [P0-QA-01] 传入 skip_cpu=cpu 彻底杜绝递归重入 dispatch_cpu(cpu) 导致 pending_task_id 被外层覆盖蒸发！
            on_bw_unthrottle_wake(llc, cpu);
            if (!is_cpu_truly_idle(cpu)) return;
        } else if (bw_tr == -1) {
            gstats_.nr_bw_throttles++;
        }

        uint32_t picked = kInvalidTaskId;

        // P1: DSQ_RT_OVERFLOW (正常守规 Tier-0 无条件最优先；失控 RT 已通过 Bankruptcy 降级至 BE_FALLBACK)
        picked = pop_neuro_dsq(NEURO_DSQ_RT_OVERFLOW, cpu, false);
        if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }

        // P2: DSQ_RESCUE (防饥饿逃逸与 APS 救济，优先级 880 < 900)
        picked = pop_neuro_dsq(NEURO_DSQ_RESCUE, cpu, false);
        if (picked != kInvalidTaskId) {
            cpus_[cpu].ctx.rescue_cnt++;
            gstats_.nr_starvation_rescues++;
            start_task_on_cpu(cpu, picked);
            return;
        }

        // P3: 本 LLC 域 DSQ_DECODE_SHARED(llc)
        // 仅当 Tier-1 自身超支 40% APS 预算且 Tier-3 守规 BE 具备 APS_GUARANTEED 时，先放行 BE 守住 10% 底线
        bool be_guaranteed = use_aps &&
                             !(aps_.over_budget_mask & (1U << NEURO_TIER_BEST_EFFORT)) &&
                             !dsq_be_fallback_.empty() &&
                             !(tasks_[dsq_be_fallback_.front()].ctx.flags & NEURO_TF_BANKRUPT);
        if (be_guaranteed && (aps_.over_budget_mask & (1U << NEURO_TIER_AI_DECODE))) {
            picked = pop_neuro_dsq(NEURO_DSQ_BE_FALLBACK, cpu, false);
            if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
        }
        picked = pop_neuro_dsq(NEURO_DSQ_DECODE_SHARED(llc), cpu, false);
        if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }

        // 若 SMT 兄弟核正在运行 RT/Decode 且启用 SMT 隔离，避免在同一物理核上启动重干扰的 Prefill
        bool smt_block_low = use_smt && is_sibling_running_high_tier(cpu);

        // P4: APS 保障与带宽令牌桶联合裁决 Prefill / BE (RFC-001 §6.3 P4)
        if (be_guaranteed && (aps_.over_budget_mask & (1U << NEURO_TIER_AI_PREFILL))) {
            picked = pop_neuro_dsq(NEURO_DSQ_BE_FALLBACK, cpu, false);
            if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
        }

        if (!smt_block_low) {
            auto& b = buckets_[llc];
            uint32_t p_load = neuro_bw_pressure_load(&b);
            if (!use_bw || b.bw_state == NEURO_BW_NORMAL) {
                picked = pop_neuro_dsq(NEURO_DSQ_PREFILL_NORMAL(llc), cpu, false);
                if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
                // 顺带清扫残留的节流队列
                picked = pop_neuro_dsq(NEURO_DSQ_PREFILL_THROTTLED(llc), cpu, false);
                if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
            } else {
                // NEURO_BW_THROTTLED：受并发门控 max_throttled_conc 约束（或无高压 p_load==0）
                if (b.active_prefill_cnt < b.max_throttled_conc || p_load == 0U) {
                    picked = pop_neuro_dsq(NEURO_DSQ_PREFILL_THROTTLED(llc), cpu, false);
                    if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
                    // [P0-04] 顺带清扫节流切换前残留于 PREFILL_NORMAL 的任务，彻底消除队列孤岛
                    picked = pop_neuro_dsq(NEURO_DSQ_PREFILL_NORMAL(llc), cpu, false);
                    if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
                }
            }
        }

        // P5: DSQ_BE_FALLBACK
        if (!smt_block_low || !dsq_be_fallback_.empty()) {
            // 若 BE 队列里有等待超过 8ms 的任务，打破 SMT 抑制保障活性
            bool allow_be = !smt_block_low;
            if (!allow_be && !dsq_be_fallback_.empty()) {
                uint32_t head = dsq_be_fallback_.front();
                if (now_ns_ > tasks_[head].ctx.ready_since_ns + 8ULL * kMs) allow_be = true;
            }
            if (allow_be) {
                picked = pop_neuro_dsq(NEURO_DSQ_BE_FALLBACK, cpu, false);
                if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
            }
        }

        // P6: 防抖动跨 LLC Work-Stealing (RFC-001 §6.4.5)
        if (nr_llcs_ > 1) {
            bool steal_ready = !use_anti_pp ||
                               (cpus_[cpu].ctx.last_steal_ns == 0) ||
                               (now_ns_ >= cpus_[cpu].ctx.last_steal_ns + NEURO_DFL_STEAL_COOLDOWN_NS);
            if (steal_ready) {
                uint32_t thresh = use_anti_pp ? cfg_.mig_imbalance_thresh : 1U;
                uint32_t max_probes = std::min<uint32_t>(cfg_.steal_max_probes, nr_llcs_ - 1U);
                for (uint32_t i = 0; i < max_probes; ++i) {
                    uint32_t probe_llc = (llc + 1U + i) % nr_llcs_;
                    if (dsq_decode_[probe_llc].size() >= thresh) {
                        picked = pop_neuro_dsq(NEURO_DSQ_DECODE_SHARED(probe_llc), cpu, use_anti_pp);
                        if (picked != kInvalidTaskId) {
                            cpus_[cpu].ctx.last_steal_ns = now_ns_;
                            cpus_[cpu].ctx.steal_success_cnt++;
                            gstats_.nr_steal_success++;
                            start_task_on_cpu(cpu, picked);
                            return;
                        }
                    }
                    if (!smt_block_low &&
                        (!use_bw || buckets_[probe_llc].bw_state == NEURO_BW_NORMAL) &&
                        dsq_prefill_norm_[probe_llc].size() >= thresh) {
                        picked = pop_neuro_dsq(NEURO_DSQ_PREFILL_NORMAL(probe_llc), cpu, use_anti_pp);
                        if (picked != kInvalidTaskId) {
                            cpus_[cpu].ctx.last_steal_ns = now_ns_;
                            cpus_[cpu].ctx.steal_success_cnt++;
                            gstats_.nr_steal_success++;
                            start_task_on_cpu(cpu, picked);
                            return;
                        }
                    }
                }
            }
        }

        // SMT 兜底：若无高优阻塞且 Prefill 已长时间等待，允许借用
        if (smt_block_low) {
            auto& b = buckets_[llc];
            if (!use_bw || b.bw_state == NEURO_BW_NORMAL) {
                if (!dsq_prefill_norm_[llc].empty()) {
                    uint32_t head = dsq_prefill_norm_[llc].front();
                    if (now_ns_ > tasks_[head].ctx.ready_since_ns + 15ULL * kMs) {
                        picked = pop_neuro_dsq(NEURO_DSQ_PREFILL_NORMAL(llc), cpu, false);
                        if (picked != kInvalidTaskId) { start_task_on_cpu(cpu, picked); return; }
                    }
                }
            }
        }
    }

    void on_bw_unthrottle_wake(uint32_t llc, uint32_t skip_cpu = UINT32_MAX) {
        if (dsq_prefill_throt_[llc].empty() && dsq_prefill_norm_[llc].empty()) return;
        emit_trace(now_ns_, now_ns_ + 1000ULL, llc * (nr_cpus_ / nr_llcs_),
                   0, NEURO_TIER_AI_PREFILL, "BW_UNTHROTTLE", 0);
        uint32_t woken = 0;
        for (uint32_t c = 0; c < nr_cpus_ && woken < 2U; ++c) {
            if (c == skip_cpu) continue;
            if (cpu_llc(c) == llc && is_cpu_truly_idle(c)) {
                gstats_.nr_bw_unthrottle_kicks++;
                dispatch_cpu(c);
                woken++;
            }
        }
    }

    // ---------- 任务上核与下核 (running / stopping / preempt) ----------
    void start_task_on_cpu(uint32_t cpu, uint32_t tid) {
        auto& t = tasks_[tid];
        auto& c = cpus_[cpu];
        // [P0-QA-01] 硬不变量守卫：绝不允许覆盖非空闲 CPU 上的在运行/待切换任务
        if (!is_cpu_truly_idle(cpu)) {
            std::fprintf(stderr, "[FATAL] start_task_on_cpu(%u, %u) on non-idle cpu (run=%u pend=%u)\n",
                         cpu, tid, c.running_task_id, c.pending_task_id);
            std::abort();
        }

        // 统计迁移开销与冷缓存重热惩罚
        uint64_t switch_overhead = kCtxSwitchNs;
        if (t.ctx.last_cpu != kInvalidCpu && t.ctx.last_cpu < nr_cpus_ && t.ctx.last_cpu != cpu) {
            t.ctx.mig_count++;
            t.ctx.last_mig_ns = now_ns_;
            gstats_.nr_mig_total++;

            bool cross_llc = (cpu_llc(t.ctx.last_cpu) != cpu_llc(cpu));
            bool was_hot = (t.ctx.last_run_at_ns > 0) &&
                           (now_ns_ > t.ctx.last_run_at_ns) &&
                           ((now_ns_ - t.ctx.last_run_at_ns) < cfg_.cache_hot_ns[t.ctx.tier]);
            if (cross_llc) {
                switch_overhead += kCrossLlcMigNs;
                if (was_hot) {
                    uint64_t extra = std::min<uint64_t>((t.spec.total_work_ns * 28ULL) / 100ULL, 300ULL * kUs);
                    t.work_rem_ns += extra;
                }
            } else {
                switch_overhead += kSameLlcMigNs;
                if (was_hot) {
                    uint64_t extra = std::min<uint64_t>((t.spec.total_work_ns * 12ULL) / 100ULL, 80ULL * kUs);
                    t.work_rem_ns += extra;
                }
            }
        }

        // 累加本轮队列等待时间
        if (now_ns_ > t.last_enqueued_ns) {
            t.queue_wait_total_ns += (now_ns_ - t.last_enqueued_ns);
        }

        c.pending_task_id = tid;
        c.ctx_switch_until_ns = now_ns_ + switch_overhead;
        c.ctx.ctx_switch_cnt++;
        c.ctx.is_idle = 0;
        t.ctx.state = NEURO_TS_RUNNING;
        t.ctx.last_cpu = static_cast<uint16_t>(cpu);
    }

    void finish_ctx_switch(uint32_t cpu) {
        auto& c = cpus_[cpu];
        uint32_t tid = c.pending_task_id;
        c.pending_task_id = kInvalidTaskId;
        c.running_task_id = tid;

        auto& t = tasks_[tid];
        if (t.first_run_ns == UINT64_MAX) {
            t.first_run_ns = now_ns_;
        }
        t.cur_run_start_ns = now_ns_;
        t.last_slice_start_ns = now_ns_;
        // 一旦获得 CPU 执行，重置连续等待起始时间戳与救援标记（防止长任务以 880 优先级霸占后续切片）
        t.ctx.ready_since_ns = now_ns_;
        t.ctx.flags &= ~NEURO_TF_STARVATION_RESCUE;

        c.ctx.curr_pid = tid;
        c.ctx.curr_tier = t.ctx.tier;
        c.ctx.curr_eff_prio = t.ctx.eff_prio;
        c.ctx.last_sched_ns = now_ns_;
        c.last_busy_update_ns = now_ns_;

        // 同步内核态 struct neuro_rescue_watch：记录各层级最近获核服务时间戳，用于区分“队列饿死”与“过载长队” [P0-11/P1-QA-04]
        if (t.ctx.tier == NEURO_TIER_BEST_EFFORT && !(t.ctx.flags & NEURO_TF_BANKRUPT)) {
            last_be_serve_ns_ = now_ns_;
        } else if (t.ctx.tier == NEURO_TIER_AI_PREFILL) {
            uint32_t hllc = (t.ctx.llc_home < NEURO_MAX_LLC_DOMAINS) ? t.ctx.llc_home : 0U;
            last_pf_serve_ns_[hllc] = now_ns_;
        } else if (t.ctx.tier == NEURO_TIER_AI_DECODE) {
            uint32_t hllc = (t.ctx.llc_home < NEURO_MAX_LLC_DOMAINS) ? t.ctx.llc_home : 0U;
            last_dec_serve_ns_[hllc] = now_ns_;
        }

        // 更新每 LLC 并发运行 Prefill 计数
        if (t.ctx.tier == NEURO_TIER_AI_PREFILL) {
            buckets_[cpu_llc(cpu)].active_prefill_cnt++;
        }

        // 阶段联动定向调频 (scx_bpf_cpuperf_set)
        if (sim_cfg_.policy == PolicyType::kNeuroSchedRt &&
            (cfg_.flags & NEURO_CFG_F_ENABLE_CPUPERF) &&
            (t.ctx.tier <= NEURO_TIER_AI_DECODE || (t.ctx.flags & NEURO_TF_PIP_BOOSTED))) {
            c.perf_level_q10 = kDvfsFullQ10;
            c.perf_ramp_start_ns = now_ns_;
        } else if (t.ctx.tier == NEURO_TIER_BEST_EFFORT) {
            c.perf_level_q10 = kDvfsIdleQ10;
            c.perf_ramp_start_ns = now_ns_;
        } else {
            // 常规被动 schedutil 爬坡：记录爬坡起点
            c.perf_ramp_start_ns = now_ns_;
        }
    }

    void preempt_cpu(uint32_t cpu) {
        auto& c = cpus_[cpu];
        if (c.pending_task_id != kInvalidTaskId) {
            uint32_t tid = c.pending_task_id;
            c.pending_task_id = kInvalidTaskId;
            c.ctx.is_idle = 1;
            c.ctx.curr_pid = 0;
            c.ctx.curr_tier = 0xFF;
            enqueue_task(tid, /*is_wakeup=*/false, /*allow_preempt_and_fast=*/false);
            return;
        }
        if (c.running_task_id == kInvalidTaskId) return;
        uint32_t tid = c.running_task_id;
        auto& t = tasks_[tid];
        emit_trace(t.cur_run_start_ns, now_ns_, cpu, tid, t.ctx.tier, "PREEMPT", t.ctx.eff_prio);
        stop_task_on_cpu(cpu, /*runnable=*/true);
        enqueue_task(tid, /*is_wakeup=*/false, /*allow_preempt_and_fast=*/false);
    }

    void stop_task_on_cpu(uint32_t cpu, bool runnable) {
        auto& c = cpus_[cpu];
        uint32_t tid = c.running_task_id;
        if (tid == kInvalidTaskId) return;

        auto& t = tasks_[tid];
        uint32_t llc = cpu_llc(cpu);
        uint64_t delta_ns = (now_ns_ > t.cur_run_start_ns) ? (now_ns_ - t.cur_run_start_ns) : 0ULL;

        c.running_task_id = kInvalidTaskId;
        c.ctx.curr_pid = 0;
        c.ctx.curr_tier = 0xFF;
        c.ctx.curr_eff_prio = 0;
        c.ctx.is_idle = 1;
        c.idle_since_ns = now_ns_;
        c.ctx.domain_run_ns[t.ctx.tier] += delta_ns;
        c.total_busy_ns += delta_ns;

        if (t.ctx.tier == NEURO_TIER_AI_PREFILL && buckets_[llc].active_prefill_cnt > 0) {
            buckets_[llc].active_prefill_cnt--;
        }

        t.ctx.last_run_at_ns = now_ns_;
        if (delta_ns > 0) {
            emit_trace(t.cur_run_start_ns, now_ns_, cpu, tid, t.ctx.tier, "RUN", t.ctx.eff_prio);
        }

        // NeuroSched-RT stopping() 结算：APS 计费（含 Partition Inheritance）+ Bankruptcy + 带宽令牌扣减
        if (sim_cfg_.policy == PolicyType::kNeuroSchedRt) {
            maybe_advance_aps_window();
            if (t.ctx.aps_epoch != aps_.aps_epoch) {
                t.ctx.aps_epoch = aps_.aps_epoch;
                t.ctx.win_runtime_ns = 0ULL;
            }
            t.ctx.win_runtime_ns += delta_ns;

            if (cfg_.flags & NEURO_CFG_F_ENABLE_APS) {
                // Partition Inheritance: PIP 期间记账至等待者所在域！
                uint32_t billed_d = t.ctx.tier;
                if ((t.ctx.flags & NEURO_TF_PIP_BILLING) != 0) {
                    billed_d = (t.ctx.flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT;
                }
                billed_d &= 3U;
                aps_.used_ns[billed_d] += delta_ns;
                if (aps_.used_ns[billed_d] >= cfg_.domain_budget_ns[billed_d]) {
                    aps_.over_budget_mask |= (1U << billed_d);
                }

                // [P0-11] RFC v1.1-frozen 法则 A + 法则 C 分层 Bankruptcy 规则（三轨 1:1 一致）：
                //   - Tier-0/1 高优强占域：拥塞竞争 + 超单任务配额 + 域超支 -> 触发 Critical Bankruptcy 软熔断
                //   - Tier-2 Prefill 计算域：纯批处理无高优竞争时属合法借用，仅靠法则 B 礼让 BE，
                //     仅当存在高优竞争且持续超 2*task_quota_ns[2] 时才触发，彻底杜绝 batch 场景误杀！
                uint32_t self_d = t.ctx.tier;
                bool other_domain_contending = false;
                for (uint32_t od = 0; od < NEURO_MAX_TIERS; ++od) {
                    if (od != self_d && aps_.queued_cnt[od] > 0 && !(aps_.over_budget_mask & (1U << od))) {
                        other_domain_contending = true;
                        break;
                    }
                }
                bool high_tier_contending = (aps_.queued_cnt[NEURO_TIER_RT_CRITICAL] > 0 ||
                                             aps_.queued_cnt[NEURO_TIER_AI_DECODE] > 0);
                bool qualify_bankrupt = (self_d <= NEURO_TIER_AI_DECODE)
                    ? (other_domain_contending && t.ctx.win_runtime_ns > cfg_.task_quota_ns[self_d])
                    : (self_d == NEURO_TIER_AI_PREFILL && other_domain_contending && high_tier_contending &&
                       t.ctx.win_runtime_ns > (cfg_.task_quota_ns[self_d] << 1));

                if (!(t.ctx.flags & NEURO_TF_PIP_BILLING) &&
                    qualify_bankrupt &&
                    (aps_.over_budget_mask & (1U << self_d))) {
                    if (!(t.ctx.flags & NEURO_TF_BANKRUPT)) {
                        gstats_.nr_aps_bankruptcies++;
                    }
                    t.ctx.flags |= (NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT);
                    t.ever_bankrupt = true;
                    t.ctx.debt_ns = std::min(t.ctx.debt_ns + delta_ns, cfg_.max_debt_ns);
                }
            }

            // 扣减 Prefill 带宽令牌桶
            if (t.ctx.tier == NEURO_TIER_AI_PREFILL && (cfg_.flags & NEURO_CFG_F_ENABLE_BW_TB)) {
                neuro_bw_consume_tokens(&buckets_[llc], delta_ns, t.ctx.bw_weight_per_ms);
                int32_t bw_tr = neuro_bw_step_state(&buckets_[llc], &cfg_, now_ns_);
                if (bw_tr == -1) {
                    gstats_.nr_bw_throttles++;
                    emit_trace(now_ns_, now_ns_ + 1000ULL, cpu, tid, t.ctx.tier, "BW_THROTTLE", t.ctx.eff_prio);
                } else if (bw_tr == 1) {
                    on_bw_unthrottle_wake(llc, cpu);
                }
            }
        }

        // [P0-10] 忠实还原 Linux 默认 RT Throttling (sched_rt_runtime_us=950000 / sched_rt_period_us=1000000)
        if (sim_cfg_.policy == PolicyType::kFifo &&
            sim_cfg_.fifo_rt_throttling &&
            t.ctx.tier <= NEURO_TIER_AI_DECODE) {
            if (now_ns_ >= rt_period_start_ns_ + 1000ULL * kMs) {
                rt_period_start_ns_ = now_ns_;
                rt_period_used_ns_ = 0;
            }
            rt_period_used_ns_ += delta_ns;
            uint64_t rt_budget = static_cast<uint64_t>(nr_cpus_) * 950ULL * kMs;
            if (rt_period_used_ns_ >= rt_budget && rt_throttled_until_ns_ <= now_ns_) {
                uint64_t period_end = rt_period_start_ns_ + 1000ULL * kMs;
                rt_throttled_until_ns_ = std::max(now_ns_ + 50ULL * kMs, period_end);
                rt_throttle_events_++;
                emit_trace(now_ns_, rt_throttled_until_ns_, cpu, tid, t.ctx.tier, "RT_THROTTLE", 0);
            }
        }

        // EEVDF 虚拟时间更新
        if (sim_cfg_.policy == PolicyType::kEevdf) {
            int64_t dv = static_cast<int64_t>((delta_ns * 1024ULL) / t.eevdf_weight);
            t.eevdf_vruntime += dv;
            eevdf_update_avg_vruntime(cpu);
            t.eevdf_vlag = cpus_[cpu].eevdf_avg_vruntime - t.eevdf_vruntime;
        }

        // 写回持久线程状态
        if (t.spec.thread_id != 0) {
            auto& st = thread_state_[t.spec.thread_id];
            st.last_cpu = static_cast<uint16_t>(cpu);
            st.last_run_at_ns = now_ns_;
            st.last_mig_ns = t.ctx.last_mig_ns;
            st.win_runtime_ns = t.ctx.win_runtime_ns;
            st.debt_ns = t.ctx.debt_ns;
            st.aps_epoch = t.ctx.aps_epoch;
            st.flags = t.ctx.flags;
        }

        if (!runnable) {
            // quiescent: 睡眠/阻塞或完成时清除 LLC 压力计数
            if (t.ctx.tier == NEURO_TIER_RT_CRITICAL && buckets_[t.ctx.llc_home].active_rt_cnt > 0) {
                buckets_[t.ctx.llc_home].active_rt_cnt--;
            } else if (t.ctx.tier == NEURO_TIER_AI_DECODE && buckets_[t.ctx.llc_home].active_decode_cnt > 0) {
                buckets_[t.ctx.llc_home].active_decode_cnt--;
            }
            if (sim_cfg_.policy == PolicyType::kNeuroSchedRt) {
                int32_t bw_tr = neuro_bw_step_state(&buckets_[t.ctx.llc_home], &cfg_, now_ns_);
                if (bw_tr == 1) on_bw_unthrottle_wake(t.ctx.llc_home, cpu);
            }
        }
    }

    // ---------- 精确微架构有效推进速率 (Q10 定点) ----------
    uint32_t compute_eff_rate_q10(uint32_t cpu) const {
        const auto& c = cpus_[cpu];
        uint32_t tid = c.running_task_id;
        if (tid == kInvalidTaskId) return kDvfsFullQ10;

        const auto& t = tasks_[tid];
        uint32_t llc = cpu_llc(cpu);
        uint32_t beta_all = buckets_[llc].active_prefill_cnt;
        uint32_t beta_other = (t.ctx.tier == NEURO_TIER_AI_PREFILL && beta_all > 0) ? (beta_all - 1U) : beta_all;

        // 1. 共享 LLC / 内存带宽非线性膨胀系数 (Q10, 1024 = 1.0x)
        uint64_t bw_inf_q10 = 1024ULL;
        if (t.ctx.tier == NEURO_TIER_AI_DECODE) {
            uint64_t extra_sq = (beta_all > 1U) ? (123ULL * (beta_all - 1U) * (beta_all - 1U)) : 0ULL;
            bw_inf_q10 = 1024ULL + 358ULL * beta_all + extra_sq;
        } else if (t.ctx.tier == NEURO_TIER_RT_CRITICAL) {
            uint64_t extra_sq = (beta_all > 1U) ? (41ULL * (beta_all - 1U) * (beta_all - 1U)) : 0ULL;
            bw_inf_q10 = 1024ULL + 154ULL * beta_all + extra_sq;
        } else if (t.ctx.tier == NEURO_TIER_AI_PREFILL) {
            bw_inf_q10 = 1024ULL + 82ULL * beta_other;
        } else {
            bw_inf_q10 = 1024ULL + 64ULL * beta_all;
        }

        // 2. SMT 物理核兄弟线程微架构冲突系数 (Q10)
        uint64_t smt_inf_q10 = 1024ULL;
        uint32_t sib = smt_sibling(cpu);
        if (sib != cpu && cpus_[sib].running_task_id != kInvalidTaskId) {
            uint8_t stier = tasks_[cpus_[sib].running_task_id].ctx.tier;
            if (t.ctx.tier <= NEURO_TIER_AI_DECODE && stier >= NEURO_TIER_AI_PREFILL) {
                smt_inf_q10 = 1485ULL; // 1.45x
            } else if (t.ctx.tier <= NEURO_TIER_AI_DECODE && stier <= NEURO_TIER_AI_DECODE) {
                smt_inf_q10 = 1126ULL; // 1.10x
            } else if (t.ctx.tier == NEURO_TIER_AI_PREFILL && stier == NEURO_TIER_AI_PREFILL) {
                smt_inf_q10 = 1229ULL; // 1.20x
            }
        }

        // 3. DVFS 频率档位 (Q10)
        uint64_t perf_q10 = c.perf_level_q10;
        if (perf_q10 < kDvfsFullQ10 && t.ctx.tier != NEURO_TIER_BEST_EFFORT) {
            uint64_t elapsed = (now_ns_ > c.perf_ramp_start_ns) ? (now_ns_ - c.perf_ramp_start_ns) : 0ULL;
            if (elapsed >= kDvfsRampNs) {
                perf_q10 = kDvfsFullQ10;
            } else {
                uint64_t gain = ((kDvfsFullQ10 - perf_q10) * elapsed) / kDvfsRampNs;
                perf_q10 += gain;
            }
        }

        uint64_t denom_q10 = (bw_inf_q10 * smt_inf_q10) >> 10;
        if (denom_q10 < 1024ULL) denom_q10 = 1024ULL;
        uint64_t rate = (perf_q10 << 10) / denom_q10;
        if (rate < 128ULL) rate = 128ULL;
        if (rate > 1024ULL) rate = 1024ULL;
        return static_cast<uint32_t>(rate);
    }

    // 计算当前正在运行的核上最早到达的物理事件时间（完成/加锁/解锁/时间片耗尽）
    uint64_t compute_next_cpu_event_ns(uint32_t cpu) const {
        uint32_t tid = cpus_[cpu].running_task_id;
        if (tid == kInvalidTaskId) return UINT64_MAX;
        const auto& t = tasks_[tid];
        uint32_t rate_q10 = compute_eff_rate_q10(cpu);

        // 下一个工作量里程碑
        uint64_t target_work = t.work_done_ns + t.work_rem_ns;
        if (t.next_lock_op_idx < t.spec.lock_ops.size()) {
            uint64_t acq_w = t.spec.lock_ops[t.next_lock_op_idx].acquire_at_work_ns;
            if (acq_w >= t.work_done_ns && acq_w < target_work) {
                target_work = acq_w;
            }
        }
        for (const auto& hold : t.active_holds) {
            if (hold.release_at_work_ns >= t.work_done_ns && hold.release_at_work_ns < target_work) {
                target_work = hold.release_at_work_ns;
            }
        }

        uint64_t work_delta = (target_work > t.work_done_ns) ? (target_work - t.work_done_ns) : 0ULL;
        uint64_t phys_for_work = (work_delta == 0)
            ? 0ULL
            : (((work_delta << 10) + rate_q10 - 1ULL) / rate_q10);

        uint64_t next_ev = now_ns_ + phys_for_work;

        // 时间片耗尽事件（FIFO 无时间片轮转）
        if (sim_cfg_.policy == PolicyType::kEevdf) {
            uint64_t slice_ev = now_ns_ + t.eevdf_slice_rem_ns;
            next_ev = std::min(next_ev, slice_ev);
        } else if (sim_cfg_.policy == PolicyType::kStaticPrio ||
                   sim_cfg_.policy == PolicyType::kNeuroSchedRt) {
            uint64_t slice_ev = now_ns_ + t.ctx.slice_rem_ns;
            next_ev = std::min(next_ev, slice_ev);
        }
        return next_ev;
    }

    // ---------- 将全部运行核推进物理时间 dt ----------
    void advance_all_cpus(uint64_t dt, uint64_t next_now, uint64_t& completed_cnt) {
        // 先快照每个核本区间的有效推进速率
        std::array<uint32_t, NEURO_MAX_CPUS> rates{};
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (cpus_[c].running_task_id != kInvalidTaskId) {
                rates[c] = compute_eff_rate_q10(c);
            }
        }

        // 先推进工作进度与时间片余额
        std::vector<uint32_t> event_cpus;
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            uint32_t tid = cpus_[c].running_task_id;
            if (tid == kInvalidTaskId) {
                // [P1-04] 贴近真实 Linux schedutil down_rate_limit_us：空闲持续 >= 5ms 才回落至节能档位
                if (cpus_[c].pending_task_id == kInvalidTaskId &&
                    next_now >= cpus_[c].idle_since_ns + kDvfsDownDelayNs) {
                    cpus_[c].perf_level_q10 = kDvfsIdleQ10;
                }
                continue;
            }
            auto& t = tasks_[tid];
            t.exec_physical_ns += dt;

            // 扣减时间片
            if (sim_cfg_.policy == PolicyType::kEevdf) {
                t.eevdf_slice_rem_ns = (t.eevdf_slice_rem_ns > dt) ? (t.eevdf_slice_rem_ns - dt) : 0ULL;
            } else if (sim_cfg_.policy == PolicyType::kStaticPrio ||
                       sim_cfg_.policy == PolicyType::kNeuroSchedRt) {
                t.ctx.slice_rem_ns = (t.ctx.slice_rem_ns > dt) ? (t.ctx.slice_rem_ns - dt) : 0ULL;
            }

            // 推进工作量（精确对齐里程碑防舍入卡滞）
            uint64_t next_milestone = t.work_done_ns + t.work_rem_ns;
            if (t.next_lock_op_idx < t.spec.lock_ops.size()) {
                uint64_t acq_w = t.spec.lock_ops[t.next_lock_op_idx].acquire_at_work_ns;
                if (acq_w >= t.work_done_ns && acq_w < next_milestone) next_milestone = acq_w;
            }
            for (const auto& hold : t.active_holds) {
                if (hold.release_at_work_ns >= t.work_done_ns && hold.release_at_work_ns < next_milestone) {
                    next_milestone = hold.release_at_work_ns;
                }
            }

            uint64_t need_work = (next_milestone > t.work_done_ns) ? (next_milestone - t.work_done_ns) : 0ULL;
            uint64_t phys_for_ms = (need_work == 0)
                ? 0ULL
                : (((need_work << 10) + rates[c] - 1ULL) / rates[c]);

            uint64_t work_adv = 0;
            if (dt >= phys_for_ms) {
                work_adv = need_work;
            } else {
                work_adv = (dt * rates[c]) >> 10;
                if (work_adv > need_work) work_adv = need_work;
            }
            t.work_done_ns += work_adv;
            t.work_rem_ns = (t.work_rem_ns > work_adv) ? (t.work_rem_ns - work_adv) : 0ULL;

            // 判断是否触发里程碑或时间片耗尽
            bool hit_done = (t.work_rem_ns == 0);
            bool hit_unlock = false;
            for (const auto& hold : t.active_holds) {
                if (t.work_done_ns >= hold.release_at_work_ns) { hit_unlock = true; break; }
            }
            bool hit_lock = (t.next_lock_op_idx < t.spec.lock_ops.size() &&
                             t.work_done_ns >= t.spec.lock_ops[t.next_lock_op_idx].acquire_at_work_ns);
            bool hit_slice = ((sim_cfg_.policy == PolicyType::kEevdf && t.eevdf_slice_rem_ns == 0) ||
                              ((sim_cfg_.policy == PolicyType::kStaticPrio ||
                                sim_cfg_.policy == PolicyType::kNeuroSchedRt) &&
                               t.ctx.slice_rem_ns == 0));

            if (hit_done || hit_unlock || hit_lock || hit_slice) {
                event_cpus.push_back(c);
            }
        }

        // 将当前逻辑时钟切换到 next_now：先结算所有已完成任务，再处理锁与时间片事件（杜绝跨核抢占重入漏结算）
        now_ns_ = next_now;
        std::vector<uint32_t> remaining_cpus;
        for (uint32_t c : event_cpus) {
            uint32_t tid = cpus_[c].running_task_id;
            if (tid != kInvalidTaskId && tasks_[tid].work_rem_ns == 0 && !tasks_[tid].completed) {
                handle_cpu_milestone(c, completed_cnt);
            } else {
                remaining_cpus.push_back(c);
            }
        }
        for (uint32_t c : remaining_cpus) {
            handle_cpu_milestone(c, completed_cnt);
        }
    }

    void handle_cpu_milestone(uint32_t cpu, uint64_t& completed_cnt) {
        uint32_t tid = cpus_[cpu].running_task_id;
        if (tid == kInvalidTaskId) return;
        auto& t = tasks_[tid];
        if (t.completed) return;

        // 1. 先处理所有已到期的锁释放（含任务即将结束前的持锁清理）
        bool released_any = false;
        for (size_t i = 0; i < t.active_holds.size(); ) {
            if (t.work_done_ns >= t.active_holds[i].release_at_work_ns || t.work_rem_ns == 0) {
                uint32_t lid = t.active_holds[i].lock_id;
                t.active_holds.erase(t.active_holds.begin() + static_cast<std::ptrdiff_t>(i));
                on_lock_release(tid, lid);
                released_any = true;
            } else {
                ++i;
            }
        }

        // 重入竞态守卫：若 on_lock_release 唤醒高优任务期间已触发跨核/本核抢占将 tid 移出当前核
        if (cpus_[cpu].running_task_id != tid) {
            if (t.work_rem_ns == 0 && !t.completed) {
                if (t.in_dsq) remove_from_current_dsq(tid);
                // 若 tid 被 fast_idle 放到另一核 pending，也一并清理
                for (uint32_t c = 0; c < nr_cpus_; ++c) {
                    if (cpus_[c].pending_task_id == tid) {
                        cpus_[c].pending_task_id = kInvalidTaskId;
                        cpus_[c].ctx.is_idle = 1;
                    } else if (cpus_[c].running_task_id == tid) {
                        stop_task_on_cpu(c, /*runnable=*/false);
                    }
                }
                if (t.ctx.tier == NEURO_TIER_RT_CRITICAL && buckets_[t.ctx.llc_home].active_rt_cnt > 0)
                    buckets_[t.ctx.llc_home].active_rt_cnt--;
                else if (t.ctx.tier == NEURO_TIER_AI_DECODE && buckets_[t.ctx.llc_home].active_decode_cnt > 0)
                    buckets_[t.ctx.llc_home].active_decode_cnt--;
                t.finish_ns = now_ns_;
                t.completed = true;
                t.ctx.state = NEURO_TS_EXITED;
                completed_cnt++;
                try_dispatch_all_idle();
            }
            return;
        }

        // 2. 若任务已完成全部工作量
        if (t.work_rem_ns == 0) {
            stop_task_on_cpu(cpu, /*runnable=*/false);
            t.finish_ns = now_ns_;
            t.completed = true;
            t.ctx.state = NEURO_TS_EXITED;
            completed_cnt++;
            dispatch_cpu(cpu);
            return;
        }

        // 3. 若触发新的锁获取
        while (t.next_lock_op_idx < t.spec.lock_ops.size() &&
               t.work_done_ns >= t.spec.lock_ops[t.next_lock_op_idx].acquire_at_work_ns) {
            const auto& op = t.spec.lock_ops[t.next_lock_op_idx];
            if (try_lock_acquire(cpu, tid, op)) {
                t.next_lock_op_idx++;
            } else {
                // 阻塞于锁上，已让出 CPU，直接返回
                return;
            }
        }

        // 4. 若因解锁导致 PIP 优先级回落且有更高优任务就绪，主动让出
        if (released_any && sim_cfg_.policy == PolicyType::kNeuroSchedRt) {
            if (!dsq_rt_overflow_.empty() ||
                (!dsq_decode_[cpu_llc(cpu)].empty() && t.ctx.eff_prio < cfg_.base_prio[NEURO_TIER_AI_DECODE])) {
                stop_task_on_cpu(cpu, /*runnable=*/true);
                enqueue_task(tid, /*is_wakeup=*/false, /*allow_preempt_and_fast=*/false);
                dispatch_cpu(cpu);
                return;
            }
        }

        // 5. 若时间片耗尽
        bool slice_expired = ((sim_cfg_.policy == PolicyType::kEevdf && t.eevdf_slice_rem_ns == 0) ||
                              ((sim_cfg_.policy == PolicyType::kStaticPrio ||
                                sim_cfg_.policy == PolicyType::kNeuroSchedRt) &&
                               t.ctx.slice_rem_ns == 0));
        if (slice_expired) {
            stop_task_on_cpu(cpu, /*runnable=*/true);
            enqueue_task(tid, /*is_wakeup=*/false, /*allow_preempt_and_fast=*/false);
            dispatch_cpu(cpu);
        }
    }

    // ---------- 共享锁获取 / Bounded-Chain PIP / 嵌套解锁 (RFC-001 §4.3) ----------
    void add_held_lock(neuro_task_ctx& ctx, uint32_t lock_id) {
        for (uint32_t i = 0; i < NEURO_MAX_HELD_LOCKS; ++i) {
            if (ctx.held_locks[i] == 0U) {
                ctx.held_locks[i] = lock_id;
                ctx.held_lock_cnt++;
                return;
            }
        }
    }

    bool try_lock_acquire(uint32_t cpu, uint32_t tid, const LockOpSpec& op) {
        uint32_t lid = op.lock_id;
        if (lid == 0 || lid >= locks_.size()) return true;

        auto& lk = locks_[lid];
        auto& t = tasks_[tid];

        if (lk.ctx.owner_pid == 0) {
            lk.ctx.owner_pid = tid;
            lk.ctx.acquire_ts_ns = now_ns_;
            add_held_lock(t.ctx, lid);
            t.active_holds.push_back({lid, t.work_done_ns + op.hold_work_ns});
            return true;
        }

        // 锁被占用：进入阻塞态
        stop_task_on_cpu(cpu, /*runnable=*/false);
        t.ctx.state = NEURO_TS_BLOCKED_LOCK;
        t.ctx.blocked_on_lock_id = lid;
        t.lock_blocked_since_ns = now_ns_;
        lk.ctx.total_contend_cnt++;
        lk.ctx.waiter_cnt++;
        lk.waiters.push_back(tid);

        // 仅当 NeuroSched-RT 且启用 NEURO_CFG_F_ENABLE_PIP 时执行 Bounded-Chain PIP
        if (sim_cfg_.policy == PolicyType::kNeuroSchedRt &&
            (cfg_.flags & NEURO_CFG_F_ENABLE_PIP)) {
            run_bounded_pip_boost(tid, lid);
        }

        dispatch_cpu(cpu);
        return false;
    }

    void run_bounded_pip_boost(uint32_t waiter_tid, uint32_t target_lock_id) {
        auto& waiter = tasks_[waiter_tid];
        uint32_t cur_lock_id = target_lock_id;
        uint16_t boost_prio = waiter.ctx.eff_prio;
        uint32_t visited[NEURO_PIP_MAX_DEPTH] = {0};

        for (uint32_t depth = 0; depth < NEURO_PIP_MAX_DEPTH; ++depth) {
            if (cur_lock_id == 0 || cur_lock_id >= locks_.size()) break;
            auto& lctx = locks_[cur_lock_id].ctx;

            if (boost_prio > lctx.inherited_prio) {
                lctx.inherited_prio = boost_prio;
                lctx.top_waiter_pid = waiter_tid;
                neuro_lock_set_inherited_tier(&lctx, waiter.ctx.tier);
            }
            if (static_cast<uint8_t>(depth + 1U) > lctx.max_chain_depth_seen) {
                lctx.max_chain_depth_seen = static_cast<uint8_t>(depth + 1U);
            }
            if (depth + 1U > pip_max_depth_seen_) {
                pip_max_depth_seen_ = depth + 1U;
            }

            uint32_t owner_pid = lctx.owner_pid;
            if (owner_pid == 0 || owner_pid >= tasks_.size()) break;

            // O(D_max^2) 栈上环路死锁检测
            if (owner_pid == waiter_tid) {
                lctx.flags |= NEURO_LF_DEADLOCK_DETECTED;
                gstats_.nr_pip_deadlocks++;
                return;
            }
            for (uint32_t j = 0; j < depth; ++j) {
                if (visited[j] == owner_pid) {
                    lctx.flags |= NEURO_LF_DEADLOCK_DETECTED;
                    gstats_.nr_pip_deadlocks++;
                    return;
                }
            }
            visited[depth] = owner_pid;

            auto& owner = tasks_[owner_pid];
            if (boost_prio > owner.ctx.pip_prio) {
                owner.ctx.pip_prio = boost_prio;
                // QNX Partition Inheritance: 代理计费归属至高优等待者所在域
                owner.ctx.flags = (owner.ctx.flags & ~NEURO_TF_PIP_TIER_MASK) |
                                  ((static_cast<uint32_t>(waiter.ctx.tier & 3U)) << NEURO_TF_PIP_TIER_SHIFT) |
                                  NEURO_TF_PIP_BILLING |
                                  NEURO_TF_PIP_BOOSTED;
                owner.ever_pip_boosted = true;
                lctx.pip_boost_cnt++;
                gstats_.nr_pip_boosts++;

                neuro_calc_eff_prio_ex(&owner.ctx, &cfg_, now_ns_, 0U);
                owner.ctx.vtime_key = neuro_encode_vtime_key(owner.ctx.eff_prio, owner.ctx.ready_since_ns);

                emit_trace(now_ns_, now_ns_ + 1000ULL,
                           (owner.ctx.last_cpu < nr_cpus_) ? owner.ctx.last_cpu : 0U,
                           owner_pid, owner.ctx.tier, "PIP_BOOST", owner.ctx.eff_prio);

                // 若 owner 当前处于排队态，立即提权重入高优 DSQ 并发送抢占 IPI 加速释放锁！
                if (owner.ctx.state == NEURO_TS_QUEUED && owner.in_dsq) {
                    remove_from_current_dsq(owner_pid);
                    uint64_t new_dsq = (owner.ctx.eff_prio >= cfg_.base_prio[NEURO_TIER_RT_CRITICAL])
                        ? NEURO_DSQ_RT_OVERFLOW
                        : NEURO_DSQ_DECODE_SHARED(owner.ctx.llc_home);
                    push_neuro_dsq(new_dsq, owner_pid);

                    uint32_t victim = find_preempt_victim_cpu(owner.ctx.eff_prio, owner.ctx.llc_home, NEURO_TIER_RT_CRITICAL);
                    if (victim < nr_cpus_) {
                        if (is_cpu_truly_idle(victim)) {
                            dispatch_cpu(victim);
                        } else {
                            gstats_.nr_preempt_kicks++;
                            cpus_[victim].ctx.preempt_kick_cnt++;
                            preempt_cpu(victim);
                            dispatch_cpu(victim);
                        }
                    }
                }
            }

            if (owner.ctx.blocked_on_lock_id == 0U) return;
            cur_lock_id = owner.ctx.blocked_on_lock_id;
        }

        // 达到深度硬上限 D_max = 8，安全截断计数
        locks_[target_lock_id].ctx.flags |= NEURO_LF_DEPTH_CAPPED;
        gstats_.nr_pip_depth_capped++;
    }

    void on_lock_release(uint32_t owner_tid, uint32_t lock_id) {
        if (lock_id == 0 || lock_id >= locks_.size()) return;
        auto& lk = locks_[lock_id];
        auto& owner = tasks_[owner_tid];

        if (now_ns_ > lk.ctx.acquire_ts_ns) {
            uint64_t held = now_ns_ - lk.ctx.acquire_ts_ns;
            if (held > lk.ctx.max_hold_ns) lk.ctx.max_hold_ns = held;
        }

        // 1. 扫描定长 held_locks[8]，精确恢复嵌套持有剩余锁的最高 pip_prio 与 Partition Inheritance 计费域 [P0-06]
        uint16_t new_pip = 0;
        uint8_t best_pip_tier = NEURO_TIER_BEST_EFFORT;
        bool has_best_tier = false;
        uint8_t new_cnt = 0;
        for (uint32_t i = 0; i < NEURO_MAX_HELD_LOCKS; ++i) {
            uint32_t lid = owner.ctx.held_locks[i];
            if (lid == 0U) continue;
            if (lid == lock_id) {
                owner.ctx.held_locks[i] = 0U;
                continue;
            }
            new_cnt++;
            if (lid < locks_.size() && locks_[lid].ctx.inherited_prio > new_pip) {
                new_pip = locks_[lid].ctx.inherited_prio;
                if (locks_[lid].ctx.flags & NEURO_LF_INHERITED_VALID) {
                    best_pip_tier = neuro_lock_get_inherited_tier(&locks_[lid].ctx);
                    has_best_tier = true;
                }
            }
        }
        owner.ctx.held_lock_cnt = new_cnt;
        owner.ctx.pip_prio = new_pip;
        if (new_pip == 0U) {
            owner.ctx.flags &= ~(NEURO_TF_PIP_BOOSTED | NEURO_TF_PIP_BILLING | NEURO_TF_PIP_TIER_MASK);
        } else if (has_best_tier) {
            owner.ctx.flags = (owner.ctx.flags & ~NEURO_TF_PIP_TIER_MASK) |
                              ((static_cast<uint32_t>(best_pip_tier & 3U)) << NEURO_TF_PIP_TIER_SHIFT) |
                              NEURO_TF_PIP_BILLING |
                              NEURO_TF_PIP_BOOSTED;
        }
        if (sim_cfg_.policy == PolicyType::kNeuroSchedRt) {
            neuro_calc_eff_prio_ex(&owner.ctx, &cfg_, now_ns_, 0U);
        }

        // 2. 将锁移交给等待队列中的下一个最高优等待者并唤醒
        lk.ctx.owner_pid = 0;
        if (lk.waiters.empty()) {
            lk.ctx.inherited_prio = 0;
            lk.ctx.top_waiter_pid = 0;
            neuro_lock_clear_inherited_tier(&lk.ctx);
            return;
        }

        size_t best_idx = 0;
        if (sim_cfg_.policy == PolicyType::kNeuroSchedRt || sim_cfg_.policy == PolicyType::kStaticPrio) {
            uint16_t best_p = tasks_[lk.waiters[0]].ctx.eff_prio;
            for (size_t i = 1; i < lk.waiters.size(); ++i) {
                uint16_t p = tasks_[lk.waiters[i]].ctx.eff_prio;
                if (p > best_p) { best_p = p; best_idx = i; }
            }
        }
        uint32_t next_owner_tid = lk.waiters[best_idx];
        lk.waiters.erase(lk.waiters.begin() + static_cast<std::ptrdiff_t>(best_idx));
        if (lk.ctx.waiter_cnt > 0) lk.ctx.waiter_cnt--;

        // 重算该锁剩余等待者的 inherited_prio 与最高等待者计费域 [P0-06]
        uint16_t rem_prio = 0;
        uint32_t rem_top = 0;
        uint8_t rem_top_tier = NEURO_TIER_BEST_EFFORT;
        bool has_rem_tier = false;
        for (uint32_t wtid : lk.waiters) {
            if (tasks_[wtid].ctx.eff_prio > rem_prio) {
                rem_prio = tasks_[wtid].ctx.eff_prio;
                rem_top = wtid;
                rem_top_tier = tasks_[wtid].ctx.tier & 3U;
                has_rem_tier = true;
            }
        }
        lk.ctx.inherited_prio = rem_prio;
        lk.ctx.top_waiter_pid = rem_top;
        if (has_rem_tier) neuro_lock_set_inherited_tier(&lk.ctx, rem_top_tier);
        else neuro_lock_clear_inherited_tier(&lk.ctx);

        // 将锁直接授予唤醒者并使其就绪入队
        auto& next_t = tasks_[next_owner_tid];
        if (now_ns_ > next_t.lock_blocked_since_ns) {
            uint64_t lw = now_ns_ - next_t.lock_blocked_since_ns;
            next_t.lock_wait_total_ns += lw;
            lk.ctx.total_wait_ns += lw;
        }
        next_t.ctx.blocked_on_lock_id = 0;
        lk.ctx.owner_pid = next_owner_tid;
        lk.ctx.acquire_ts_ns = now_ns_;
        add_held_lock(next_t.ctx, lock_id);
        if (next_t.next_lock_op_idx < next_t.spec.lock_ops.size()) {
            const auto& op = next_t.spec.lock_ops[next_t.next_lock_op_idx];
            next_t.active_holds.push_back({lock_id, next_t.work_done_ns + op.hold_work_ns});
            next_t.next_lock_op_idx++;
        }

        // [P0-06] 若该锁仍有更高优剩余等待者，同步赋予新 owner 对应 PIP 与 Partition Inheritance 计费域！
        if (sim_cfg_.policy == PolicyType::kNeuroSchedRt &&
            (cfg_.flags & NEURO_CFG_F_ENABLE_PIP) &&
            rem_prio > next_t.ctx.pip_prio) {
            next_t.ctx.pip_prio = rem_prio;
            if (has_rem_tier) {
                next_t.ctx.flags = (next_t.ctx.flags & ~NEURO_TF_PIP_TIER_MASK) |
                                   ((static_cast<uint32_t>(rem_top_tier & 3U)) << NEURO_TF_PIP_TIER_SHIFT) |
                                   NEURO_TF_PIP_BILLING |
                                   NEURO_TF_PIP_BOOSTED;
            } else {
                next_t.ctx.flags |= NEURO_TF_PIP_BOOSTED;
            }
            next_t.ever_pip_boosted = true;
        }

        // 恢复 LLC 活跃计数（唤醒重新入队）
        if (next_t.ctx.tier == NEURO_TIER_RT_CRITICAL) {
            buckets_[next_t.ctx.llc_home].active_rt_cnt++;
        } else if (next_t.ctx.tier == NEURO_TIER_AI_DECODE) {
            buckets_[next_t.ctx.llc_home].active_decode_cnt++;
        }
        next_t.ctx.ready_since_ns = now_ns_;
        enqueue_task(next_owner_tid, /*is_wakeup=*/true);
    }

    // ---------- 1ms 周期性 tick 巡检 (APS / BW / 防饥饿逃逸 / Prefill 提前让出) ----------
    void on_periodic_tick() {
        if (sim_cfg_.policy != PolicyType::kNeuroSchedRt) return;
        maybe_advance_aps_window();

        // 1. 刷新所有 LLC 带宽令牌桶并检测运行中的 Prefill 是否应提前让出
        for (uint32_t l = 0; l < nr_llcs_; ++l) {
            int32_t bw_tr = neuro_bw_step_state(&buckets_[l], &cfg_, now_ns_);
            if (bw_tr == 1) {
                on_bw_unthrottle_wake(l);
            } else if (bw_tr == -1) {
                gstats_.nr_bw_throttles++;
                emit_trace(now_ns_, now_ns_ + 1000ULL, l * (nr_cpus_ / nr_llcs_),
                           0, NEURO_TIER_AI_PREFILL, "BW_THROTTLE", 0);
            }
        }

        // 2. 巡检运行中核上的长 Prefill：若带宽进入 THROTTLED 且并发超上限，清零剩余 slice 提前让出
        if (cfg_.flags & NEURO_CFG_F_ENABLE_BW_TB) {
            for (uint32_t c = 0; c < nr_cpus_; ++c) {
                uint32_t rtid = cpus_[c].running_task_id;
                if (rtid == kInvalidTaskId) continue;
                auto& rt = tasks_[rtid];
                uint32_t llc = cpu_llc(c);
                if (rt.ctx.tier == NEURO_TIER_AI_PREFILL &&
                    !(rt.ctx.flags & (NEURO_TF_PIP_BOOSTED | NEURO_TF_STARVATION_RESCUE)) &&
                    buckets_[llc].bw_state == NEURO_BW_THROTTLED &&
                    neuro_bw_pressure_load(&buckets_[llc]) > 0U &&
                    buckets_[llc].active_prefill_cnt > buckets_[llc].max_throttled_conc) {
                    preempt_cpu(c);
                    dispatch_cpu(c);
                }
            }
        }

        // 3. [P0-11 / P1-QA-04] RFC v1.1-frozen 节制防饥饿救援（与内核态 rescue_watch 1:1 同构，根治救援与迁移风暴！）
        if (cfg_.flags & NEURO_CFG_F_ENABLE_AGING_RESCUE) {
            const size_t max_rescue_inflight = std::max<size_t>(1, nr_cpus_ / 4);
            size_t active_rescue_running = 0;
            for (uint32_t c = 0; c < nr_cpus_; ++c) {
                uint32_t rtid = cpus_[c].running_task_id;
                if (rtid != kInvalidTaskId && tasks_[rtid].ever_rescued &&
                    now_ns_ < tasks_[rtid].cur_run_start_ns + cfg_.rescue_slice_ns) {
                    active_rescue_running++;
                }
            }

            auto scan_and_rescue = [&](std::vector<uint32_t>& q, bool is_throttled_prefill,
                                       uint8_t expect_tier, uint32_t llc_idx) {
                if (q.empty()) return;
                if (dsq_rescue_.size() + active_rescue_running >= max_rescue_inflight) return;

                // 队列级饥饿门控（与内核态 watch->last_be_serve_ns / last_pf_serve_ns[llc] 1:1 对齐）：
                // 若该 LLC 的 Prefill/Decode 正在正常持续推进（仅排队深度大而非饿死），绝不把队尾长任务切碎抢核！
                if (expect_tier == NEURO_TIER_AI_PREFILL) {
                    uint64_t pf_idle = (now_ns_ > last_pf_serve_ns_[llc_idx]) ? (now_ns_ - last_pf_serve_ns_[llc_idx]) : 0ULL;
                    uint64_t need_idle = is_throttled_prefill ? (cfg_.starve_thresh_ns[NEURO_TIER_AI_PREFILL] * 2ULL)
                                                              : cfg_.starve_thresh_ns[NEURO_TIER_AI_PREFILL];
                    if (pf_idle < need_idle) return;
                } else if (expect_tier == NEURO_TIER_AI_DECODE) {
                    uint64_t dec_idle = (now_ns_ > last_dec_serve_ns_[llc_idx]) ? (now_ns_ - last_dec_serve_ns_[llc_idx]) : 0ULL;
                    if (dec_idle < cfg_.starve_thresh_ns[NEURO_TIER_AI_DECODE]) return;
                }

                std::vector<uint32_t> to_rescue;
                for (uint32_t tid : q) {
                    if (dsq_rescue_.size() + active_rescue_running + to_rescue.size() >= max_rescue_inflight) break;
                    auto& t = tasks_[tid];
                    uint8_t d = t.ctx.tier;
                    // [P0-11 / P1-QA-04] 三重反流氓 Rescue 门控（纯依赖调度器可观测状态，不读任何 is_rogue 标签）：
                    //   1) 已域级超支的域严禁用 DSQ_RESCUE 反抢守规域 CPU；
                    //   2) 任务自身已破产/受罚/背负债务禁止进 Rescue；
                    //   3) 所属持久线程实时状态已破产/受罚/背负债务（同步内核单一 task_struct）禁止进 Rescue！
                    if ((cfg_.flags & NEURO_CFG_F_ENABLE_APS) && (aps_.over_budget_mask & (1U << d))) {
                        continue;
                    }
                    if (t.ever_bankrupt || (t.ctx.flags & (NEURO_TF_BANKRUPT | NEURO_TF_APS_PENALIZED)) ||
                        t.ctx.debt_ns > 0ULL) {
                        continue;
                    }
                    if (t.spec.thread_id != 0) {
                        auto it = thread_state_.find(t.spec.thread_id);
                        if (it != thread_state_.end()) {
                            const auto& st = it->second;
                            if ((st.flags & (NEURO_TF_BANKRUPT | NEURO_TF_APS_PENALIZED)) || st.debt_ns > 0ULL) {
                                continue;
                            }
                        }
                    }
                    uint64_t thresh = is_throttled_prefill ? (cfg_.starve_thresh_ns[d] * 2ULL) : cfg_.starve_thresh_ns[d];
                    if (d >= NEURO_TIER_AI_DECODE &&
                        now_ns_ >= t.ctx.ready_since_ns + thresh) {
                        to_rescue.push_back(tid);
                        if (expect_tier != NEURO_TIER_BEST_EFFORT) break; // 非 BE 每次每 LLC 最多救 1 个打破饥饿
                    }
                }
                for (uint32_t tid : to_rescue) {
                    auto& t = tasks_[tid];
                    remove_from_current_dsq(tid);
                    t.ctx.flags |= NEURO_TF_STARVATION_RESCUE;
                    t.ctx.eff_prio = std::max<uint16_t>(t.ctx.eff_prio, cfg_.rescue_prio);
                    t.ctx.vtime_key = neuro_encode_vtime_key(t.ctx.eff_prio, t.ctx.ready_since_ns);
                    t.ctx.slice_rem_ns = cfg_.rescue_slice_ns;
                    t.ever_rescued = true;
                    push_neuro_dsq(NEURO_DSQ_RESCUE, tid);

                    // 刷新对应看门狗时间戳防止相邻 tick 重复灌入救援队列
                    if (expect_tier == NEURO_TIER_BEST_EFFORT) last_be_serve_ns_ = now_ns_;
                    else if (expect_tier == NEURO_TIER_AI_PREFILL) last_pf_serve_ns_[llc_idx] = now_ns_;
                    else if (expect_tier == NEURO_TIER_AI_DECODE) last_dec_serve_ns_[llc_idx] = now_ns_;

                    // [P0-11/P1-QA-04] 温和选核：有空闲核直接唤醒；仅对守规 BE 允许踢掉运行破产流氓的核，
                    // 对其他场景安静等待自然切片在 P2 消费，彻底根治暴力互踢迁移风暴！
                    uint32_t victim = nr_cpus_;
                    if (t.ctx.last_cpu < nr_cpus_ && is_cpu_truly_idle(t.ctx.last_cpu)) {
                        victim = t.ctx.last_cpu;
                    } else {
                        for (uint32_t c = 0; c < nr_cpus_; ++c) {
                            if (cpu_llc(c) == t.ctx.llc_home && is_cpu_truly_idle(c)) { victim = c; break; }
                        }
                    }
                    if (victim == nr_cpus_ && expect_tier == NEURO_TIER_BEST_EFFORT) {
                        for (uint32_t c = 0; c < nr_cpus_; ++c) {
                            uint32_t rtid = cpus_[c].running_task_id;
                            if (rtid == kInvalidTaskId) continue;
                            const auto& rt = tasks_[rtid];
                            if ((rt.ctx.flags & NEURO_TF_BANKRUPT) &&
                                now_ns_ >= rt.cur_run_start_ns + cfg_.min_granularity_ns) {
                                victim = c;
                                break;
                            }
                        }
                    }
                    if (victim < nr_cpus_) {
                        if (is_cpu_truly_idle(victim)) dispatch_cpu(victim);
                        else { preempt_cpu(victim); dispatch_cpu(victim); }
                        active_rescue_running++;
                    }
                }
            };
            scan_and_rescue(dsq_be_fallback_, false, NEURO_TIER_BEST_EFFORT, 0U);
            for (uint32_t l = 0; l < nr_llcs_; ++l) {
                scan_and_rescue(dsq_decode_[l], false, NEURO_TIER_AI_DECODE, l);
            }
            for (uint32_t l = 0; l < nr_llcs_; ++l) {
                scan_and_rescue(dsq_prefill_norm_[l], false, NEURO_TIER_AI_PREFILL, l);
                scan_and_rescue(dsq_prefill_throt_[l], true, NEURO_TIER_AI_PREFILL, l);
            }
        }
    }

    // ---------- 汇总全部指标 ----------
    SimResult build_result(double wall_ms) {
        // 结算仍在运行中的任务的已运行时间（若有未完成任务）
        for (uint32_t c = 0; c < nr_cpus_; ++c) {
            if (cpus_[c].running_task_id != kInvalidTaskId) {
                uint32_t tid = cpus_[c].running_task_id;
                uint64_t dt = (now_ns_ > tasks_[tid].cur_run_start_ns) ? (now_ns_ - tasks_[tid].cur_run_start_ns) : 0ULL;
                cpus_[c].total_busy_ns += dt;
            }
        }

        SimResult res;
        res.config = sim_cfg_;
        res.config.duration_ms = bundle_.default_duration_ms;
        res.simulated_end_ns = now_ns_;
        res.wall_time_ms = wall_ms;

        std::array<std::vector<double>, NEURO_MAX_TIERS> q_waits;
        std::array<std::vector<double>, NEURO_MAX_TIERS> resps;
        std::array<std::vector<double>, NEURO_MAX_TIERS> l_waits;
        std::array<double, NEURO_MAX_TIERS> sla_sum{};

        uint64_t decode_tokens = 0;
        uint64_t prefill_tokens = 0;
        uint64_t total_sla_checked = 0;
        uint64_t total_sla_viol = 0;
        double max_wait_ms = 0.0;

        for (uint32_t d = 0; d < NEURO_MAX_TIERS; ++d) {
            res.tiers[d].tier_id = d;
            res.tiers[d].tier_name = tier_name_str(static_cast<uint8_t>(d));
        }

        res.tasks.reserve(tasks_.size() - 1);
        for (size_t i = 1; i < tasks_.size(); ++i) {
            const auto& t = tasks_[i];
            uint32_t d = t.ctx.tier & 3U;
            auto& tr = res.tiers[d];
            tr.count_generated++;
            sla_sum[d] += static_cast<double>(t.spec.sla_deadline_ns) / 1e6;
            res.total_tasks_generated++;

            if (t.completed) {
                tr.count_completed++;
                res.total_tasks_completed++;
                double qw_ms = static_cast<double>(t.queue_wait_total_ns) / 1e6;
                double rp_ms = static_cast<double>(t.finish_ns - t.spec.arrival_ns) / 1e6;
                double lw_ms = static_cast<double>(t.lock_wait_total_ns) / 1e6;
                q_waits[d].push_back(qw_ms);
                resps[d].push_back(rp_ms);
                l_waits[d].push_back(lw_ms);
                if (qw_ms > max_wait_ms) max_wait_ms = qw_ms;

                if (!t.spec.is_rogue) {
                    total_sla_checked++;
                    if ((t.finish_ns - t.spec.arrival_ns) > t.spec.sla_deadline_ns) {
                        tr.sla_violations++;
                        total_sla_viol++;
                    }
                }
                if (d == NEURO_TIER_AI_DECODE) decode_tokens += t.spec.token_count;
                if (d == NEURO_TIER_AI_PREFILL) prefill_tokens += t.spec.token_count;
            } else {
                tr.unfinished++;
                res.unfinished_starved_tasks++;
                double starve_ms = (now_ns_ > t.spec.arrival_ns)
                    ? static_cast<double>(now_ns_ - t.spec.arrival_ns) / 1e6
                    : 0.0;
                q_waits[d].push_back(starve_ms);
                resps[d].push_back(starve_ms);
                if (starve_ms > max_wait_ms) max_wait_ms = starve_ms;
                if (!t.spec.is_rogue) {
                    total_sla_checked++;
                    tr.sla_violations++;
                    total_sla_viol++;
                }
            }
            res.tasks.push_back(t);
        }

        for (uint32_t d = 0; d < NEURO_MAX_TIERS; ++d) {
            auto& tr = res.tiers[d];
            if (tr.count_generated > 0) {
                tr.sla_threshold_ms = sla_sum[d] / static_cast<double>(tr.count_generated);
                // 分母用非 rogue 任务数或总生成数
                uint64_t denom = 0;
                for (size_t i = 1; i < tasks_.size(); ++i) {
                    if ((tasks_[i].ctx.tier & 3U) == d && !tasks_[i].spec.is_rogue) denom++;
                }
                if (denom == 0) denom = tr.count_generated;
                tr.sla_violation_rate_pct = 100.0 * static_cast<double>(tr.sla_violations) / static_cast<double>(denom);
            }
            tr.queue_wait = compute_latency_stats(q_waits[d]);
            tr.response = compute_latency_stats(resps[d]);
            tr.lock_wait = compute_latency_stats(l_waits[d]);
        }

        double sim_sec = (now_ns_ > 0) ? (static_cast<double>(now_ns_) / 1e9) : 1.0;
        res.throughput_tasks_per_sec = static_cast<double>(res.total_tasks_completed) / sim_sec;
        res.decode_tokens_per_sec = static_cast<double>(decode_tokens) / sim_sec;
        res.prefill_tokens_per_sec = static_cast<double>(prefill_tokens) / sim_sec;

        uint64_t sum_busy = 0;
        uint64_t sum_ctx = 0;
        for (const auto& c : cpus_) {
            sum_busy += c.total_busy_ns;
            sum_ctx += c.ctx.ctx_switch_cnt;
        }
        double total_cap = static_cast<double>(nr_cpus_) * static_cast<double>(now_ns_);
        res.cpu_utilization_pct = (total_cap > 0.0) ? std::min(100.0, 100.0 * static_cast<double>(sum_busy) / total_cap) : 0.0;
        res.overall_sla_violation_rate_pct = (total_sla_checked > 0)
            ? (100.0 * static_cast<double>(total_sla_viol) / static_cast<double>(total_sla_checked))
            : 0.0;
        res.max_wait_ms = max_wait_ms;

        res.total_migrations = gstats_.nr_mig_total;
        res.migration_rate_per_task = (res.total_tasks_generated > 0)
            ? (static_cast<double>(res.total_migrations) / static_cast<double>(res.total_tasks_generated))
            : 0.0;
        res.mig_blocked_cooldown = gstats_.nr_mig_blocked_cooldown;
        res.ctx_switches = sum_ctx;

        res.pip_boosts = gstats_.nr_pip_boosts;
        res.pip_max_chain_depth = pip_max_depth_seen_;
        res.pip_depth_capped = gstats_.nr_pip_depth_capped;
        res.deadlocks_detected = gstats_.nr_pip_deadlocks;

        uint64_t sum_throt_ns = 0;
        for (const auto& b : buckets_) {
            sum_throt_ns += b.throttle_duration_ns;
            if (b.bw_state == NEURO_BW_THROTTLED && now_ns_ > b.last_throttle_ts_ns) {
                sum_throt_ns += (now_ns_ - b.last_throttle_ts_ns);
            }
        }
        res.bw_throttle_enters = gstats_.nr_bw_throttles;
        res.bw_throttle_duration_ms = static_cast<double>(sum_throt_ns) / 1e6;
        res.bw_unthrottle_kicks = gstats_.nr_bw_unthrottle_kicks;

        res.starvation_rescues = gstats_.nr_starvation_rescues;
        res.aps_bankruptcies = gstats_.nr_aps_bankruptcies;
        res.smt_isolated_picks = gstats_.nr_smt_isolated_picks;
        res.preempt_kicks = gstats_.nr_preempt_kicks;
        res.steal_successes = gstats_.nr_steal_success;
        res.rt_throttle_events = rt_throttle_events_;

        res.sched_decisions_total = gstats_.nr_dispatches;
        if (!sched_overhead_samples_.empty()) {
            auto oh = compute_latency_stats(sched_overhead_samples_);
            res.sched_overhead_avg_ns = oh.avg_ms; // 样本单位本来就是 ns
            res.sched_overhead_p99_ns = oh.p99_ms;
        }
        res.traces = std::move(traces_);
        return res;
    }

private:
    SimConfig sim_cfg_;
    neuro_sched_cfg cfg_;
    const WorkloadBundle& bundle_;
    uint32_t nr_cpus_ = 8;
    uint32_t nr_llcs_ = 2;
    uint64_t now_ns_ = 0;

    std::vector<SimCpuRuntime> cpus_;
    std::vector<neuro_bw_bucket> buckets_;
    std::vector<SimLockRuntime> locks_;
    std::vector<SimTaskRuntime> tasks_;
    std::unordered_map<uint32_t, ThreadPersistState> thread_state_;

    neuro_aps_domain_state aps_{};
    neuro_global_stats gstats_{};
    // 与内核态 struct neuro_rescue_watch 1:1 对应的队列级最近获核服务时间戳 [P0-11/P1-QA-04]
    uint64_t last_be_serve_ns_ = 0;
    std::array<uint64_t, NEURO_MAX_LLC_DOMAINS> last_pf_serve_ns_{};
    std::array<uint64_t, NEURO_MAX_LLC_DOMAINS> last_dec_serve_ns_{};

    // FIFO 队列
    std::array<std::vector<uint32_t>, NEURO_MAX_TIERS> fifo_queues_;
    uint64_t rt_period_start_ns_ = 0;
    uint64_t rt_period_used_ns_ = 0;
    uint64_t rt_throttled_until_ns_ = 0;
    uint64_t rt_throttle_events_ = 0;

    // Static Prio 全局队列
    std::vector<uint32_t> static_global_dsq_;

    // NeuroSched-RT 分级自定义 DSQ
    std::vector<uint32_t> dsq_rt_overflow_;
    std::vector<uint32_t> dsq_rescue_;
    std::vector<std::vector<uint32_t>> dsq_decode_;
    std::vector<std::vector<uint32_t>> dsq_prefill_norm_;
    std::vector<std::vector<uint32_t>> dsq_prefill_throt_;
    std::vector<uint32_t> dsq_be_fallback_;

    uint32_t pip_max_depth_seen_ = 0;
    uint32_t rr_cpu_cursor_ = 0;
    std::vector<double> sched_overhead_samples_;
    std::vector<TraceRecord> traces_;
};

} // namespace

// ============================================================================
// SchedulerEngine 公开接口实现
// ============================================================================

SchedulerEngine::SchedulerEngine(const SimConfig& cfg) : sim_cfg_(cfg) {
    neuro_cfg_init_default(&sched_cfg_, sim_cfg_.nr_cpus, sim_cfg_.nr_llcs);
    sched_cfg_.flags = sim_cfg_.neuro_flags & NEURO_CFG_F_ALL;
}

SimResult SchedulerEngine::run() {
    auto bundle = generate_workload(
        sim_cfg_.scenario,
        sched_cfg_.nr_cpus,
        sched_cfg_.nr_llc_domains,
        sim_cfg_.seed,
        sim_cfg_.duration_ms);
    return run_custom(bundle);
}

SimResult SchedulerEngine::run_custom(const WorkloadBundle& bundle) {
    SimRuntimeImpl impl(sim_cfg_, sched_cfg_, bundle);
    return impl.execute();
}

std::string SchedulerEngine::to_json_string(const SimResult& res) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(4);

    auto write_lat = [&](const LatencyStats& s, bool include_p50_p999) {
        os << "{";
        os << "\"avg\":" << s.avg_ms;
        if (include_p50_p999) {
            os << ",\"p50\":" << s.p50_ms;
        }
        os << ",\"p95\":" << s.p95_ms;
        os << ",\"p99\":" << s.p99_ms;
        if (include_p50_p999) {
            os << ",\"p999\":" << s.p999_ms;
        }
        os << ",\"max\":" << s.max_ms;
        os << "}";
    };

    char flags_buf[32];
    std::snprintf(flags_buf, sizeof(flags_buf), "0x%02x", res.config.neuro_flags & NEURO_CFG_F_ALL);
    char abi_buf[32];
    std::snprintf(abi_buf, sizeof(abi_buf), "0x%08x", NEURO_ABI_VERSION);

    os << "{\n";
    os << "  \"meta\": {\n";
    os << "    \"engine\": \"neurosched_sim_cpp20\",\n";
    os << "    \"abi_version\": \"" << abi_buf << "\",\n";
    os << "    \"scenario\": \"" << res.config.scenario << "\",\n";
    os << "    \"policy\": \"" << policy_name_str(res.config.policy) << "\",\n";
    os << "    \"seed\": " << res.config.seed << ",\n";
    os << "    \"nr_cpus\": " << res.config.nr_cpus << ",\n";
    os << "    \"nr_llc_domains\": " << res.config.nr_llcs << ",\n";
    os << "    \"flags_hex\": \"" << flags_buf << "\",\n";
    os << "    \"flags_dec\": " << (res.config.neuro_flags & NEURO_CFG_F_ALL) << ",\n";
    os << "    \"fifo_rt_throttling\": " << (res.config.fifo_rt_throttling ? "true" : "false") << ",\n";
    os << "    \"duration_ms\": " << res.config.duration_ms << ",\n";
    os << "    \"simulated_end_ns\": " << res.simulated_end_ns << ",\n";
    os << "    \"wall_time_ms\": " << res.wall_time_ms << "\n";
    os << "  },\n";

    os << "  \"overall\": {\n";
    os << "    \"total_tasks_generated\": " << res.total_tasks_generated << ",\n";
    os << "    \"total_tasks_completed\": " << res.total_tasks_completed << ",\n";
    os << "    \"unfinished_starved_tasks\": " << res.unfinished_starved_tasks << ",\n";
    os << "    \"deadlocks_detected\": " << res.deadlocks_detected << ",\n";
    os << "    \"throughput_tasks_per_sec\": " << res.throughput_tasks_per_sec << ",\n";
    os << "    \"decode_tokens_per_sec\": " << res.decode_tokens_per_sec << ",\n";
    os << "    \"prefill_tokens_per_sec\": " << res.prefill_tokens_per_sec << ",\n";
    os << "    \"cpu_utilization_pct\": " << res.cpu_utilization_pct << ",\n";
    os << "    \"overall_sla_violation_rate_pct\": " << res.overall_sla_violation_rate_pct << ",\n";
    os << "    \"max_wait_ms\": " << res.max_wait_ms << ",\n";
    os << "    \"total_migrations\": " << res.total_migrations << ",\n";
    os << "    \"migration_rate_per_task\": " << res.migration_rate_per_task << ",\n";
    os << "    \"mig_blocked_cooldown\": " << res.mig_blocked_cooldown << ",\n";
    os << "    \"ctx_switches\": " << res.ctx_switches << ",\n";
    os << "    \"pip_boosts\": " << res.pip_boosts << ",\n";
    os << "    \"pip_max_chain_depth\": " << res.pip_max_chain_depth << ",\n";
    os << "    \"pip_depth_capped\": " << res.pip_depth_capped << ",\n";
    os << "    \"bw_throttle_enters\": " << res.bw_throttle_enters << ",\n";
    os << "    \"bw_throttle_duration_ms\": " << res.bw_throttle_duration_ms << ",\n";
    os << "    \"bw_unthrottle_kicks\": " << res.bw_unthrottle_kicks << ",\n";
    os << "    \"starvation_rescues\": " << res.starvation_rescues << ",\n";
    os << "    \"aps_bankruptcies\": " << res.aps_bankruptcies << ",\n";
    os << "    \"smt_isolated_picks\": " << res.smt_isolated_picks << ",\n";
    os << "    \"preempt_kicks\": " << res.preempt_kicks << ",\n";
    os << "    \"steal_successes\": " << res.steal_successes << ",\n";
    os << "    \"rt_throttle_events\": " << res.rt_throttle_events << ",\n";
    os << "    \"sched_decisions_total\": " << res.sched_decisions_total << ",\n";
    os << "    \"sched_overhead_avg_ns\": " << res.sched_overhead_avg_ns << ",\n";
    os << "    \"sched_overhead_p99_ns\": " << res.sched_overhead_p99_ns << "\n";
    os << "  },\n";

    os << "  \"tiers\": {\n";
    for (uint32_t d = 0; d < NEURO_MAX_TIERS; ++d) {
        const auto& tr = res.tiers[d];
        os << "    \"" << tr.tier_name << "\": {\n";
        os << "      \"tier_id\": " << tr.tier_id << ",\n";
        os << "      \"count_generated\": " << tr.count_generated << ",\n";
        os << "      \"count_completed\": " << tr.count_completed << ",\n";
        os << "      \"unfinished\": " << tr.unfinished << ",\n";
        os << "      \"sla_threshold_ms\": " << tr.sla_threshold_ms << ",\n";
        os << "      \"sla_violations\": " << tr.sla_violations << ",\n";
        os << "      \"sla_violation_rate_pct\": " << tr.sla_violation_rate_pct << ",\n";
        os << "      \"queue_wait_ms\": "; write_lat(tr.queue_wait, true); os << ",\n";
        os << "      \"response_ms\": ";   write_lat(tr.response, true);   os << ",\n";
        os << "      \"lock_wait_ms\": ";  write_lat(tr.lock_wait, false); os << "\n";
        os << "    }" << ((d + 1U < NEURO_MAX_TIERS) ? "," : "") << "\n";
    }
    os << "  }\n";
    os << "}\n";
    return os.str();
}

bool SchedulerEngine::write_json(const SimResult& res, const std::string& path) {
    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    if (!ofs) return false;
    ofs << to_json_string(res);
    return ofs.good();
}

bool SchedulerEngine::write_tasks_csv(const SimResult& res, const std::string& path) {
    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    if (!ofs) return false;
    ofs << "task_id,tier,tier_name,arrival_ns,first_run_ns,finish_ns,work_ns,"
           "queue_wait_ms,response_ms,lock_wait_ms,exec_ms,sla_threshold_ms,"
           "sla_violated,migrations,pip_boosted,rescued,bankrupt,completed\n";
    ofs << std::fixed << std::setprecision(4);
    for (const auto& t : res.tasks) {
        uint64_t unfin_dur = (res.simulated_end_ns > t.spec.arrival_ns) ? (res.simulated_end_ns - t.spec.arrival_ns) : 0ULL;
        double qw = t.completed
            ? static_cast<double>(t.queue_wait_total_ns) / 1e6
            : static_cast<double>(unfin_dur) / 1e6;
        double rp = t.completed
            ? static_cast<double>(t.finish_ns - t.spec.arrival_ns) / 1e6
            : static_cast<double>(unfin_dur) / 1e6;
        double lw = static_cast<double>(t.lock_wait_total_ns) / 1e6;
        double ex = static_cast<double>(t.exec_physical_ns) / 1e6;
        double sla = static_cast<double>(t.spec.sla_deadline_ns) / 1e6;
        int viol = (!t.completed || (t.finish_ns - t.spec.arrival_ns) > t.spec.sla_deadline_ns) ? 1 : 0;
        uint64_t fr = (t.first_run_ns == UINT64_MAX) ? 0ULL : t.first_run_ns;

        ofs << t.spec.task_id << ","
            << static_cast<int>(t.ctx.tier) << ","
            << tier_name_str(t.ctx.tier) << ","
            << t.spec.arrival_ns << ","
            << fr << ","
            << t.finish_ns << ","
            << t.spec.total_work_ns << ","
            << qw << "," << rp << "," << lw << "," << ex << "," << sla << ","
            << viol << ","
            << t.ctx.mig_count << ","
            << (t.ever_pip_boosted ? 1 : 0) << ","
            << (t.ever_rescued ? 1 : 0) << ","
            << (t.ever_bankrupt ? 1 : 0) << ","
            << (t.completed ? 1 : 0) << "\n";
    }
    return ofs.good();
}

bool SchedulerEngine::write_trace_csv(const SimResult& res, const std::string& path) {
    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    if (!ofs) return false;
    ofs << "start_ns,end_ns,cpu,llc,task_id,tier,tier_name,event_type,eff_prio,bw_state,bw_tokens,active_prefill\n";
    for (const auto& r : res.traces) {
        ofs << r.start_ns << ","
            << r.end_ns << ","
            << r.cpu << ","
            << r.llc << ","
            << r.task_id << ","
            << static_cast<int>(r.tier) << ","
            << tier_name_str(r.tier) << ","
            << r.event_type << ","
            << r.eff_prio << ","
            << r.bw_state << ","
            << r.bw_tokens << ","
            << r.active_prefill << "\n";
    }
    return ofs.good();
}

// ============================================================================
// PipTestEnv: 独立 Bounded-Chain PIP 纯算法验证器 (1:1 RFC-001 §4.3)
// ============================================================================

int PipTestEnv::pip_boost_chain(uint32_t waiter_pid, uint32_t target_lock_id, uint64_t now_ns) {
    if (waiter_pid == 0 || waiter_pid >= tasks.size()) return 0;
    auto& waiter = tasks[waiter_pid];
    uint32_t cur_lock_id = target_lock_id;
    uint16_t boost_prio = waiter.eff_prio;
    uint32_t visited[NEURO_PIP_MAX_DEPTH] = {0};

    waiter.blocked_on_lock_id = target_lock_id;

    for (uint32_t depth = 0; depth < NEURO_PIP_MAX_DEPTH; ++depth) {
        if (cur_lock_id == 0 || cur_lock_id >= locks.size()) break;
        auto& lctx = locks[cur_lock_id];

        if (boost_prio > lctx.inherited_prio) {
            lctx.inherited_prio = boost_prio;
            lctx.top_waiter_pid = waiter.pid;
            neuro_lock_set_inherited_tier(&lctx, waiter.tier);
        }
        if (static_cast<uint8_t>(depth + 1U) > lctx.max_chain_depth_seen) {
            lctx.max_chain_depth_seen = static_cast<uint8_t>(depth + 1U);
        }

        uint32_t owner_pid = lctx.owner_pid;
        if (owner_pid == 0 || owner_pid >= tasks.size()) break;

        if (owner_pid == waiter.pid) {
            lctx.flags |= NEURO_LF_DEADLOCK_DETECTED;
            deadlock_cnt++;
            return -1;
        }
        for (uint32_t j = 0; j < depth; ++j) {
            if (visited[j] == owner_pid) {
                lctx.flags |= NEURO_LF_DEADLOCK_DETECTED;
                deadlock_cnt++;
                return -1;
            }
        }
        visited[depth] = owner_pid;

        auto& owner = tasks[owner_pid];
        if (boost_prio > owner.pip_prio) {
            owner.pip_prio = boost_prio;
            owner.flags = (owner.flags & ~NEURO_TF_PIP_TIER_MASK) |
                          ((static_cast<uint32_t>(waiter.tier & 3U)) << NEURO_TF_PIP_TIER_SHIFT) |
                          NEURO_TF_PIP_BILLING |
                          NEURO_TF_PIP_BOOSTED;
            lctx.pip_boost_cnt++;
            boost_cnt++;
            neuro_calc_eff_prio_ex(&owner, &cfg, now_ns, 0U);
        }

        if (owner.blocked_on_lock_id == 0U) return 0;
        cur_lock_id = owner.blocked_on_lock_id;
    }

    if (target_lock_id < locks.size()) {
        locks[target_lock_id].flags |= NEURO_LF_DEPTH_CAPPED;
    }
    depth_capped_cnt++;
    return 0;
}

void PipTestEnv::pip_on_unlock(uint32_t owner_pid, uint32_t released_lock_id, uint64_t now_ns) {
    if (owner_pid == 0 || owner_pid >= tasks.size()) return;
    if (released_lock_id == 0 || released_lock_id >= locks.size()) return;

    auto& owner = tasks[owner_pid];
    auto& released_lock = locks[released_lock_id];

    uint16_t new_pip_prio = 0;
    uint8_t best_pip_tier = NEURO_TIER_BEST_EFFORT;
    bool has_best_tier = false;
    uint8_t new_cnt = 0;

    for (uint32_t i = 0; i < NEURO_MAX_HELD_LOCKS; ++i) {
        uint32_t lid = owner.held_locks[i];
        if (lid == 0U) continue;
        if (lid == released_lock.lock_id) {
            owner.held_locks[i] = 0U;
            continue;
        }
        new_cnt++;
        if (lid < locks.size() && locks[lid].inherited_prio > new_pip_prio) {
            new_pip_prio = locks[lid].inherited_prio;
            if (locks[lid].flags & NEURO_LF_INHERITED_VALID) {
                best_pip_tier = neuro_lock_get_inherited_tier(&locks[lid]);
                has_best_tier = true;
            }
        }
    }

    owner.held_lock_cnt = new_cnt;
    owner.pip_prio = new_pip_prio;
    if (new_pip_prio == 0U) {
        owner.flags &= ~(NEURO_TF_PIP_BOOSTED | NEURO_TF_PIP_BILLING | NEURO_TF_PIP_TIER_MASK);
    } else if (has_best_tier) {
        owner.flags = (owner.flags & ~NEURO_TF_PIP_TIER_MASK) |
                      ((static_cast<uint32_t>(best_pip_tier & 3U)) << NEURO_TF_PIP_TIER_SHIFT) |
                      NEURO_TF_PIP_BILLING |
                      NEURO_TF_PIP_BOOSTED;
    }

    released_lock.owner_pid = 0;
    if (released_lock.waiter_cnt == 0U) {
        released_lock.inherited_prio = 0;
        released_lock.top_waiter_pid = 0;
        neuro_lock_clear_inherited_tier(&released_lock);
    }
    neuro_calc_eff_prio_ex(&owner, &cfg, now_ns, 0U);
}

} // namespace neurosim
