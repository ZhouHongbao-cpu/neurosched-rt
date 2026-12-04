#include "../include/scheduler_engine.hpp"
#include "../include/workloads.hpp"

#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << #cond << "\n"; \
        g_failed++; \
        return; \
    } \
} while (0)

#define EXPECT_EQ(a, b) do { \
    auto _va = (a); auto _vb = (b); \
    if (!(_va == _vb)) { \
        std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ \
                  << " -> " << #a << " (" << _va << ") != " << #b << " (" << _vb << ")\n"; \
        g_failed++; \
        return; \
    } \
} while (0)

void test_abi_layout_and_defaults() {
    EXPECT_EQ(sizeof(neuro_task_ctx), 128U);
    EXPECT_EQ(sizeof(neuro_cpu_ctx), 128U);
    EXPECT_EQ(sizeof(neuro_bw_bucket), 128U);
    EXPECT_EQ(sizeof(neuro_lock_ctx), 64U);
    EXPECT_EQ(sizeof(neuro_sched_cfg), 400U);
    EXPECT_EQ(sizeof(neuro_aps_domain_state), 64U);

    neuro_sched_cfg cfg{};
    neuro_cfg_init_default(&cfg, 8, 2);
    EXPECT_EQ(cfg.version, NEURO_ABI_VERSION);
    EXPECT_EQ(cfg.flags, NEURO_CFG_F_ALL);
    // 8 核 * 50ms = 400ms => RT=100ms, Decode=160ms, Prefill=100ms, BE=40ms
    EXPECT_EQ(cfg.domain_budget_ns[0], 100000000ULL);
    EXPECT_EQ(cfg.domain_budget_ns[1], 160000000ULL);
    EXPECT_EQ(cfg.domain_budget_ns[2], 100000000ULL);
    EXPECT_EQ(cfg.domain_budget_ns[3], 40000000ULL);
    g_passed++;
}

void test_fixed_point_aging_and_debt_decay() {
    neuro_sched_cfg cfg{};
    neuro_cfg_init_default(&cfg, 8, 2);

    // 验证 RFC §3.1.2 数值行为示例 1: Tier-3 守规任务
    neuro_task_ctx be{};
    be.tier = NEURO_TIER_BEST_EFFORT;
    be.base_prio = cfg.base_prio[3]; // 150
    be.ready_since_ns = 0;

    // 刚入队
    EXPECT_EQ(neuro_calc_eff_prio(&be, &cfg, 0ULL), 150U);
    // 等待 40ms -> w_ms = (40_000_000 >> 20) = 38, age_boost = (38 * 2048) >> 10 = 76 => 226
    EXPECT_EQ(neuro_calc_eff_prio(&be, &cfg, 40000000ULL), 226U);
    EXPECT_TRUE((be.flags & NEURO_TF_STARVATION_RESCUE) == 0U);
    // 等待 80ms -> 触达红线, 跃升至 rescue_prio = 880 (< Tier-0 900)
    EXPECT_EQ(neuro_calc_eff_prio(&be, &cfg, 80000000ULL), 880U);
    EXPECT_TRUE((be.flags & NEURO_TF_STARVATION_RESCUE) != 0U);

    // 验证 RFC §3.1.2 数值行为示例 2: Tier-2 流氓超支任务
    neuro_task_ctx pf{};
    pf.tier = NEURO_TIER_AI_PREFILL;
    pf.base_prio = cfg.base_prio[2]; // 400
    pf.ready_since_ns = 100000000ULL;
    pf.last_run_at_ns = 100000000ULL;
    pf.debt_ns = 32000000ULL; // 32ms -> d_ms = 30, debt_pen = (30 * 4096) >> 10 = 120 => 280
    EXPECT_EQ(neuro_calc_eff_prio(&pf, &cfg, 100000000ULL), 280U);
    // 有 debt 时即使等待 100ms 也不触发饥饿救济
    EXPECT_TRUE((pf.flags & NEURO_TF_STARVATION_RESCUE) == 0U);

    // 债务半衰期测试：经过 2^24 ns (16,777,216 ns) 债务右移 1 位减半
    neuro_calc_eff_prio(&pf, &cfg, 100000000ULL + (1ULL << 24));
    EXPECT_EQ(pf.debt_ns, 16000000ULL);
    g_passed++;
}

void test_vtime_key_monotonicity() {
    uint64_t k_hi_early = neuro_encode_vtime_key(900, 1000000ULL);
    uint64_t k_hi_late  = neuro_encode_vtime_key(900, 2000000ULL);
    uint64_t k_lo_early = neuro_encode_vtime_key(650, 1000000ULL);
    uint64_t k_max_prio = neuro_encode_vtime_key(1023, 0ULL);
    uint64_t k_min_prio = neuro_encode_vtime_key(0, 999999999999ULL);

    EXPECT_TRUE(k_hi_early < k_hi_late);   // 同级 FIFO
    EXPECT_TRUE(k_hi_late < k_lo_early);   // 高优严格先出队
    EXPECT_TRUE(k_max_prio < k_min_prio);
    EXPECT_TRUE(k_min_prio < (1ULL << 58)); // 严格 < 2^58，永不回绕
    g_passed++;
}

void test_bw_token_bucket_hysteresis() {
    neuro_sched_cfg cfg{};
    neuro_cfg_init_default(&cfg, 8, 2);
    neuro_bw_bucket b{};
    neuro_bw_bucket_init(&b, &cfg, 0, 0ULL);

    // 压力分级检查 (RFC §5.2)
    EXPECT_EQ(neuro_bw_calc_refill_rate(&b, &cfg, 0), 16384ULL);
    EXPECT_EQ(neuro_bw_calc_refill_rate(&b, &cfg, 2), 8192ULL);
    EXPECT_EQ(neuro_bw_calc_refill_rate(&b, &cfg, 4), 4096ULL);
    EXPECT_EQ(neuro_bw_calc_refill_rate(&b, &cfg, 6), 1024ULL);

    // 高压下消耗令牌跌穿下水位 (8192) -> 进入 THROTTLED
    b.active_rt_cnt = 1;
    b.active_decode_cnt = 4; // P_load = 6 (Level 3, refill = 1024/ms)
    b.tokens = 5000ULL;
    EXPECT_EQ(neuro_bw_step_state(&b, &cfg, 1000000ULL), -1);
    EXPECT_EQ(b.bw_state, static_cast<uint32_t>(NEURO_BW_THROTTLED));

    // 迟滞区保护：令牌涨到 16000 (< unthrottle_high_wm 24576) 仍保持 THROTTLED
    b.tokens = 16000ULL;
    b.last_refill_ns = 2000000ULL;
    EXPECT_EQ(neuro_bw_step_state(&b, &cfg, 2000000ULL), 0);
    EXPECT_EQ(b.bw_state, static_cast<uint32_t>(NEURO_BW_THROTTLED));

    // 令牌恢复至 >= 24576 -> 解除节流返回 1
    b.tokens = 25000ULL;
    EXPECT_EQ(neuro_bw_step_state(&b, &cfg, 3000000ULL), 1);
    EXPECT_EQ(b.bw_state, static_cast<uint32_t>(NEURO_BW_NORMAL));
    g_passed++;
}

void test_pip_nested_unlock_cycle_and_depth_cap() {
    neurosim::PipTestEnv env;
    neuro_cfg_init_default(&env.cfg, 8, 2);
    env.tasks.resize(15);
    env.locks.resize(15);
    for (uint32_t i = 1; i < 15; ++i) {
        env.tasks[i].pid = i;
        env.tasks[i].tier = NEURO_TIER_BEST_EFFORT;
        env.tasks[i].base_prio = 150;
        env.tasks[i].eff_prio = 150;
        env.locks[i].lock_id = i;
    }

    // 1. 嵌套双锁恢复测试：Task 1 (BE=150) 持有 Lock 1 & Lock 2
    //    Task 2 (Decode=650) 等 Lock 1; Task 3 (RT=900) 等 Lock 2
    env.tasks[2].tier = NEURO_TIER_AI_DECODE;
    env.tasks[2].base_prio = 650;
    env.tasks[2].eff_prio = 650;
    env.tasks[3].tier = NEURO_TIER_RT_CRITICAL;
    env.tasks[3].base_prio = 900;
    env.tasks[3].eff_prio = 900;

    env.locks[1].owner_pid = 1;
    env.locks[2].owner_pid = 1;
    env.tasks[1].held_locks[0] = 1;
    env.tasks[1].held_locks[1] = 2;
    env.tasks[1].held_lock_cnt = 2;

    EXPECT_EQ(env.pip_boost_chain(2, 1, 1000ULL), 0);
    EXPECT_EQ(env.tasks[1].eff_prio, 650U);
    EXPECT_EQ(env.pip_boost_chain(3, 2, 2000ULL), 0);
    EXPECT_EQ(env.tasks[1].eff_prio, 900U);
    // Partition Inheritance 必须指向 Tier-0 (RT)
    EXPECT_TRUE((env.tasks[1].flags & NEURO_TF_PIP_BILLING) != 0U);
    EXPECT_EQ((env.tasks[1].flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT, 0U);

    // 释放 Lock 2：必须精确回落至剩余锁 Lock 1 的继承优先级 650，且 Partition Inheritance 计费域精准回退至 Tier-1 (Decode) [P0-06]！
    env.pip_on_unlock(1, 2, 3000ULL);
    EXPECT_EQ(env.tasks[1].held_lock_cnt, 1U);
    EXPECT_EQ(env.tasks[1].pip_prio, 650U);
    EXPECT_EQ(env.tasks[1].eff_prio, 650U);
    EXPECT_TRUE((env.tasks[1].flags & NEURO_TF_PIP_BILLING) != 0U);
    EXPECT_EQ((env.tasks[1].flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT, 1U);

    // 再释放 Lock 1：彻底恢复为原始优先级 150 并清除 PIP_BILLING
    env.pip_on_unlock(1, 1, 4000ULL);
    EXPECT_EQ(env.tasks[1].held_lock_cnt, 0U);
    EXPECT_EQ(env.tasks[1].pip_prio, 0U);
    EXPECT_EQ(env.tasks[1].eff_prio, 150U);
    EXPECT_TRUE((env.tasks[1].flags & NEURO_TF_PIP_BILLING) == 0U);

    // 2. 环路死锁检测测试：T4 等 L4 (被 T5 持有)，T5 等 L5 (被 T4 持有)
    env.locks[4].owner_pid = 5;
    env.locks[5].owner_pid = 4;
    env.tasks[5].blocked_on_lock_id = 5;
    EXPECT_EQ(env.pip_boost_chain(4, 4, 5000ULL), -1);
    EXPECT_EQ(env.deadlock_cnt, 1ULL);
    EXPECT_TRUE((env.locks[5].flags & NEURO_LF_DEADLOCK_DETECTED) != 0U);

    // 3. 超长链 (深度 10 > D_max=8) 有界截断测试
    for (uint32_t k = 6; k <= 13; ++k) {
        env.locks[k].owner_pid = k + 1;
        env.tasks[k].blocked_on_lock_id = k;
        env.tasks[k].pip_prio = 0;
    }
    env.tasks[6].eff_prio = 950;
    env.tasks[6].tier = NEURO_TIER_RT_CRITICAL;
    env.tasks[14].blocked_on_lock_id = 14;
    env.locks[14].owner_pid = 14;
    EXPECT_EQ(env.pip_boost_chain(6, 6, 6000ULL), 0);
    EXPECT_EQ(env.depth_capped_cnt, 1ULL);
    EXPECT_TRUE((env.locks[6].flags & NEURO_LF_DEPTH_CAPPED) != 0U);
    g_passed++;
}

void test_all_policies_on_ai_rt_mixed() {
    neurosim::SimConfig cfg;
    cfg.scenario = "ai_rt_mixed";
    cfg.nr_cpus = 8;
    cfg.nr_llcs = 2;
    cfg.seed = 42;
    cfg.duration_ms = 1000;

    cfg.policy = neurosim::PolicyType::kEevdf;
    auto res_eevdf = neurosim::SchedulerEngine(cfg).run();

    cfg.policy = neurosim::PolicyType::kStaticPrio;
    auto res_static = neurosim::SchedulerEngine(cfg).run();

    cfg.policy = neurosim::PolicyType::kFifo;
    auto res_fifo = neurosim::SchedulerEngine(cfg).run();

    cfg.policy = neurosim::PolicyType::kNeuroSchedRt;
    cfg.neuro_flags = NEURO_CFG_F_ALL;
    auto res_neuro = neurosim::SchedulerEngine(cfg).run();

    EXPECT_EQ(res_neuro.unfinished_starved_tasks, 0ULL);
    EXPECT_EQ(res_neuro.deadlocks_detected, 0ULL);
    EXPECT_TRUE(res_neuro.pip_boosts > 0ULL);
    EXPECT_TRUE(res_neuro.bw_throttle_enters > 0ULL);
    EXPECT_TRUE(res_neuro.smt_isolated_picks > 0ULL);

    // 验证 NeuroSched-RT 的 RT 与 Decode P99 显著优于 EEVDF
    EXPECT_TRUE(res_neuro.tiers[0].response.p99_ms < res_eevdf.tiers[0].response.p99_ms);
    EXPECT_TRUE(res_neuro.tiers[1].response.p99_ms < res_eevdf.tiers[1].response.p99_ms);
    EXPECT_TRUE(res_neuro.tiers[1].response.p99_ms < res_static.tiers[1].response.p99_ms);
    EXPECT_TRUE(res_fifo.total_tasks_completed > 0ULL);
    g_passed++;
}

void test_adversarial_starvation_zero_starve() {
    neurosim::SimConfig cfg;
    cfg.scenario = "adversarial_starvation";
    cfg.nr_cpus = 8;
    cfg.nr_llcs = 2;
    cfg.seed = 42;
    cfg.duration_ms = 1500;

    cfg.policy = neurosim::PolicyType::kStaticPrio;
    auto res_static = neurosim::SchedulerEngine(cfg).run();

    cfg.policy = neurosim::PolicyType::kNeuroSchedRt;
    cfg.neuro_flags = NEURO_CFG_F_ALL;
    auto res_neuro = neurosim::SchedulerEngine(cfg).run();

    // NeuroSched-RT 必须触发 APS Bankruptcy 熔断，保证所有 BE 守规任务零饥饿完成且杜绝流氓救援/迁移风暴 [P0-11/P1-QA-04]
    EXPECT_TRUE(res_neuro.aps_bankruptcies > 0ULL);
    EXPECT_EQ(res_neuro.tiers[NEURO_TIER_BEST_EFFORT].unfinished, 0ULL);
    EXPECT_TRUE(res_neuro.tiers[NEURO_TIER_BEST_EFFORT].queue_wait.max_ms <
                res_static.tiers[NEURO_TIER_BEST_EFFORT].queue_wait.max_ms);
    EXPECT_TRUE(res_neuro.starvation_rescues < 250ULL);
    EXPECT_TRUE(res_neuro.total_migrations < 4000ULL);
    g_passed++;
}

void test_adversarial_pingpong_anti_migration() {
    neurosim::SimConfig cfg;
    cfg.scenario = "adversarial_pingpong";
    cfg.nr_cpus = 8;
    cfg.nr_llcs = 2;
    cfg.seed = 42;
    cfg.duration_ms = 1200;
    cfg.policy = neurosim::PolicyType::kNeuroSchedRt;

    cfg.neuro_flags = NEURO_CFG_F_ALL;
    auto res_on = neurosim::SchedulerEngine(cfg).run();

    cfg.neuro_flags = NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_ANTI_PINGPONG;
    auto res_off = neurosim::SchedulerEngine(cfg).run();

    EXPECT_TRUE(res_on.mig_blocked_cooldown > 0ULL);
    EXPECT_TRUE(res_on.total_migrations <= res_off.total_migrations);
    g_passed++;
}

void test_stress_10k_stability() {
    neurosim::SimConfig cfg;
    cfg.scenario = "stress_10k";
    cfg.policy = neurosim::PolicyType::kNeuroSchedRt;
    cfg.nr_cpus = 8;
    cfg.nr_llcs = 2;
    cfg.seed = 2026;
    cfg.neuro_flags = NEURO_CFG_F_ALL;

    auto res = neurosim::SchedulerEngine(cfg).run();
    EXPECT_TRUE(res.total_tasks_generated >= 10000ULL);
    EXPECT_EQ(res.unfinished_starved_tasks, 0ULL);
    EXPECT_EQ(res.deadlocks_detected, 0ULL);
    EXPECT_TRUE(res.tiers[0].response.p99_ms < 5.0);
    g_passed++;
}

void test_single_core_and_fuzz_boundaries() {
    // [P1-11] 单核精确 RTA 退化边界 (--cpus 1 --llcs 1)
    neurosim::SimConfig cfg;
    cfg.scenario = "ai_rt_mixed";
    cfg.policy = neurosim::PolicyType::kNeuroSchedRt;
    cfg.nr_cpus = 1;
    cfg.nr_llcs = 1;
    cfg.seed = 42;
    cfg.duration_ms = 500;
    auto res_1c = neurosim::SchedulerEngine(cfg).run();
    EXPECT_TRUE(res_1c.total_tasks_generated > 0ULL);
    EXPECT_EQ(res_1c.deadlocks_detected, 0ULL);

    // 全关消融 (--flags 0x00) 鲁棒性验证
    cfg.nr_cpus = 8;
    cfg.nr_llcs = 2;
    cfg.neuro_flags = 0x00U;
    auto res_00 = neurosim::SchedulerEngine(cfg).run();
    EXPECT_EQ(res_00.unfinished_starved_tasks, 0ULL);
    EXPECT_EQ(res_00.deadlocks_detected, 0ULL);

    // [P0-11] 纯批处理 batch 场景零误杀 Bankruptcy，Prefill P99 收敛且吞吐高
    cfg.scenario = "batch";
    cfg.neuro_flags = NEURO_CFG_F_ALL;
    cfg.duration_ms = 1200;
    auto res_batch = neurosim::SchedulerEngine(cfg).run();
    EXPECT_EQ(res_batch.unfinished_starved_tasks, 0ULL);
    EXPECT_EQ(res_batch.aps_bankruptcies, 0ULL);
    EXPECT_TRUE(res_batch.tiers[NEURO_TIER_AI_PREFILL].response.p99_ms < 55.0);
    g_passed++;
}

void test_high_core_zero_lost_tasks_and_sat_sub() {
    // [P0-QA-01] 高核突发与带宽解限流重入回归：32c4l chat_stream & 16c4l burst_spike 必须 100% 完成零滞留
    {
        neurosim::SimConfig cfg;
        cfg.scenario = "chat_stream";
        cfg.policy = neurosim::PolicyType::kNeuroSchedRt;
        cfg.nr_cpus = 32;
        cfg.nr_llcs = 4;
        cfg.seed = 42;
        cfg.duration_ms = 2000;
        auto res = neurosim::SchedulerEngine(cfg).run();
        EXPECT_EQ(res.unfinished_starved_tasks, 0ULL);
        EXPECT_EQ(res.deadlocks_detected, 0ULL);
    }
    {
        neurosim::SimConfig cfg;
        cfg.scenario = "burst_spike";
        cfg.policy = neurosim::PolicyType::kNeuroSchedRt;
        cfg.nr_cpus = 16;
        cfg.nr_llcs = 4;
        cfg.seed = 42;
        cfg.duration_ms = 2000;
        auto res = neurosim::SchedulerEngine(cfg).run();
        EXPECT_EQ(res.unfinished_starved_tasks, 0ULL);
        EXPECT_EQ(res.deadlocks_detected, 0ULL);
    }
    // [P0-QA-02] 极小时长饱和减法回归：即使以库 API 传入极短 duration_ms 也绝不发生无符号下溢死循环/幽灵任务
    for (const char* sc : {"batch", "ai_rt_mixed", "adversarial_starvation", "stress_10k"}) {
        auto wb = neurosim::generate_workload(sc, 8, 2, 42, 10);
        for (const auto& t : wb.tasks) {
            EXPECT_TRUE(t.arrival_ns <= 10ULL * 1000000ULL);
        }
    }
    g_passed++;
}

} // namespace

int main() {
    test_abi_layout_and_defaults();
    test_fixed_point_aging_and_debt_decay();
    test_vtime_key_monotonicity();
    test_bw_token_bucket_hysteresis();
    test_pip_nested_unlock_cycle_and_depth_cap();
    test_all_policies_on_ai_rt_mixed();
    test_adversarial_starvation_zero_starve();
    test_adversarial_pingpong_anti_migration();
    test_stress_10k_stability();
    test_single_core_and_fuzz_boundaries();
    test_high_core_zero_lost_tasks_and_sat_sub();

    std::cout << "========================================\n"
              << "NeuroSched-RT C++20 SimCore Unit Tests\n"
              << "Passed: " << g_passed << ", Failed: " << g_failed << "\n"
              << "========================================\n";
    return (g_failed == 0) ? 0 : 1;
}
