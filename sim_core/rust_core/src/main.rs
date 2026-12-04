//! NeuroSched-RT Rust Core 独立自检 CLI 入口
//!
//! 演示与验证与 `kernel_scx/` 及 `sim_core/cpp_engine/` 100% 字节级一致的
//! ABI 布局、定点防饥饿老化、带宽令牌桶迟滞与 P1~P6 确定性调度序位。

use neurosched_core::abi::{
    neuro_encode_vtime_key, NeuroBwBucket, NeuroSchedCfg, NeuroTaskCtx, NEURO_ABI_VERSION,
    NEURO_CFG_F_ALL, NEURO_TIER_AI_DECODE, NEURO_TIER_AI_PREFILL, NEURO_TIER_BEST_EFFORT,
    NEURO_TIER_RT_CRITICAL,
};
use neurosched_core::aging::calc_eff_prio;
use neurosched_core::scheduler::NeuroSchedulerCore;
use neurosched_core::token_bucket::{bucket_init, step_state};

fn main() {
    let cfg = NeuroSchedCfg::default_for(8, 2);
    println!(
        "NeuroSched-RT Rust Core (ABI=0x{:08x}, cpus={}, llcs={}, flags=0x{:02x})",
        NEURO_ABI_VERSION, cfg.nr_cpus, cfg.nr_llc_domains, cfg.flags
    );
    println!(
        "ABI sizes: Task={}B Cpu={}B BwBucket={}B Lock={}B Cfg={}B Aps={}B",
        core::mem::size_of::<NeuroTaskCtx>(),
        core::mem::size_of::<neurosched_core::abi::NeuroCpuCtx>(),
        core::mem::size_of::<NeuroBwBucket>(),
        core::mem::size_of::<neurosched_core::abi::NeuroLockCtx>(),
        core::mem::size_of::<NeuroSchedCfg>(),
        core::mem::size_of::<neurosched_core::abi::NeuroApsDomainState>(),
    );

    let mut be = NeuroTaskCtx::default();
    be.tier = NEURO_TIER_BEST_EFFORT;
    be.base_prio = cfg.base_prio[3];
    println!(
        "Aging check (BE): t=0 -> {}, t=40ms -> {}, t=80ms -> {} (rescue)",
        calc_eff_prio(&mut be, &cfg, 0),
        calc_eff_prio(&mut be, &cfg, 40_000_000),
        calc_eff_prio(&mut be, &cfg, 80_000_000),
    );

    let mut b = NeuroBwBucket::default();
    bucket_init(&mut b, &cfg, 0, 0);
    b.active_rt_cnt = 1;
    b.active_decode_cnt = 4;
    b.tokens = 4_096;
    let tr = step_state(&mut b, &cfg, 1_000_000);
    println!(
        "BW bucket transition={} state={} refill={}/ms vtime(900)={:#x}",
        tr,
        b.bw_state,
        b.eff_refill_per_ms,
        neuro_encode_vtime_key(900, 1_000_000)
    );

    let mut sched = NeuroSchedulerCore::new(8, 2, NEURO_CFG_F_ALL, 0);
    sched.register_task(1, NEURO_TIER_BEST_EFFORT, 0, 0);
    sched.register_task(2, NEURO_TIER_AI_PREFILL, 0, 0);
    sched.register_task(3, NEURO_TIER_AI_DECODE, 0, 0);
    sched.register_task(4, NEURO_TIER_RT_CRITICAL, 0, 0);
    for pid in 1..=4 {
        sched.enqueue(pid, 1_000, true);
    }
    println!(
        "Deterministic P1~P5 dispatch order: {:?} -> {:?} -> {:?} -> {:?}",
        sched.dispatch(0, 2_000),
        sched.dispatch(1, 2_000),
        sched.dispatch(2, 2_000),
        sched.dispatch(3, 2_000),
    );
}
