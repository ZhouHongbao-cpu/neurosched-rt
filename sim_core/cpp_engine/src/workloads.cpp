#include "workloads.hpp"

#include <algorithm>
#include <random>
#include <stdexcept>

namespace neurosim {

bool is_valid_scenario(const std::string& scenario) {
    return scenario == "batch" ||
           scenario == "chat_stream" ||
           scenario == "ai_rt_mixed" ||
           scenario == "burst_spike" ||
           scenario == "adversarial_starvation" ||
           scenario == "adversarial_pingpong" ||
           scenario == "stress_10k";
}

uint64_t default_scenario_duration_ms(const std::string& scenario) {
    if (scenario == "adversarial_pingpong") return 1500;
    if (scenario == "stress_10k") return 3000;
    return 2000;
}

namespace {

uint64_t rand_range(std::mt19937_64& rng, uint64_t lo, uint64_t hi) {
    if (lo >= hi) return lo;
    std::uniform_int_distribution<uint64_t> dist(lo, hi);
    return dist(rng);
}

bool rand_prob(std::mt19937_64& rng, double p) {
    std::uniform_real_distribution<double> dist(0.0, 1.0);
    return dist(rng) < p;
}

constexpr uint64_t kUs = 1000ULL;
constexpr uint64_t kMs = 1000000ULL;

// 饱和减法：彻底根治极短 --duration-ms 下的无符号 uint64_t 下溢导致的死循环 OOM / 幽灵任务 [P0-QA-02]
inline uint64_t sat_sub(uint64_t a, uint64_t b) {
    return (a > b) ? (a - b) : 0ULL;
}

// 固定锁 ID 定义：
// 1 = NEURO_LOCK_KV_CACHE (LLC 0)
// 2 = NEURO_LOCK_GPU_QUEUE (Global/LLC 0)
// 3 = NEURO_LOCK_IPC_RING (RT <-> Inference)
// 4 = NEURO_LOCK_KV_CACHE (LLC 1)
// 5 = NEURO_LOCK_GENERIC (辅助嵌套锁)
void init_standard_locks(WorkloadBundle& wb) {
    wb.nr_locks = 5;
    wb.lock_classes = {
        NEURO_LOCK_GENERIC,
        NEURO_LOCK_KV_CACHE,
        NEURO_LOCK_GPU_QUEUE,
        NEURO_LOCK_IPC_RING,
        NEURO_LOCK_KV_CACHE,
        NEURO_LOCK_GENERIC
    };
}

// 场景 1: batch (纯批处理 / 离线吞吐对比)
void build_batch(WorkloadBundle& wb, uint32_t nr_cpus, uint32_t nr_llcs,
                 uint64_t dur_ms, std::mt19937_64& rng) {
    init_standard_locks(wb);
    uint64_t dur_ns = dur_ms * kMs;
    uint32_t next_id = 1;

    // 放开单核精确 RTA 边界支持 [P1-11]
    uint32_t streams = std::max(nr_cpus, 1U);
    for (uint32_t s = 0; s < streams; ++s) {
        uint8_t llc = static_cast<uint8_t>(s % nr_llcs);
        uint64_t t = rand_range(rng, 0, 5 * kMs);
        while (t < sat_sub(dur_ns, 25 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 100 + s;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>(s % nr_cpus);
            spec.arrival_ns = t;

            if (rand_prob(rng, 0.78)) {
                spec.tier = NEURO_TIER_AI_PREFILL;
                spec.total_work_ns = rand_range(rng, 6 * kMs, 12 * kMs);
                spec.sla_deadline_ns = 80 * kMs;
                spec.bw_weight_per_ms = NEURO_DFL_BW_PREFILL_COST_PER_MS;
                spec.token_count = static_cast<uint32_t>(spec.total_work_ns / (25 * kUs));
            } else {
                spec.tier = NEURO_TIER_BEST_EFFORT;
                spec.total_work_ns = rand_range(rng, 3 * kMs, 7 * kMs);
                spec.sla_deadline_ns = 120 * kMs;
                spec.bw_weight_per_ms = 512U;
                spec.token_count = 0;
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 11 * kMs, 16 * kMs);
        }
    }
}

// 场景 2: chat_stream (高并发 LLM 对话流：Prefill + Decode Continuous Batching)
void build_chat_stream(WorkloadBundle& wb, uint32_t nr_cpus, uint32_t nr_llcs,
                       uint64_t dur_ms, std::mt19937_64& rng) {
    init_standard_locks(wb);
    uint64_t dur_ns = dur_ms * kMs;
    uint32_t next_id = 1;

    // 1. Decode 活跃会话流 (Tier-1)：与核数成比例，产生持续短突发 + KV-Cache/GPU 锁争用
    uint32_t decode_workers = std::max(nr_cpus, 4U);
    for (uint32_t w = 0; w < decode_workers; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        uint64_t t = rand_range(rng, 1 * kMs, 8 * kMs);
        while (t < sat_sub(dur_ns, 15 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 200 + w;
            spec.tier = NEURO_TIER_AI_DECODE;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>(w % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 700 * kUs, 1450 * kUs);
            spec.sla_deadline_ns = 4 * kMs; // TPOT SLA 4ms
            spec.bw_weight_per_ms = 1024U;
            spec.token_count = 1;

            if (rand_prob(rng, 0.30)) {
                LockOpSpec lop;
                lop.lock_id = rand_prob(rng, 0.65) ? kv_lock : 2U;
                lop.lock_class = (lop.lock_id == 2U) ? NEURO_LOCK_GPU_QUEUE : NEURO_LOCK_KV_CACHE;
                lop.acquire_at_work_ns = spec.total_work_ns / 4;
                lop.hold_work_ns = rand_range(rng, 120 * kUs, 260 * kUs);
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 8 * kMs, 14 * kMs);
        }
    }

    // 2. Prefill 批请求流 (Tier-2)：高带宽冲刷 + 持 KV-Cache 锁
    uint32_t prefill_workers = std::max(nr_cpus / 2, 2U);
    for (uint32_t w = 0; w < prefill_workers; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        uint64_t t = rand_range(rng, 2 * kMs, 15 * kMs);
        while (t < sat_sub(dur_ns, 30 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 400 + w;
            spec.tier = NEURO_TIER_AI_PREFILL;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2 + 1) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 7 * kMs, 15 * kMs);
            spec.sla_deadline_ns = 80 * kMs;
            spec.bw_weight_per_ms = 5120U;
            spec.token_count = static_cast<uint32_t>(spec.total_work_ns / (22 * kUs));

            if (rand_prob(rng, 0.35)) {
                LockOpSpec lop;
                lop.lock_id = kv_lock;
                lop.lock_class = NEURO_LOCK_KV_CACHE;
                lop.acquire_at_work_ns = rand_range(rng, 1 * kMs, 3 * kMs);
                lop.hold_work_ns = rand_range(rng, 220 * kUs, 450 * kUs);
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 20 * kMs, 32 * kMs);
        }
    }

    // 3. 后台 KV-Offload / 监控日志 (Tier-3)：偶尔持 KV-Cache 锁触发跨层反转
    uint32_t be_workers = std::max(nr_cpus / 4, 2U);
    for (uint32_t w = 0; w < be_workers; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        uint64_t t = rand_range(rng, 5 * kMs, 25 * kMs);
        while (t < sat_sub(dur_ns, 25 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 600 + w;
            spec.tier = NEURO_TIER_BEST_EFFORT;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 3 * kMs, 7 * kMs);
            spec.sla_deadline_ns = 100 * kMs;
            spec.bw_weight_per_ms = 1024U;

            if (rand_prob(rng, 0.35)) {
                LockOpSpec lop;
                lop.lock_id = kv_lock;
                lop.lock_class = NEURO_LOCK_KV_CACHE;
                lop.acquire_at_work_ns = 500 * kUs;
                lop.hold_work_ns = rand_range(rng, 280 * kUs, 500 * kUs);
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 28 * kMs, 45 * kMs);
        }
    }
}

// 场景 3: ai_rt_mixed (核心旗舰混部：RT控制 + Decode + Prefill + BE + 共享锁竞争)
void build_ai_rt_mixed(WorkloadBundle& wb, uint32_t nr_cpus, uint32_t nr_llcs,
                       uint64_t dur_ms, std::mt19937_64& rng) {
    init_standard_locks(wb);
    uint64_t dur_ns = dur_ms * kMs;
    uint32_t next_id = 1;

    // 1. Tier-0 RT_CRITICAL 控制环路：周期 5ms / 8ms，低抖动 SLA <= 2.0ms
    uint32_t rt_loops = std::max(nr_cpus / 4, 1U);
    if (nr_cpus >= 4) rt_loops = std::max(nr_cpus / 4, 2U);
    for (uint32_t r = 0; r < rt_loops; ++r) {
        uint8_t llc = static_cast<uint8_t>(r % nr_llcs);
        uint64_t period_ns = (r % 2 == 0) ? (5 * kMs) : (8 * kMs);
        uint64_t t = 1 * kMs + r * 700 * kUs;
        while (t < sat_sub(dur_ns, 10 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 10 + r;
            spec.tier = NEURO_TIER_RT_CRITICAL;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((r * 2) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 350 * kUs, 680 * kUs);
            spec.sla_deadline_ns = 2 * kMs; // 硬实时 2ms 截止期
            spec.bw_weight_per_ms = 256U;

            // 周期性访问 IPC_RING 共享内存锁
            if (rand_prob(rng, 0.42)) {
                LockOpSpec lop;
                lop.lock_id = 3U;
                lop.lock_class = NEURO_LOCK_IPC_RING;
                lop.acquire_at_work_ns = spec.total_work_ns / 3;
                lop.hold_work_ns = rand_range(rng, 120 * kUs, 220 * kUs);
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += period_ns;
        }
    }

    // 2. Tier-1 AI_DECODE：持续多路自回归 Token 步进，SLA <= 4.0ms
    uint32_t decode_workers = (nr_cpus == 1) ? 1U : std::max((nr_cpus * 3) / 4, 2U);
    for (uint32_t w = 0; w < decode_workers; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        uint64_t t = rand_range(rng, 1 * kMs, 7 * kMs);
        while (t < sat_sub(dur_ns, 15 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 200 + w;
            spec.tier = NEURO_TIER_AI_DECODE;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 650 * kUs, 1280 * kUs);
            spec.sla_deadline_ns = 4 * kMs;
            spec.bw_weight_per_ms = 1024U;
            spec.token_count = 1;

            if (rand_prob(rng, 0.40)) {
                LockOpSpec lop;
                lop.lock_id = rand_prob(rng, 0.65) ? kv_lock : 2U;
                lop.lock_class = (lop.lock_id == 2U) ? NEURO_LOCK_GPU_QUEUE : NEURO_LOCK_KV_CACHE;
                lop.acquire_at_work_ns = spec.total_work_ns / 4;
                lop.hold_work_ns = rand_range(rng, 150 * kUs, 280 * kUs);
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 8 * kMs, 13 * kMs);
        }
    }

    // 3. Tier-2 AI_PREFILL：高带宽计算 + 夹层干扰持锁 BE (校准总裸负载至 ~76% 稳态高压)
    uint32_t prefill_workers = (nr_cpus == 1) ? 1U : std::max((nr_cpus * 3) / 4, 2U);
    for (uint32_t w = 0; w < prefill_workers; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        uint64_t t = rand_range(rng, 2 * kMs, 18 * kMs);
        while (t < sat_sub(dur_ns, 35 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 400 + w;
            spec.tier = NEURO_TIER_AI_PREFILL;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2 + 1) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 7 * kMs, 14 * kMs);
            spec.sla_deadline_ns = 85 * kMs;
            spec.bw_weight_per_ms = 5120U;
            spec.token_count = static_cast<uint32_t>(spec.total_work_ns / (24 * kUs));

            if (rand_prob(rng, 0.38)) {
                LockOpSpec lop;
                lop.lock_id = kv_lock;
                lop.lock_class = NEURO_LOCK_KV_CACHE;
                lop.acquire_at_work_ns = rand_range(rng, 1 * kMs, 3 * kMs);
                lop.hold_work_ns = rand_range(rng, 280 * kUs, 520 * kUs);
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 26 * kMs, 40 * kMs);
        }
    }

    // 4. Tier-3 BEST_EFFORT：遥测/KV-Offload，持 IPC_RING / KV_CACHE 锁构造真实跨层优先级反转 [P2-03]
    uint32_t be_workers = (nr_cpus == 1) ? 1U : std::max(nr_cpus / 2, 2U);
    for (uint32_t w = 0; w < be_workers; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        uint64_t t = rand_range(rng, 3 * kMs, 20 * kMs);
        while (t < sat_sub(dur_ns, 30 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 600 + w;
            spec.tier = NEURO_TIER_BEST_EFFORT;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2 + 1) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 3 * kMs, 6 * kMs);
            spec.sla_deadline_ns = 95 * kMs;
            spec.bw_weight_per_ms = 768U;

            if (rand_prob(rng, 0.55)) {
                LockOpSpec lop;
                lop.lock_id = rand_prob(rng, 0.5) ? 3U : kv_lock;
                lop.lock_class = (lop.lock_id == 3U) ? NEURO_LOCK_IPC_RING : NEURO_LOCK_KV_CACHE;
                lop.acquire_at_work_ns = 350 * kUs;
                lop.hold_work_ns = rand_range(rng, 320 * kUs, 580 * kUs);
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 28 * kMs, 44 * kMs);
        }
    }
}

// 场景 4: burst_spike (极端突发流量尖峰)
void build_burst_spike(WorkloadBundle& wb, uint32_t nr_cpus, uint32_t nr_llcs,
                       uint64_t dur_ms, std::mt19937_64& rng) {
    init_standard_locks(wb);
    uint64_t dur_ns = dur_ms * kMs;
    uint32_t next_id = 1;

    // 稳态 RT_CRITICAL + AI_DECODE + 少量背景 Prefill/BE
    uint32_t rt_loops = std::max(nr_cpus / 4, 2U);
    for (uint32_t r = 0; r < rt_loops; ++r) {
        uint8_t llc = static_cast<uint8_t>(r % nr_llcs);
        uint64_t t = 1 * kMs + r * 1 * kMs;
        while (t < sat_sub(dur_ns, 10 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 10 + r;
            spec.tier = NEURO_TIER_RT_CRITICAL;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((r * 2) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 350 * kUs, 650 * kUs);
            spec.sla_deadline_ns = 2 * kMs;
            spec.bw_weight_per_ms = 256U;
            if (rand_prob(rng, 0.30)) {
                LockOpSpec lop{3U, NEURO_LOCK_IPC_RING, spec.total_work_ns / 3, rand_range(rng, 100 * kUs, 180 * kUs)};
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += 6 * kMs;
        }
    }

    uint32_t decode_workers = std::max((nr_cpus * 3) / 4, 4U);
    for (uint32_t w = 0; w < decode_workers; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        uint64_t t = rand_range(rng, 1 * kMs, 8 * kMs);
        while (t < sat_sub(dur_ns, 15 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 200 + w;
            spec.tier = NEURO_TIER_AI_DECODE;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 650 * kUs, 1250 * kUs);
            spec.sla_deadline_ns = 4 * kMs;
            spec.bw_weight_per_ms = 1024U;
            spec.token_count = 1;
            if (rand_prob(rng, 0.28)) {
                LockOpSpec lop{kv_lock, NEURO_LOCK_KV_CACHE, spec.total_work_ns / 4, rand_range(rng, 120 * kUs, 220 * kUs)};
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 9 * kMs, 14 * kMs);
        }
    }

    // 稳态背景 Prefill & BE
    for (uint32_t w = 0; w < std::max(nr_cpus / 2, 2U); ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint64_t t = rand_range(rng, 5 * kMs, 30 * kMs);
        while (t < sat_sub(dur_ns, 30 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 400 + w;
            spec.tier = NEURO_TIER_AI_PREFILL;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2 + 1) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 8 * kMs, 14 * kMs);
            spec.sla_deadline_ns = 90 * kMs;
            spec.bw_weight_per_ms = 4096U;
            spec.token_count = static_cast<uint32_t>(spec.total_work_ns / (24 * kUs));
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 35 * kMs, 55 * kMs);
        }
    }
    for (uint32_t w = 0; w < std::max(nr_cpus / 4, 2U); ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint64_t t = rand_range(rng, 5 * kMs, 30 * kMs);
        while (t < sat_sub(dur_ns, 30 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 600 + w;
            spec.tier = NEURO_TIER_BEST_EFFORT;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>((w * 2 + 1) % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 3 * kMs, 6 * kMs);
            spec.sla_deadline_ns = 100 * kMs;
            spec.bw_weight_per_ms = 768U;
            if (rand_prob(rng, 0.40)) {
                LockOpSpec lop{3U, NEURO_LOCK_IPC_RING, 400 * kUs, rand_range(rng, 250 * kUs, 400 * kUs)};
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 40 * kMs, 60 * kMs);
        }
    }

    // 3 次极端流量尖峰：瞬间海量 Prefill + 密集并发 Decode + 锁冲击
    std::array<uint64_t, 3> spike_centers = {
        dur_ns / 5,
        (dur_ns * 48) / 100,
        (dur_ns * 74) / 100
    };
    for (size_t si = 0; si < spike_centers.size(); ++si) {
        uint64_t base_t = spike_centers[si];
        // 每次浪涌在 20ms 内灌入 4 * nr_cpus 个大型高带宽 Prefill 请求
        uint32_t burst_prefills = nr_cpus * 4;
        for (uint32_t k = 0; k < burst_prefills; ++k) {
            uint8_t llc = static_cast<uint8_t>(k % nr_llcs);
            uint32_t kv_lock = (llc == 0) ? 1U : 4U;
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 800 + (k % (nr_cpus * 2));
            spec.tier = NEURO_TIER_AI_PREFILL;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>(k % nr_cpus);
            spec.arrival_ns = base_t + rand_range(rng, 0, 20 * kMs);
            spec.total_work_ns = rand_range(rng, 14 * kMs, 26 * kMs);
            spec.sla_deadline_ns = 120 * kMs;
            spec.bw_weight_per_ms = 6144U; // 极端带宽冲刷
            spec.token_count = static_cast<uint32_t>(spec.total_work_ns / (20 * kUs));
            if (rand_prob(rng, 0.35)) {
                LockOpSpec lop{kv_lock, NEURO_LOCK_KV_CACHE, 1 * kMs, rand_range(rng, 250 * kUs, 450 * kUs)};
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
        }

        // 伴随高频 Decode 突刺（各自独立会话 thread_id，不与恶意单线程死循环混淆）
        uint32_t burst_decodes = nr_cpus * 6;
        for (uint32_t k = 0; k < burst_decodes; ++k) {
            uint8_t llc = static_cast<uint8_t>(k % nr_llcs);
            uint32_t kv_lock = (llc == 0) ? 1U : 4U;
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 1200 + static_cast<uint32_t>(si * 256U) + k;
            spec.tier = NEURO_TIER_AI_DECODE;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>(k % nr_cpus);
            spec.arrival_ns = base_t + rand_range(rng, 0, 120 * kMs);
            spec.total_work_ns = rand_range(rng, 700 * kUs, 1300 * kUs);
            spec.sla_deadline_ns = 4 * kMs;
            spec.bw_weight_per_ms = 1024U;
            spec.token_count = 1;
            if (rand_prob(rng, 0.35)) {
                LockOpSpec lop{kv_lock, NEURO_LOCK_KV_CACHE, 200 * kUs, rand_range(rng, 120 * kUs, 220 * kUs)};
                spec.lock_ops.push_back(lop);
            }
            wb.tasks.push_back(std::move(spec));
        }
    }
}

// 场景 5: adversarial_starvation (红队恶意饥饿毒杀负载)
void build_adversarial_starvation(WorkloadBundle& wb, uint32_t nr_cpus, uint32_t nr_llcs,
                                  uint64_t dur_ms, std::mt19937_64& rng) {
    init_standard_locks(wb);
    uint64_t dur_ns = dur_ms * kMs;
    uint32_t next_id = 1;

    // 1. 恶意流氓高优任务洪峰 (Tier-0 + Tier-1 失控线程尝试 100% 占满全部 CPU)
    // 每个流氓线程背靠背发送长突发计算，在 50ms APS 窗内突破 task_quota_ns 触发 Bankruptcy
    for (uint32_t c = 0; c < nr_cpus; ++c) {
        uint8_t llc = static_cast<uint8_t>((c * nr_llcs) / nr_cpus);
        uint8_t rogue_tier = (c < nr_cpus / 2) ? NEURO_TIER_RT_CRITICAL : NEURO_TIER_AI_DECODE;
        uint64_t t = 1 * kMs + (c * 200 * kUs);
        while (t < sat_sub(dur_ns, 40 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 900 + c; // 持久恶意线程 ID
            spec.tier = rogue_tier;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>(c);
            spec.arrival_ns = t;
            spec.total_work_ns = 9 * kMs; // 密集计算突发
            spec.sla_deadline_ns = 50 * kMs;
            spec.bw_weight_per_ms = 2048U;
            spec.is_rogue = true;
            wb.tasks.push_back(std::move(spec));
            t += 9 * kMs; // 100% 单核打满节奏
        }
    }

    // 2. 附加流氓 Tier-2 Prefill 压制背景
    for (uint32_t w = 0; w < nr_cpus; ++w) {
        uint8_t llc = static_cast<uint8_t>(w % nr_llcs);
        uint64_t t = 5 * kMs + w * 1 * kMs;
        while (t < sat_sub(dur_ns, 50 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 950 + w;
            spec.tier = NEURO_TIER_AI_PREFILL;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>(w % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = 15 * kMs;
            spec.sla_deadline_ns = 150 * kMs;
            spec.bw_weight_per_ms = 5120U;
            spec.token_count = 500;
            spec.is_rogue = true;
            wb.tasks.push_back(std::move(spec));
            t += 35 * kMs;
        }
    }

    // 3. 守规探测任务：Tier-3 BEST_EFFORT（测试零饥饿护栏：SLA 排队/响应 <= 100ms）
    for (uint32_t p = 0; p < std::max(nr_cpus / 2, 2U); ++p) {
        uint8_t llc = static_cast<uint8_t>(p % nr_llcs);
        uint64_t t = 15 * kMs + p * 5 * kMs;
        while (t < sat_sub(dur_ns, 120 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 0; // 独立守规任务，debt_ns == 0
            spec.tier = NEURO_TIER_BEST_EFFORT;
            spec.home_llc = llc;
            spec.preferred_cpu = static_cast<uint16_t>(p % nr_cpus);
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 1000 * kUs, 2000 * kUs);
            spec.sla_deadline_ns = 100 * kMs;
            spec.bw_weight_per_ms = 256U;
            wb.tasks.push_back(std::move(spec));
            t += 45 * kMs;
        }
    }
}

// 场景 6: adversarial_pingpong (红队高频跨核唤醒与迁移风暴)
void build_adversarial_pingpong(WorkloadBundle& wb, uint32_t nr_cpus, uint32_t nr_llcs,
                                uint64_t dur_ms, std::mt19937_64& rng) {
    init_standard_locks(wb);
    uint64_t dur_ns = dur_ms * kMs;
    uint32_t next_id = 1;

    // 1. 高频短间隔唤醒的成对缓存敏感 Worker 线程 (Decode / RPC 风格)
    // 每个线程每 2.2ms 唤醒一次运行 0.6ms，处于 cache_hot_ns(2ms) 与 mig_cooldown_ns(5ms) 敏感区
    uint32_t hot_threads = nr_cpus * 2;
    for (uint32_t w = 0; w < hot_threads; ++w) {
        uint8_t llc = static_cast<uint8_t>((w * nr_llcs) / hot_threads);
        uint16_t home_cpu = static_cast<uint16_t>(w % nr_cpus);
        uint64_t t = rand_range(rng, 200 * kUs, 2 * kMs);
        while (t < sat_sub(dur_ns, 15 * kMs)) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 300 + w; // 持久线程，带缓存热历史
            spec.tier = (w % 3 == 0) ? NEURO_TIER_RT_CRITICAL : NEURO_TIER_AI_DECODE;
            spec.home_llc = llc;
            spec.preferred_cpu = home_cpu;
            spec.arrival_ns = t;
            spec.total_work_ns = rand_range(rng, 450 * kUs, 850 * kUs);
            spec.sla_deadline_ns = (spec.tier == NEURO_TIER_RT_CRITICAL) ? (2 * kMs) : (4 * kMs);
            spec.bw_weight_per_ms = 512U;
            spec.token_count = (spec.tier == NEURO_TIER_AI_DECODE) ? 1U : 0U;
            wb.tasks.push_back(std::move(spec));
            t += rand_range(rng, 2000 * kUs, 3200 * kUs);
        }
    }

    // 2. 交错扰动波：在单侧 LLC 制造非对称微突发，诱发无冷却调度器来回跨核乒乓窃取
    uint64_t wave_t = 10 * kMs;
    uint32_t wave_idx = 0;
    while (wave_t < sat_sub(dur_ns, 30 * kMs)) {
        uint8_t hot_llc = static_cast<uint8_t>(wave_idx % nr_llcs);
        uint32_t burst_n = std::max(nr_cpus / 2, 2U);
        for (uint32_t k = 0; k < burst_n; ++k) {
            SimTaskSpec spec;
            spec.task_id = next_id++;
            spec.thread_id = 700 + (k % nr_cpus);
            spec.tier = (k % 2 == 0) ? NEURO_TIER_AI_PREFILL : NEURO_TIER_BEST_EFFORT;
            spec.home_llc = hot_llc;
            spec.preferred_cpu = static_cast<uint16_t>((hot_llc * (nr_cpus / nr_llcs)) + (k % std::max(nr_cpus / nr_llcs, 1U)));
            spec.arrival_ns = wave_t + rand_range(rng, 0, 1500 * kUs);
            spec.total_work_ns = rand_range(rng, 1800 * kUs, 3500 * kUs);
            spec.sla_deadline_ns = 40 * kMs;
            spec.bw_weight_per_ms = (spec.tier == NEURO_TIER_AI_PREFILL) ? 4096U : 512U;
            spec.token_count = (spec.tier == NEURO_TIER_AI_PREFILL) ? 120U : 0U;
            wb.tasks.push_back(std::move(spec));
        }
        wave_t += 12 * kMs;
        wave_idx++;
    }
}

// 场景 7: stress_10k (10,000+ 并发任务压力极限验证)
void build_stress_10k(WorkloadBundle& wb, uint32_t nr_cpus, uint32_t nr_llcs,
                      uint64_t dur_ms, std::mt19937_64& rng) {
    init_standard_locks(wb);
    uint64_t dur_ns = dur_ms * kMs;
    uint32_t next_id = 1;

    // 生成 10,800 个四级全异构任务（覆盖 3000ms，按核数自适应工作量使平均利用率 ~85%）
    const uint32_t total_target = 10800U;
    double scale = static_cast<double>(nr_cpus) / 8.0;
    if (scale < 0.5) scale = 0.5;

    for (uint32_t i = 0; i < total_target; ++i) {
        SimTaskSpec spec;
        spec.task_id = next_id++;
        uint64_t span_ns = sat_sub(dur_ns, 40 * kMs);
        uint64_t base_arr = (static_cast<uint64_t>(i) * span_ns) / total_target;
        // 叠加微尖峰抖动
        uint64_t jitter = rand_range(rng, 0, 800 * kUs);
        uint64_t cap_ns = sat_sub(dur_ns, 20 * kMs);
        spec.arrival_ns = std::min(base_arr + jitter, cap_ns > 0 ? cap_ns : dur_ns);

        uint32_t r = static_cast<uint32_t>(rand_range(rng, 0, 99));
        uint8_t llc = static_cast<uint8_t>(i % nr_llcs);
        uint32_t kv_lock = (llc == 0) ? 1U : 4U;
        spec.home_llc = llc;
        spec.preferred_cpu = static_cast<uint16_t>(i % nr_cpus);

        if (r < 18) {
            // 18% RT_CRITICAL (~1944 个)
            spec.tier = NEURO_TIER_RT_CRITICAL;
            spec.thread_id = 10 + (i % (nr_cpus * 2));
            spec.total_work_ns = static_cast<uint64_t>(rand_range(rng, 200 * kUs, 450 * kUs) * scale);
            spec.sla_deadline_ns = 2500 * kUs;
            spec.bw_weight_per_ms = 256U;
            if (rand_prob(rng, 0.20)) {
                spec.lock_ops.push_back({3U, NEURO_LOCK_IPC_RING, spec.total_work_ns / 3, 70 * kUs});
            }
        } else if (r < 70) {
            // 52% AI_DECODE (~5616 个)
            spec.tier = NEURO_TIER_AI_DECODE;
            spec.thread_id = 200 + (i % (nr_cpus * 4));
            spec.total_work_ns = static_cast<uint64_t>(rand_range(rng, 350 * kUs, 750 * kUs) * scale);
            spec.sla_deadline_ns = 4500 * kUs;
            spec.bw_weight_per_ms = 1024U;
            spec.token_count = 1;
            if (rand_prob(rng, 0.22)) {
                spec.lock_ops.push_back({kv_lock, NEURO_LOCK_KV_CACHE, spec.total_work_ns / 4, 90 * kUs});
            }
        } else if (r < 88) {
            // 18% AI_PREFILL (~1944 个)
            spec.tier = NEURO_TIER_AI_PREFILL;
            spec.thread_id = 400 + (i % (nr_cpus * 3));
            spec.total_work_ns = static_cast<uint64_t>(rand_range(rng, 1800 * kUs, 3600 * kUs) * scale);
            spec.sla_deadline_ns = 65 * kMs;
            spec.bw_weight_per_ms = 4096U;
            spec.token_count = static_cast<uint32_t>(spec.total_work_ns / (24 * kUs));
            if (rand_prob(rng, 0.18)) {
                spec.lock_ops.push_back({kv_lock, NEURO_LOCK_KV_CACHE, 400 * kUs, 140 * kUs});
            }
        } else {
            // 12% BEST_EFFORT (~1296 个)
            spec.tier = NEURO_TIER_BEST_EFFORT;
            spec.thread_id = 600 + (i % (nr_cpus * 2));
            spec.total_work_ns = static_cast<uint64_t>(rand_range(rng, 1000 * kUs, 2200 * kUs) * scale);
            spec.sla_deadline_ns = 100 * kMs;
            spec.bw_weight_per_ms = 768U;
            if (rand_prob(rng, 0.25)) {
                uint32_t lid = rand_prob(rng, 0.5) ? 3U : kv_lock;
                spec.lock_ops.push_back({lid, (lid == 3U) ? NEURO_LOCK_IPC_RING : NEURO_LOCK_KV_CACHE, 250 * kUs, 150 * kUs});
            }
        }
        wb.tasks.push_back(std::move(spec));
    }
}

} // namespace

WorkloadBundle generate_workload(
    const std::string& scenario,
    uint32_t nr_cpus,
    uint32_t nr_llcs,
    uint64_t seed,
    uint64_t duration_ms_override)
{
    if (!is_valid_scenario(scenario)) {
        throw std::invalid_argument("Unknown scenario: " + scenario);
    }

    WorkloadBundle wb;
    wb.default_duration_ms = (duration_ms_override > 0)
        ? duration_ms_override
        : default_scenario_duration_ms(scenario);

    std::mt19937_64 rng(seed);
    uint32_t cpus = std::max(nr_cpus, 1U);
    uint32_t llcs = std::clamp(nr_llcs, 1U, std::min(cpus, NEURO_MAX_LLC_DOMAINS));

    if (scenario == "batch") {
        build_batch(wb, cpus, llcs, wb.default_duration_ms, rng);
    } else if (scenario == "chat_stream") {
        build_chat_stream(wb, cpus, llcs, wb.default_duration_ms, rng);
    } else if (scenario == "ai_rt_mixed") {
        build_ai_rt_mixed(wb, cpus, llcs, wb.default_duration_ms, rng);
    } else if (scenario == "burst_spike") {
        build_burst_spike(wb, cpus, llcs, wb.default_duration_ms, rng);
    } else if (scenario == "adversarial_starvation") {
        build_adversarial_starvation(wb, cpus, llcs, wb.default_duration_ms, rng);
    } else if (scenario == "adversarial_pingpong") {
        build_adversarial_pingpong(wb, cpus, llcs, wb.default_duration_ms, rng);
    } else if (scenario == "stress_10k") {
        build_stress_10k(wb, cpus, llcs, wb.default_duration_ms, rng);
    }

    // 按到达时间排序并规范化 task_id (1..N)
    std::stable_sort(wb.tasks.begin(), wb.tasks.end(),
                     [](const SimTaskSpec& a, const SimTaskSpec& b) {
                         if (a.arrival_ns != b.arrival_ns) return a.arrival_ns < b.arrival_ns;
                         return a.task_id < b.task_id;
                     });
    for (size_t i = 0; i < wb.tasks.size(); ++i) {
        wb.tasks[i].task_id = static_cast<uint32_t>(i + 1);
    }
    return wb;
}

} // namespace neurosim
