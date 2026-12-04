//! NeuroSched-RT Rust Core ABI 镜像 (RFC-001 v1.1-frozen §7.1 & §7.3)
//!
//! 与 `kernel_scx/include/neuro_abi.h` 及 `sim_core/cpp_engine/` 保持 100% 字节级一致。
//! 全部采用 `#[repr(C)]` 与自然对齐、零隐式填充，并内建编译期 `const` 尺寸断言。

#![allow(dead_code)]

use core::mem::size_of;

pub const NEURO_ABI_VERSION: u32 = 0x0001_0000;
pub const NEURO_MAX_TIERS: usize = 4;
pub const NEURO_MAX_HELD_LOCKS: usize = 8;
pub const NEURO_PIP_MAX_DEPTH: usize = 8;
pub const NEURO_MAX_LLC_DOMAINS: usize = 16;
pub const NEURO_MAX_CPUS: usize = 256;
pub const NEURO_PRIO_MAX: u16 = 1023;
pub const NEURO_STEAL_MAX_PROBES: usize = 4;

/* ---- 四级异构任务域枚举 ---- */
pub const NEURO_TIER_RT_CRITICAL: u8 = 0;
pub const NEURO_TIER_AI_DECODE: u8 = 1;
pub const NEURO_TIER_AI_PREFILL: u8 = 2;
pub const NEURO_TIER_BEST_EFFORT: u8 = 3;

/* ---- 任务状态枚举 ---- */
pub const NEURO_TS_CREATED: u8 = 0;
pub const NEURO_TS_QUEUED: u8 = 1;
pub const NEURO_TS_RUNNING: u8 = 2;
pub const NEURO_TS_BLOCKED_LOCK: u8 = 3;
pub const NEURO_TS_BLOCKED_IO: u8 = 4;
pub const NEURO_TS_EXITED: u8 = 5;

/* ---- 带宽令牌桶状态 ---- */
pub const NEURO_BW_NORMAL: u32 = 0;
pub const NEURO_BW_THROTTLED: u32 = 1;

/* ---- 受管共享锁分类 ---- */
pub const NEURO_LOCK_GENERIC: u8 = 0;
pub const NEURO_LOCK_KV_CACHE: u8 = 1;
pub const NEURO_LOCK_GPU_QUEUE: u8 = 2;
pub const NEURO_LOCK_IPC_RING: u8 = 3;

/* ---- neuro_task_ctx.flags 位定义 ---- */
pub const NEURO_TF_EXPLICIT_TIER: u32 = 1 << 0;
pub const NEURO_TF_STARVATION_RESCUE: u32 = 1 << 1;
pub const NEURO_TF_PIP_BOOSTED: u32 = 1 << 2;
pub const NEURO_TF_BW_THROTTLED: u32 = 1 << 3;
pub const NEURO_TF_APS_PENALIZED: u32 = 1 << 4;
pub const NEURO_TF_PINNED_CPU: u32 = 1 << 5;
pub const NEURO_TF_BANKRUPT: u32 = 1 << 6;
pub const NEURO_TF_PIP_BILLING: u32 = 1 << 7;
pub const NEURO_TF_PIP_TIER_SHIFT: u32 = 8;
pub const NEURO_TF_PIP_TIER_MASK: u32 = 3 << NEURO_TF_PIP_TIER_SHIFT;

/* ---- neuro_lock_ctx.flags 位定义 (RFC-001 v1.1-frozen 零破坏 64B ABI) ---- */
pub const NEURO_LF_DEADLOCK_DETECTED: u16 = 1 << 0;
pub const NEURO_LF_DEPTH_CAPPED: u16 = 1 << 1;
pub const NEURO_LF_INHERITED_VALID: u16 = 1 << 2;
pub const NEURO_LF_INHERITED_TIER_SHIFT: u16 = 8;
pub const NEURO_LF_INHERITED_TIER_MASK: u16 = 3 << NEURO_LF_INHERITED_TIER_SHIFT;

pub const NEURO_DFL_STEAL_COOLDOWN_NS: u64 = 500_000;

#[inline]
pub fn neuro_lock_set_inherited_tier(lctx: &mut NeuroLockCtx, tier: u8) {
    lctx.flags = (lctx.flags & !NEURO_LF_INHERITED_TIER_MASK)
        | (((tier as u16) & 3) << NEURO_LF_INHERITED_TIER_SHIFT)
        | NEURO_LF_INHERITED_VALID;
}

#[inline]
pub fn neuro_lock_clear_inherited_tier(lctx: &mut NeuroLockCtx) {
    lctx.flags &= !(NEURO_LF_INHERITED_TIER_MASK | NEURO_LF_INHERITED_VALID);
}

#[inline]
pub const fn neuro_lock_get_inherited_tier(lctx: &NeuroLockCtx) -> u8 {
    ((lctx.flags & NEURO_LF_INHERITED_TIER_MASK) >> NEURO_LF_INHERITED_TIER_SHIFT) as u8
}

/* ---- neuro_sched_cfg.flags 7 位特性消融开关 ---- */
pub const NEURO_CFG_F_ENABLE_APS: u32 = 1 << 0;
pub const NEURO_CFG_F_ENABLE_PIP: u32 = 1 << 1;
pub const NEURO_CFG_F_ENABLE_BW_TB: u32 = 1 << 2;
pub const NEURO_CFG_F_ENABLE_ANTI_PINGPONG: u32 = 1 << 3;
pub const NEURO_CFG_F_ENABLE_AGING_RESCUE: u32 = 1 << 4;
pub const NEURO_CFG_F_ENABLE_SMT_ISOLATION: u32 = 1 << 5;
pub const NEURO_CFG_F_ENABLE_CPUPERF: u32 = 1 << 6;
pub const NEURO_CFG_F_ALL: u32 = 0x7F;

/* ---- 自定义 DSQ ID 拓扑编码 ---- */
pub const NEURO_DSQ_RT_OVERFLOW: u64 = 0x100;
pub const NEURO_DSQ_RESCUE: u64 = 0x101;
pub const NEURO_DSQ_DECODE_BASE: u64 = 0x200;
pub const NEURO_DSQ_PREFILL_NORM_BASE: u64 = 0x300;
pub const NEURO_DSQ_PREFILL_THROT_BASE: u64 = 0x400;
pub const NEURO_DSQ_BE_FALLBACK: u64 = 0x500;

#[inline]
pub const fn neuro_dsq_decode_shared(llc: u32) -> u64 {
    NEURO_DSQ_DECODE_BASE + ((llc as u64) & 0x3F)
}

#[inline]
pub const fn neuro_dsq_prefill_normal(llc: u32) -> u64 {
    NEURO_DSQ_PREFILL_NORM_BASE + ((llc as u64) & 0x3F)
}

#[inline]
pub const fn neuro_dsq_prefill_throttled(llc: u32) -> u64 {
    NEURO_DSQ_PREFILL_THROT_BASE + ((llc as u64) & 0x3F)
}

/// 单调无损 `vtime_key` 编码 (RFC-001 §6.2, bit-for-bit 等价于 `neuro_abi.h`)
#[inline]
pub const fn neuro_encode_vtime_key(eff_prio: u16, enqueue_ts_ns: u64) -> u64 {
    let clamped_prio = if eff_prio > NEURO_PRIO_MAX {
        NEURO_PRIO_MAX as u64
    } else {
        eff_prio as u64
    };
    let inv_prio = (NEURO_PRIO_MAX as u64) - clamped_prio;
    let ts_tick = (enqueue_ts_ns >> 10) & ((1u64 << 48) - 1);
    (inv_prio << 48) | ts_tick
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroTaskCtx {
    pub pid: u32,
    pub tgid: u32,
    pub tier: u8,
    pub state: u8,
    pub held_lock_cnt: u8,
    pub llc_home: u8,
    pub base_prio: u16,
    pub eff_prio: u16,
    pub pip_prio: u16,
    pub last_cpu: u16,
    pub flags: u32,
    pub blocked_on_lock_id: u32,
    pub bw_weight_per_ms: u32,
    pub ready_since_ns: u64,
    pub last_run_at_ns: u64,
    pub last_mig_ns: u64,
    pub win_runtime_ns: u64,
    pub debt_ns: u64,
    pub slice_rem_ns: u64,
    pub vtime_key: u64,
    pub aps_epoch: u32,
    pub mig_count: u32,
    pub held_locks: [u32; NEURO_MAX_HELD_LOCKS],
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroCpuCtx {
    pub cpu_id: u32,
    pub llc_id: u32,
    pub curr_pid: u32,
    pub curr_tier: u8,
    pub is_idle: u8,
    pub curr_eff_prio: u16,
    pub nr_local_queued: u32,
    pub nr_active_rt: u32,
    pub nr_active_decode: u32,
    pub nr_active_prefill: u32,
    pub last_sched_ns: u64,
    pub last_steal_ns: u64,
    pub local_dispatch_cnt: u64,
    pub steal_success_cnt: u64,
    pub preempt_kick_cnt: u64,
    pub mig_blocked_cooldown_cnt: u64,
    pub domain_run_ns: [u64; NEURO_MAX_TIERS],
    pub rescue_cnt: u64,
    pub ctx_switch_cnt: u64,
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroBwBucket {
    pub llc_id: u32,
    pub bw_state: u32,
    pub tokens: u64,
    pub capacity: u64,
    pub base_refill_per_ms: u64,
    pub min_refill_per_ms: u64,
    pub throttle_low_wm: u64,
    pub unthrottle_high_wm: u64,
    pub last_refill_ns: u64,
    pub active_rt_cnt: u32,
    pub active_decode_cnt: u32,
    pub active_prefill_cnt: u32,
    pub max_throttled_conc: u32,
    pub throttle_enter_cnt: u64,
    pub throttle_duration_ns: u64,
    pub tokens_consumed_total: u64,
    pub last_throttle_ts_ns: u64,
    pub eff_refill_per_ms: u64,
    pub reserved: u64,
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroLockCtx {
    pub lock_id: u32,
    pub owner_pid: u32,
    pub top_waiter_pid: u32,
    pub inherited_prio: u16,
    pub waiter_cnt: u16,
    pub lock_class: u8,
    pub max_chain_depth_seen: u8,
    pub flags: u16,
    pub pip_boost_cnt: u32,
    pub acquire_ts_ns: u64,
    pub max_hold_ns: u64,
    pub total_contend_cnt: u64,
    pub total_wait_ns: u64,
    pub reserved: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct NeuroSchedCfg {
    pub version: u32,
    pub nr_cpus: u32,
    pub nr_llc_domains: u32,
    pub flags: u32,
    pub aps_window_ns: u64,
    pub min_granularity_ns: u64,
    pub rescue_slice_ns: u64,
    pub debt_decay_period_ns: u64,
    pub max_debt_ns: u64,
    pub cache_hot_ns: [u64; NEURO_MAX_TIERS],
    pub mig_cooldown_ns: u64,
    pub base_slice_ns: [u64; NEURO_MAX_TIERS],
    pub prefill_throttled_slice_ns: u64,
    pub starve_thresh_ns: [u64; NEURO_MAX_TIERS],
    pub domain_budget_ns: [u64; NEURO_MAX_TIERS],
    pub task_quota_ns: [u64; NEURO_MAX_TIERS],
    pub aps_share_permille: [u32; NEURO_MAX_TIERS],
    pub base_prio: [u16; NEURO_MAX_TIERS],
    pub prio_floor: [u16; NEURO_MAX_TIERS],
    pub prio_ceil: [u16; NEURO_MAX_TIERS],
    pub rescue_prio: u16,
    pub pip_max_depth: u16,
    pub mig_imbalance_thresh: u16,
    pub steal_max_probes: u16,
    pub age_rate_q10: [u32; NEURO_MAX_TIERS],
    pub max_age_boost: [u16; NEURO_MAX_TIERS],
    pub debt_pen_q10: [u32; NEURO_MAX_TIERS],
    pub max_debt_pen: [u16; NEURO_MAX_TIERS],
    pub bw_capacity: u64,
    pub bw_base_refill_per_ms: u64,
    pub bw_min_refill_per_ms: u64,
    pub bw_throttle_low_wm: u64,
    pub bw_unthrottle_high_wm: u64,
    pub bw_default_prefill_cost_per_ms: u32,
    pub bw_max_throttled_conc: u32,
    pub bw_pressure_lvl1: u32,
    pub bw_pressure_lvl2: u32,
    pub bw_pressure_lvl3: u32,
    pub reserved: u32,
    pub watchdog_timeout_ns: u64,
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroApsDomainState {
    pub win_start_ns: u64,
    pub aps_epoch: u32,
    pub over_budget_mask: u32,
    pub used_ns: [u64; NEURO_MAX_TIERS],
    pub queued_cnt: [u32; NEURO_MAX_TIERS],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroTierHint {
    pub tier: u8,
    pub llc_pref: u8,
    pub flags: u16,
    pub bw_weight_per_ms: u32,
    pub updated_ns: u64,
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroGlobalStats {
    pub nr_enqueues: u64,
    pub nr_dispatches: u64,
    pub nr_local_fast_paths: u64,
    pub nr_preempt_kicks: u64,
    pub nr_starvation_rescues: u64,
    pub nr_aps_bankruptcies: u64,
    pub nr_pip_boosts: u64,
    pub nr_pip_depth_capped: u64,
    pub nr_pip_deadlocks: u64,
    pub nr_bw_throttles: u64,
    pub nr_bw_unthrottle_kicks: u64,
    pub nr_smt_isolated_picks: u64,
    pub nr_mig_total: u64,
    pub nr_mig_blocked_cooldown: u64,
    pub nr_steal_success: u64,
    pub nr_fallback_global: u64,
}

impl NeuroSchedCfg {
    pub fn default_for(nr_cpus: u32, nr_llc_domains: u32) -> Self {
        let cpus = nr_cpus.clamp(1, NEURO_MAX_CPUS as u32);
        let llcs = nr_llc_domains.clamp(1, NEURO_MAX_LLC_DOMAINS as u32);
        let aps_win = 50_000_000u64;
        let shares = [250u32, 400, 250, 100];
        let mut budgets = [0u64; NEURO_MAX_TIERS];
        for d in 0..NEURO_MAX_TIERS {
            budgets[d] = ((cpus as u64) * aps_win * (shares[d] as u64)) / 1000;
        }
        Self {
            version: NEURO_ABI_VERSION,
            nr_cpus: cpus,
            nr_llc_domains: llcs,
            flags: NEURO_CFG_F_ALL,
            aps_window_ns: aps_win,
            min_granularity_ns: 200_000,
            rescue_slice_ns: 1_000_000,
            debt_decay_period_ns: 16_777_216,
            max_debt_ns: 100_000_000,
            cache_hot_ns: [1_000_000, 2_000_000, 4_000_000, 2_000_000],
            mig_cooldown_ns: 5_000_000,
            base_slice_ns: [1_000_000, 2_000_000, 4_000_000, 2_000_000],
            prefill_throttled_slice_ns: 1_500_000,
            starve_thresh_ns: [4_000_000, 10_000_000, 40_000_000, 80_000_000],
            domain_budget_ns: budgets,
            task_quota_ns: [12_500_000, 20_000_000, 20_000_000, 10_000_000],
            aps_share_permille: shares,
            base_prio: [900, 650, 400, 150],
            prio_floor: [800, 500, 250, 50],
            prio_ceil: [999, 849, 620, 380],
            rescue_prio: 880,
            pip_max_depth: NEURO_PIP_MAX_DEPTH as u16,
            mig_imbalance_thresh: 2,
            steal_max_probes: NEURO_STEAL_MAX_PROBES as u16,
            age_rate_q10: [4096, 8192, 3072, 2048],
            max_age_boost: [99, 199, 220, 230],
            debt_pen_q10: [2048, 2048, 4096, 4096],
            max_debt_pen: [100, 150, 150, 100],
            bw_capacity: 65_536,
            bw_base_refill_per_ms: 16_384,
            bw_min_refill_per_ms: 1_024,
            bw_throttle_low_wm: 8_192,
            bw_unthrottle_high_wm: 24_576,
            bw_default_prefill_cost_per_ms: 4_096,
            bw_max_throttled_conc: 1,
            bw_pressure_lvl1: 1,
            bw_pressure_lvl2: 3,
            bw_pressure_lvl3: 6,
            reserved: 0,
            watchdog_timeout_ns: 5_000_000_000,
        }
    }
}

/* ---- 编译期 ABI 尺寸强校验契约 (RFC-001 §7.3) ---- */
const _: () = {
    assert!(size_of::<NeuroTaskCtx>() == 128);
    assert!(size_of::<NeuroCpuCtx>() == 128);
    assert!(size_of::<NeuroBwBucket>() == 128);
    assert!(size_of::<NeuroLockCtx>() == 64);
    assert!(size_of::<NeuroSchedCfg>() == 400);
    assert!(size_of::<NeuroApsDomainState>() == 64);
    assert!(size_of::<NeuroTierHint>() == 16);
    assert!(size_of::<NeuroGlobalStats>() == 128);
};
