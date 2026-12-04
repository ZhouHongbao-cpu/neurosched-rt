//! QNX APS (Adaptive Partitioning Scheduler) 50ms 滑动窗域预算与 Bankruptcy 软熔断模块 (RFC-001 §3.2)

use crate::abi::{
    NeuroApsDomainState, NeuroSchedCfg, NeuroTaskCtx, NEURO_CFG_F_ENABLE_APS, NEURO_MAX_TIERS,
    NEURO_TF_APS_PENALIZED, NEURO_TF_BANKRUPT, NEURO_TF_PIP_BILLING, NEURO_TF_PIP_TIER_MASK,
    NEURO_TF_PIP_TIER_SHIFT,
};

pub fn maybe_roll_window(aps: &mut NeuroApsDomainState, cfg: &NeuroSchedCfg, now_ns: u64) -> bool {
    if (cfg.flags & NEURO_CFG_F_ENABLE_APS) == 0 || cfg.aps_window_ns == 0 {
        return false;
    }
    let elapsed = now_ns.saturating_sub(aps.win_start_ns);
    if elapsed < cfg.aps_window_ns {
        return false;
    }
    let steps = elapsed / cfg.aps_window_ns;
    aps.win_start_ns = aps.win_start_ns.saturating_add(steps * cfg.aps_window_ns);
    aps.aps_epoch = aps.aps_epoch.wrapping_add(steps as u32);
    aps.over_budget_mask = 0;
    aps.used_ns = [0u64; NEURO_MAX_TIERS];
    true
}

/// 结算任务执行片段 `delta_ns`，支持 QNX Partition Inheritance 计费继承与拥塞态 Bankruptcy 软熔断。
/// 返回 `true` 表示本次新触发了 Bankruptcy 熔断事件。
pub fn account_runtime(
    aps: &mut NeuroApsDomainState,
    task: &mut NeuroTaskCtx,
    cfg: &NeuroSchedCfg,
    delta_ns: u64,
    now_ns: u64,
) -> bool {
    if (cfg.flags & NEURO_CFG_F_ENABLE_APS) == 0 {
        return false;
    }
    maybe_roll_window(aps, cfg, now_ns);

    if task.aps_epoch != aps.aps_epoch {
        task.aps_epoch = aps.aps_epoch;
        task.win_runtime_ns = 0;
    }
    task.win_runtime_ns = task.win_runtime_ns.saturating_add(delta_ns);

    // Partition Inheritance: 若处于 PIP 代理执行态，计费归属至高优等待者所在域
    let billed_d = if (task.flags & NEURO_TF_PIP_BILLING) != 0 {
        ((task.flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT) as usize & 3
    } else {
        (task.tier & 3) as usize
    };

    aps.used_ns[billed_d] = aps.used_ns[billed_d].saturating_add(delta_ns);
    if aps.used_ns[billed_d] >= cfg.domain_budget_ns[billed_d] {
        aps.over_budget_mask |= 1u32 << billed_d;
    }

    // [P0-11] RFC v1.1-frozen 法则 A + 法则 C 分层 Bankruptcy（与 BPF / C++ 1:1 一致）：
    // Tier-0/1 高优强占域在拥塞竞争+超单任务配额时熔断；Tier-2 批处理域无高优竞争时属合法借用不误杀
    let self_d = (task.tier & 3) as usize;
    let mut other_contending = false;
    for od in 0..NEURO_MAX_TIERS {
        if od != self_d && aps.queued_cnt[od] > 0 && (aps.over_budget_mask & (1u32 << od)) == 0 {
            other_contending = true;
            break;
        }
    }
    let high_tier_contending = aps.queued_cnt[0] > 0 || aps.queued_cnt[1] > 0;
    let qualify_bankrupt = if self_d <= 1 {
        other_contending && task.win_runtime_ns > cfg.task_quota_ns[self_d]
    } else if self_d == 2 {
        other_contending
            && high_tier_contending
            && task.win_runtime_ns > (cfg.task_quota_ns[self_d] << 1)
    } else {
        false
    };

    if (task.flags & NEURO_TF_PIP_BILLING) == 0
        && qualify_bankrupt
        && (aps.over_budget_mask & (1u32 << self_d)) != 0
    {
        let newly_bankrupt = (task.flags & NEURO_TF_BANKRUPT) == 0;
        task.flags |= NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT;
        task.debt_ns = task.debt_ns.saturating_add(delta_ns).min(cfg.max_debt_ns);
        return newly_bankrupt;
    }

    false
}
