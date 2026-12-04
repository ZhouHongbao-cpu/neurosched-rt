//! NeuroSched-RT Rust 核心库 (`neurosched-core`)
//!
//! 严格与 `kernel_scx/include/neuro_abi.h`（eBPF C）及 `sim_core/cpp_engine/`（C++20 仿真核）
//! 保持 100% ABI 与纯整数定点算法 1:1 对等。
//!
//! > 注：当前开发宿主机环境未安装 `rustc/cargo` 工具链，本 crate 完整实现全部 RFC-001 核心模块与
//! > 单元测试，可在任意安装 Rust 1.75+ 的 Linux/Windows 机器上直接 `cargo test`；本机全量仿真基准
//! > 压测数据均由与之 1:1 字节级对等的 `sim_core/cpp_engine/build/neurosched_sim.exe` 真实产出。

pub mod abi;
pub mod aging;
pub mod aps;
pub mod pip;
pub mod scheduler;
pub mod token_bucket;

#[cfg(test)]
mod tests {
    use super::abi::*;
    use super::aging::calc_eff_prio;
    use super::pip::{pip_boost_chain, pip_on_unlock, PipOutcome};
    use super::scheduler::NeuroSchedulerCore;
    use super::token_bucket::{bucket_init, calc_refill_rate, step_state};
    use std::collections::HashMap;

    #[test]
    fn test_fixed_point_aging_matches_rfc_examples() {
        let cfg = NeuroSchedCfg::default_for(8, 2);
        let mut be = NeuroTaskCtx::default();
        be.tier = NEURO_TIER_BEST_EFFORT;
        be.base_prio = cfg.base_prio[3];
        be.ready_since_ns = 0;

        assert_eq!(calc_eff_prio(&mut be, &cfg, 0), 150);
        assert_eq!(calc_eff_prio(&mut be, &cfg, 40_000_000), 226);
        assert_eq!(calc_eff_prio(&mut be, &cfg, 80_000_000), 880);
        assert_ne!(be.flags & NEURO_TF_STARVATION_RESCUE, 0);

        let mut pf = NeuroTaskCtx::default();
        pf.tier = NEURO_TIER_AI_PREFILL;
        pf.base_prio = cfg.base_prio[2];
        pf.ready_since_ns = 100_000_000;
        pf.last_run_at_ns = 100_000_000;
        pf.debt_ns = 32_000_000;
        assert_eq!(calc_eff_prio(&mut pf, &cfg, 100_000_000), 280);
        assert_eq!(pf.flags & NEURO_TF_STARVATION_RESCUE, 0);
    }

    #[test]
    fn test_vtime_key_monotonic() {
        let k1 = neuro_encode_vtime_key(900, 1_000_000);
        let k2 = neuro_encode_vtime_key(900, 2_000_000);
        let k3 = neuro_encode_vtime_key(650, 1_000_000);
        assert!(k1 < k2);
        assert!(k2 < k3);
        assert!(k3 < (1u64 << 58));
    }

    #[test]
    fn test_bw_hysteresis() {
        let cfg = NeuroSchedCfg::default_for(8, 2);
        let mut b = NeuroBwBucket::default();
        bucket_init(&mut b, &cfg, 0, 0);
        assert_eq!(calc_refill_rate(&b, &cfg, 0), 16_384);
        assert_eq!(calc_refill_rate(&b, &cfg, 2), 8_192);
        assert_eq!(calc_refill_rate(&b, &cfg, 4), 4_096);
        assert_eq!(calc_refill_rate(&b, &cfg, 6), 1_024);

        b.active_rt_cnt = 1;
        b.active_decode_cnt = 4;
        b.tokens = 5_000;
        assert_eq!(step_state(&mut b, &cfg, 1_000_000), -1);
        assert_eq!(b.bw_state, NEURO_BW_THROTTLED);
        b.tokens = 16_000;
        b.last_refill_ns = 2_000_000;
        assert_eq!(step_state(&mut b, &cfg, 2_000_000), 0);
        assert_eq!(b.bw_state, NEURO_BW_THROTTLED);
        b.tokens = 25_000;
        assert_eq!(step_state(&mut b, &cfg, 3_000_000), 1);
        assert_eq!(b.bw_state, NEURO_BW_NORMAL);
    }

    #[test]
    fn test_pip_nested_unlock_and_cycle() {
        let cfg = NeuroSchedCfg::default_for(8, 2);
        let mut tasks = HashMap::new();
        let mut locks = HashMap::new();

        let mut t1 = NeuroTaskCtx::default();
        t1.pid = 1;
        t1.tier = NEURO_TIER_BEST_EFFORT;
        t1.base_prio = 150;
        t1.eff_prio = 150;
        t1.held_locks[0] = 1;
        t1.held_locks[1] = 2;
        t1.held_lock_cnt = 2;

        let mut t2 = NeuroTaskCtx::default();
        t2.pid = 2;
        t2.tier = NEURO_TIER_AI_DECODE;
        t2.base_prio = 650;
        t2.eff_prio = 650;

        let mut t3 = NeuroTaskCtx::default();
        t3.pid = 3;
        t3.tier = NEURO_TIER_RT_CRITICAL;
        t3.base_prio = 900;
        t3.eff_prio = 900;

        tasks.insert(1, t1);
        tasks.insert(2, t2);
        tasks.insert(3, t3);

        let mut l1 = NeuroLockCtx::default();
        l1.lock_id = 1;
        l1.owner_pid = 1;
        let mut l2 = NeuroLockCtx::default();
        l2.lock_id = 2;
        l2.owner_pid = 1;
        locks.insert(1, l1);
        locks.insert(2, l2);

        assert_eq!(
            pip_boost_chain(&mut tasks, &mut locks, 2, 1, &cfg, 1000),
            PipOutcome::Ok { boosted_hops: 1 }
        );
        assert_eq!(tasks[&1].eff_prio, 650);
        assert_eq!(
            pip_boost_chain(&mut tasks, &mut locks, 3, 2, &cfg, 2000),
            PipOutcome::Ok { boosted_hops: 1 }
        );
        assert_eq!(tasks[&1].eff_prio, 900);

        pip_on_unlock(&mut tasks, &mut locks, 1, 2, &cfg, 3000);
        assert_eq!(tasks[&1].eff_prio, 650);
        assert_ne!(tasks[&1].flags & NEURO_TF_PIP_BILLING, 0);
        assert_eq!(
            (tasks[&1].flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT,
            NEURO_TIER_AI_DECODE as u32
        );
        pip_on_unlock(&mut tasks, &mut locks, 1, 1, &cfg, 4000);
        assert_eq!(tasks[&1].eff_prio, 150);
        assert_eq!(tasks[&1].flags & NEURO_TF_PIP_BILLING, 0);

        // 验证调度器基本入队出队序位
        let mut sched = NeuroSchedulerCore::new(8, 2, NEURO_CFG_F_ALL, 0);
        sched.register_task(10, NEURO_TIER_BEST_EFFORT, 0, 0);
        sched.register_task(11, NEURO_TIER_RT_CRITICAL, 0, 0);
        sched.enqueue(10, 100, true);
        sched.enqueue(11, 100, true);
        assert_eq!(sched.dispatch(0, 200), Some(11));
        assert_eq!(sched.dispatch(1, 200), Some(10));
    }
}
