#pragma once

#include "../../../kernel_scx/include/neuro_abi.h"

#include <cstdint>
#include <string>
#include <vector>
#include <array>

namespace neurosim {

constexpr uint16_t kInvalidCpu = 0xFFFFu;
constexpr uint32_t kInvalidTaskId = 0u;

enum class PolicyType : uint8_t {
    kFifo = 0,
    kEevdf = 1,
    kStaticPrio = 2,
    kNeuroSchedRt = 3,
};

struct LockOpSpec {
    uint32_t lock_id = 0;        // 1..N (0 = none)
    uint8_t  lock_class = NEURO_LOCK_GENERIC;
    uint64_t acquire_at_work_ns = 0; // 在任务工作进度达到该值时尝试加锁
    uint64_t hold_work_ns = 0;       // 持锁期间需完成的工作量
};

struct SimTaskSpec {
    uint32_t task_id = 0;
    uint32_t thread_id = 0;          // 0=独立任务; 非0=持久线程ID(跨唤醒继承last_cpu/win_runtime/debt/mig_ns)
    uint8_t  tier = NEURO_TIER_BEST_EFFORT;
    uint8_t  home_llc = 0;
    uint16_t preferred_cpu = kInvalidCpu;
    uint64_t arrival_ns = 0;
    uint64_t total_work_ns = 0;      // 理想单核无竞争满频下的纯工作量 (WCET/base)
    uint64_t sla_deadline_ns = 0;    // 该任务对应的 SLA 响应时间阈值 (ns)
    uint32_t bw_weight_per_ms = 0;   // 带宽权重 (tokens/ms)
    uint32_t token_count = 0;        // 用于统计 decode/prefill tokens/s
    bool     is_rogue = false;       // 是否属于红队流氓过载任务
    bool     explicit_hint = true;   // 是否带显式 Phase Hint
    std::vector<LockOpSpec> lock_ops; // 支持单锁或嵌套锁序列
};

struct SimTaskRuntime {
    SimTaskSpec spec;
    neuro_task_ctx ctx{};

    // 精确执行进度
    uint64_t work_done_ns = 0;
    uint64_t work_rem_ns = 0;
    uint64_t first_run_ns = UINT64_MAX;
    uint64_t finish_ns = 0;
    uint64_t exec_physical_ns = 0;
    uint64_t queue_wait_total_ns = 0;
    uint64_t lock_wait_total_ns = 0;
    uint64_t lock_blocked_since_ns = 0;
    uint64_t last_enqueued_ns = 0;
    uint64_t last_slice_start_ns = 0;
    uint64_t cur_run_start_ns = 0;

    // 锁操作状态机
    size_t   next_lock_op_idx = 0;
    struct ActiveHold {
        uint32_t lock_id = 0;
        uint64_t release_at_work_ns = 0;
    };
    std::vector<ActiveHold> active_holds;

    // EEVDF 专用状态
    uint32_t eevdf_weight = 1024;
    int64_t  eevdf_vruntime = 0;
    int64_t  eevdf_vdeadline = 0;
    int64_t  eevdf_vlag = 0;
    uint64_t eevdf_slice_ns = 3000000ULL;
    uint64_t eevdf_slice_rem_ns = 3000000ULL;

    // 统计标记
    bool ever_pip_boosted = false;
    bool ever_rescued = false;
    bool ever_bankrupt = false;
    bool completed = false;
    bool in_dsq = false;
    uint64_t current_dsq = 0;
    uint64_t pending_mig_penalty_ns = 0;
};

struct SimLockRuntime {
    neuro_lock_ctx ctx{};
    std::vector<uint32_t> waiters; // 等待队列中的 task_id
};

struct SimCpuRuntime {
    neuro_cpu_ctx ctx{};
    uint32_t running_task_id = kInvalidTaskId;
    uint64_t ctx_switch_until_ns = 0; // 上下文切换/冷迁移开销占用截止时间
    uint32_t pending_task_id = kInvalidTaskId; // 正在切入中的任务
    uint32_t perf_level_q10 = 800;    // [800..1024] 即 0.78..1.00 频率档位
    uint64_t perf_ramp_start_ns = 0;
    uint64_t idle_since_ns = 0;       // 空闲开始时刻（贴近 Linux schedutil down_rate_limit_us）
    uint64_t total_busy_ns = 0;
    uint64_t last_busy_update_ns = 0;

    // 本地队列 (用于 FIFO / EEVDF / Static / NeuroSched SCX_DSQ_LOCAL)
    std::vector<uint32_t> local_dsq;
    // EEVDF 每核虚拟时间基准
    int64_t  eevdf_avg_vruntime = 0;
    uint64_t eevdf_last_update_ns = 0;
};

struct TraceRecord {
    uint64_t start_ns = 0;
    uint64_t end_ns = 0;
    uint32_t cpu = 0;
    uint32_t llc = 0;
    uint32_t task_id = 0;
    uint8_t  tier = 0;
    const char* event_type = "RUN";
    uint16_t eff_prio = 0;
    uint32_t bw_state = 0;
    uint64_t bw_tokens = 0;
    uint32_t active_prefill = 0;
};

struct LatencyStats {
    double avg_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double p999_ms = 0.0;
    double max_ms = 0.0;
};

struct TierReport {
    uint32_t tier_id = 0;
    std::string tier_name;
    uint64_t count_generated = 0;
    uint64_t count_completed = 0;
    uint64_t unfinished = 0;
    double sla_threshold_ms = 0.0;
    uint64_t sla_violations = 0;
    double sla_violation_rate_pct = 0.0;
    LatencyStats queue_wait;
    LatencyStats response;
    LatencyStats lock_wait;
};

struct SimConfig {
    std::string scenario = "ai_rt_mixed";
    PolicyType policy = PolicyType::kNeuroSchedRt;
    uint64_t seed = 42;
    uint32_t nr_cpus = 8;
    uint32_t nr_llcs = 2;
    uint32_t neuro_flags = NEURO_CFG_F_ALL;
    uint64_t duration_ms = 0;       // 0 表示使用场景默认值
    bool fifo_rt_throttling = true; // Linux 默认 950ms/1000ms 50ms 锯齿
    bool record_trace = false;
    uint64_t trace_start_ns = 0;
    uint64_t trace_end_ns = UINT64_MAX;
    size_t   max_trace_records = 60000;
};

struct SimResult {
    SimConfig config;
    uint64_t simulated_end_ns = 0;
    double   wall_time_ms = 0.0;

    uint64_t total_tasks_generated = 0;
    uint64_t total_tasks_completed = 0;
    uint64_t unfinished_starved_tasks = 0;
    uint64_t deadlocks_detected = 0;

    double   throughput_tasks_per_sec = 0.0;
    double   decode_tokens_per_sec = 0.0;
    double   prefill_tokens_per_sec = 0.0;
    double   cpu_utilization_pct = 0.0;
    double   overall_sla_violation_rate_pct = 0.0;
    double   max_wait_ms = 0.0;

    uint64_t total_migrations = 0;
    double   migration_rate_per_task = 0.0;
    uint64_t mig_blocked_cooldown = 0;
    uint64_t ctx_switches = 0;

    uint64_t pip_boosts = 0;
    uint32_t pip_max_chain_depth = 0;
    uint64_t pip_depth_capped = 0;

    uint64_t bw_throttle_enters = 0;
    double   bw_throttle_duration_ms = 0.0;
    uint64_t bw_unthrottle_kicks = 0;

    uint64_t starvation_rescues = 0;
    uint64_t aps_bankruptcies = 0;
    uint64_t smt_isolated_picks = 0;
    uint64_t preempt_kicks = 0;
    uint64_t steal_successes = 0;
    uint64_t rt_throttle_events = 0;

    uint64_t sched_decisions_total = 0;
    double   sched_overhead_avg_ns = 0.0;
    double   sched_overhead_p99_ns = 0.0;

    std::array<TierReport, NEURO_MAX_TIERS> tiers;
    std::vector<SimTaskRuntime> tasks;
    std::vector<TraceRecord> traces;
};

inline const char* tier_name_str(uint8_t tier) {
    switch (tier & 3U) {
        case NEURO_TIER_RT_CRITICAL: return "rt_critical";
        case NEURO_TIER_AI_DECODE:   return "ai_decode";
        case NEURO_TIER_AI_PREFILL:  return "ai_prefill";
        case NEURO_TIER_BEST_EFFORT: return "best_effort";
        default:                     return "unknown";
    }
}

inline const char* policy_name_str(PolicyType p) {
    switch (p) {
        case PolicyType::kFifo:         return "fifo";
        case PolicyType::kEevdf:        return "eevdf";
        case PolicyType::kStaticPrio:   return "static_prio";
        case PolicyType::kNeuroSchedRt: return "neurosched_rt";
        default:                        return "unknown";
    }
}

} // namespace neurosim
