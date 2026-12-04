//! 零浮点 64 位整数定点化防饥饿老化与债务指数半衰模块 (RFC-001 §3.1)
//!
//! 与 `kernel_scx/include/neuro_abi.h` 中 `neuro_calc_eff_prio_ex()` 保持 bit-for-bit 完全一致。

use crate::abi::{
    NeuroSchedCfg, NeuroTaskCtx, NEURO_CFG_F_ENABLE_AGING_RESCUE, NEURO_CFG_F_ENABLE_APS,
    NEURO_CFG_F_ENABLE_PIP, NEURO_PRIO_MAX, NEURO_TF_APS_PENALIZED, NEURO_TF_BANKRUPT,
    NEURO_TF_STARVATION_RESCUE, NEURO_TIER_AI_DECODE,
};

pub fn calc_eff_prio_ex(
    t: &mut NeuroTaskCtx,
    cfg: &NeuroSchedCfg,
    now_ns: u64,
    apply_debt_decay: bool,
) -> u16 {
    let d = (t.tier & 3) as usize;
    let wait_ns = now_ns.saturating_sub(t.ready_since_ns);
    let w_ms = (wait_ns >> 20).min(65_535);

    // 1. 老化增益 (Q10 定点)
    let age_boost: u32 = if (cfg.flags & NEURO_CFG_F_ENABLE_AGING_RESCUE) != 0 {
        let raw_boost = (w_ms * (cfg.age_rate_q10[d] as u64)) >> 10;
        raw_boost.min(cfg.max_age_boost[d] as u64) as u32
    } else {
        0
    };

    // 2. 债务自然半衰 (纯右移 >> 24，零除法)
    if apply_debt_decay && t.debt_ns > 0 {
        let idle_ns = now_ns.saturating_sub(t.last_run_at_ns);
        if idle_ns >= cfg.debt_decay_period_ns {
            let decay_steps = (idle_ns >> 24).min(16);
            t.debt_ns >>= decay_steps;
            if t.debt_ns == 0 {
                t.flags &= !(NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT);
            }
        }
    }

    // 3. 流氓债务惩罚
    let debt_pen: u32 = if (cfg.flags & NEURO_CFG_F_ENABLE_APS) != 0 && t.debt_ns > 0 {
        let d_ms = (t.debt_ns >> 20).min(65_535);
        let raw_pen = (d_ms * (cfg.debt_pen_q10[d] as u64)) >> 10;
        raw_pen.min(cfg.max_debt_pen[d] as u64) as u32
    } else {
        0
    };

    // 4. 饱和加减并钳制于 [prio_floor, prio_ceil]
    let raw = (t.base_prio as u32) + age_boost;
    let eff_base = raw
        .saturating_sub(debt_pen)
        .max(cfg.prio_floor[d] as u32)
        .min(cfg.prio_ceil[d] as u32);

    // 5. 防饥饿逃逸判定 (仅 Tier-1/2/3 且 debt_ns == 0)
    let mut eff_aged = eff_base;
    if (cfg.flags & NEURO_CFG_F_ENABLE_AGING_RESCUE) != 0
        && t.tier >= NEURO_TIER_AI_DECODE
        && wait_ns >= cfg.starve_thresh_ns[d]
        && t.debt_ns == 0
    {
        t.flags |= NEURO_TF_STARVATION_RESCUE;
        if (cfg.rescue_prio as u32) > eff_aged {
            eff_aged = cfg.rescue_prio as u32;
        }
    } else {
        t.flags &= !NEURO_TF_STARVATION_RESCUE;
    }

    // 6. 叠加 Bounded-Chain PIP 继承优先级
    let pip_p = if (cfg.flags & NEURO_CFG_F_ENABLE_PIP) != 0 {
        t.pip_prio as u32
    } else {
        0
    };
    let final_p = eff_aged.max(pip_p).min(NEURO_PRIO_MAX as u32);
    t.eff_prio = final_p as u16;
    t.eff_prio
}

#[inline]
pub fn calc_eff_prio(t: &mut NeuroTaskCtx, cfg: &NeuroSchedCfg, now_ns: u64) -> u16 {
    calc_eff_prio_ex(t, cfg, now_ns, true)
}
