//! 有界链优先级继承协议 Bounded-Chain PIP 模块 (RFC-001 §4.2 & §4.3)
//!
//! 严格对齐内核态 eBPF C 与 C++20 引擎：
//!   - 最大传递深度硬上限 D_max = 8
//!   - 栈上 O(D_max^2) 环路死锁检测 (-EDEADLK)
//!   - QNX Partition Inheritance 计费继承
//!   - 定长 held_locks[8] 嵌套解锁精确恢复

use std::collections::HashMap;

use crate::abi::{
    neuro_lock_clear_inherited_tier, neuro_lock_get_inherited_tier, neuro_lock_set_inherited_tier,
    NeuroLockCtx, NeuroSchedCfg, NeuroTaskCtx, NEURO_CFG_F_ENABLE_PIP, NEURO_LF_DEADLOCK_DETECTED,
    NEURO_LF_DEPTH_CAPPED, NEURO_LF_INHERITED_VALID, NEURO_MAX_HELD_LOCKS, NEURO_PIP_MAX_DEPTH,
    NEURO_TF_PIP_BILLING, NEURO_TF_PIP_BOOSTED, NEURO_TF_PIP_TIER_MASK, NEURO_TF_PIP_TIER_SHIFT,
    NEURO_TIER_BEST_EFFORT,
};
use crate::aging::calc_eff_prio_ex;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PipOutcome {
    Ok { boosted_hops: u32 },
    DepthCapped { boosted_hops: u32 },
    DeadlockDetected,
}

pub fn pip_boost_chain(
    tasks: &mut HashMap<u32, NeuroTaskCtx>,
    locks: &mut HashMap<u32, NeuroLockCtx>,
    waiter_pid: u32,
    target_lock_id: u32,
    cfg: &NeuroSchedCfg,
    now_ns: u64,
) -> PipOutcome {
    if (cfg.flags & NEURO_CFG_F_ENABLE_PIP) == 0 {
        return PipOutcome::Ok { boosted_hops: 0 };
    }
    let (boost_prio, waiter_tier) = match tasks.get_mut(&waiter_pid) {
        Some(w) => {
            w.blocked_on_lock_id = target_lock_id;
            (w.eff_prio, w.tier & 3)
        }
        None => return PipOutcome::Ok { boosted_hops: 0 },
    };

    let mut cur_lock_id = target_lock_id;
    let mut visited = [0u32; NEURO_PIP_MAX_DEPTH];
    let mut boosted_hops = 0u32;

    for depth in 0..NEURO_PIP_MAX_DEPTH {
        let owner_pid = match locks.get_mut(&cur_lock_id) {
            Some(lctx) => {
                if boost_prio > lctx.inherited_prio {
                    lctx.inherited_prio = boost_prio;
                    lctx.top_waiter_pid = waiter_pid;
                    neuro_lock_set_inherited_tier(lctx, waiter_tier);
                }
                let d_u8 = (depth + 1) as u8;
                if d_u8 > lctx.max_chain_depth_seen {
                    lctx.max_chain_depth_seen = d_u8;
                }
                lctx.owner_pid
            }
            None => return PipOutcome::Ok { boosted_hops },
        };

        if owner_pid == 0 {
            return PipOutcome::Ok { boosted_hops };
        }

        // 栈上环路检测 (O(D_max^2))
        if owner_pid == waiter_pid || visited[..depth].contains(&owner_pid) {
            if let Some(lctx) = locks.get_mut(&cur_lock_id) {
                lctx.flags |= NEURO_LF_DEADLOCK_DETECTED;
            }
            return PipOutcome::DeadlockDetected;
        }
        visited[depth] = owner_pid;

        let next_lock_id = match tasks.get_mut(&owner_pid) {
            Some(owner) => {
                if boost_prio > owner.pip_prio {
                    owner.pip_prio = boost_prio;
                    owner.flags = (owner.flags & !NEURO_TF_PIP_TIER_MASK)
                        | (((waiter_tier as u32) & 3) << NEURO_TF_PIP_TIER_SHIFT)
                        | NEURO_TF_PIP_BILLING
                        | NEURO_TF_PIP_BOOSTED;
                    if let Some(lctx) = locks.get_mut(&cur_lock_id) {
                        lctx.pip_boost_cnt = lctx.pip_boost_cnt.saturating_add(1);
                    }
                    boosted_hops += 1;
                    calc_eff_prio_ex(owner, cfg, now_ns, false);
                }
                owner.blocked_on_lock_id
            }
            None => return PipOutcome::Ok { boosted_hops },
        };

        if next_lock_id == 0 {
            return PipOutcome::Ok { boosted_hops };
        }
        cur_lock_id = next_lock_id;
    }

    if let Some(lctx) = locks.get_mut(&target_lock_id) {
        lctx.flags |= NEURO_LF_DEPTH_CAPPED;
    }
    PipOutcome::DepthCapped { boosted_hops }
}

pub fn pip_on_unlock(
    tasks: &mut HashMap<u32, NeuroTaskCtx>,
    locks: &mut HashMap<u32, NeuroLockCtx>,
    owner_pid: u32,
    released_lock_id: u32,
    cfg: &NeuroSchedCfg,
    now_ns: u64,
) {
    let mut new_pip_prio = 0u16;
    let mut best_pip_tier = NEURO_TIER_BEST_EFFORT;
    let mut has_best_tier = false;
    let mut new_cnt = 0u8;

    let remaining_locks = match tasks.get_mut(&owner_pid) {
        Some(owner) => {
            for i in 0..NEURO_MAX_HELD_LOCKS {
                let lid = owner.held_locks[i];
                if lid == 0 {
                    continue;
                }
                if lid == released_lock_id {
                    owner.held_locks[i] = 0;
                    continue;
                }
                new_cnt += 1;
            }
            owner.held_locks
        }
        None => return,
    };

    for lid in remaining_locks {
        if lid == 0 {
            continue;
        }
        if let Some(other) = locks.get(&lid) {
            if other.inherited_prio > new_pip_prio {
                new_pip_prio = other.inherited_prio;
                if (other.flags & NEURO_LF_INHERITED_VALID) != 0 {
                    best_pip_tier = neuro_lock_get_inherited_tier(other);
                    has_best_tier = true;
                }
            }
        }
    }

    if let Some(released) = locks.get_mut(&released_lock_id) {
        released.owner_pid = 0;
        if released.waiter_cnt == 0 {
            released.inherited_prio = 0;
            released.top_waiter_pid = 0;
            neuro_lock_clear_inherited_tier(released);
        }
    }

    if let Some(owner) = tasks.get_mut(&owner_pid) {
        owner.held_lock_cnt = new_cnt;
        owner.pip_prio = new_pip_prio;
        if new_pip_prio == 0 {
            owner.flags &= !(NEURO_TF_PIP_BOOSTED | NEURO_TF_PIP_BILLING | NEURO_TF_PIP_TIER_MASK);
        } else if has_best_tier {
            // [P0-06] 释放 RT 锁后精准回退 Partition Inheritance 计费域至次高剩余锁
            owner.flags = (owner.flags & !NEURO_TF_PIP_TIER_MASK)
                | (((best_pip_tier as u32) & 3) << NEURO_TF_PIP_TIER_SHIFT)
                | NEURO_TF_PIP_BILLING
                | NEURO_TF_PIP_BOOSTED;
        }
        calc_eff_prio_ex(owner, cfg, now_ns, false);
    }
}
