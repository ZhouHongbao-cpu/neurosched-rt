//! 每 LLC 域显存/Cache 带宽感知令牌桶模块 (RFC-001 §5.1 ~ §5.3)
//!
//! 全整数零浮点，与 `kernel_scx/include/neuro_abi.h` bit-for-bit 完全一致。

use crate::abi::{
    NeuroBwBucket, NeuroSchedCfg, NEURO_BW_NORMAL, NEURO_BW_THROTTLED, NEURO_CFG_F_ENABLE_BW_TB,
};

pub fn bucket_init(b: &mut NeuroBwBucket, cfg: &NeuroSchedCfg, llc_id: u32, now_ns: u64) {
    *b = NeuroBwBucket {
        llc_id,
        bw_state: NEURO_BW_NORMAL,
        tokens: cfg.bw_capacity,
        capacity: cfg.bw_capacity,
        base_refill_per_ms: cfg.bw_base_refill_per_ms,
        min_refill_per_ms: cfg.bw_min_refill_per_ms,
        throttle_low_wm: cfg.bw_throttle_low_wm,
        unthrottle_high_wm: cfg.bw_unthrottle_high_wm,
        last_refill_ns: now_ns,
        active_rt_cnt: 0,
        active_decode_cnt: 0,
        active_prefill_cnt: 0,
        max_throttled_conc: cfg.bw_max_throttled_conc,
        throttle_enter_cnt: 0,
        throttle_duration_ns: 0,
        tokens_consumed_total: 0,
        last_throttle_ts_ns: 0,
        eff_refill_per_ms: cfg.bw_base_refill_per_ms,
        reserved: 0,
    };
}

#[inline]
pub const fn pressure_load(b: &NeuroBwBucket) -> u32 {
    (b.active_rt_cnt << 1) + b.active_decode_cnt
}

#[inline]
pub const fn calc_refill_rate(b: &NeuroBwBucket, cfg: &NeuroSchedCfg, p_load: u32) -> u64 {
    if p_load < cfg.bw_pressure_lvl1 {
        b.base_refill_per_ms
    } else if p_load < cfg.bw_pressure_lvl2 {
        b.base_refill_per_ms >> 1
    } else if p_load < cfg.bw_pressure_lvl3 {
        b.base_refill_per_ms >> 2
    } else {
        let r = b.base_refill_per_ms >> 4;
        if r < b.min_refill_per_ms {
            b.min_refill_per_ms
        } else {
            r
        }
    }
}

pub fn refill_lazy(b: &mut NeuroBwBucket, cfg: &NeuroSchedCfg, now_ns: u64) {
    let p_load = pressure_load(b);
    let r_eff = calc_refill_rate(b, cfg, p_load);
    b.eff_refill_per_ms = r_eff;

    if now_ns <= b.last_refill_ns {
        return;
    }
    let dt_ns = (now_ns - b.last_refill_ns).min(1_000_000_000);
    let add_tok = (dt_ns * r_eff) >> 20;
    if add_tok > 0 {
        b.tokens = (b.tokens + add_tok).min(b.capacity);
        b.last_refill_ns = now_ns;
    }
}

pub fn consume_tokens(b: &mut NeuroBwBucket, delta_ns: u64, bw_weight_per_ms: u32) -> u64 {
    let clamped_dt = delta_ns.min(100_000_000);
    let cost = (clamped_dt * (bw_weight_per_ms as u64)) >> 20;
    if cost > 0 {
        b.tokens = b.tokens.saturating_sub(cost);
        b.tokens_consumed_total = b.tokens_consumed_total.saturating_add(cost);
    }
    cost
}

/// 令牌桶迟滞状态机步进：
/// - `1`: 从 THROTTLED 解除至 NORMAL（触发主动唤醒）
/// - `-1`: 从 NORMAL 进入 THROTTLED
/// - `0`: 状态不变
pub fn step_state(b: &mut NeuroBwBucket, cfg: &NeuroSchedCfg, now_ns: u64) -> i32 {
    if (cfg.flags & NEURO_CFG_F_ENABLE_BW_TB) == 0 {
        if b.bw_state == NEURO_BW_THROTTLED {
            b.bw_state = NEURO_BW_NORMAL;
            return 1;
        }
        return 0;
    }

    refill_lazy(b, cfg, now_ns);
    let p_load = pressure_load(b);

    if b.bw_state == NEURO_BW_NORMAL {
        if b.tokens <= b.throttle_low_wm && p_load > 0 {
            b.bw_state = NEURO_BW_THROTTLED;
            b.last_throttle_ts_ns = now_ns;
            b.throttle_enter_cnt += 1;
            return -1;
        }
    } else if b.tokens >= b.unthrottle_high_wm || p_load == 0 {
        b.bw_state = NEURO_BW_NORMAL;
        if now_ns > b.last_throttle_ts_ns {
            b.throttle_duration_ns += now_ns - b.last_throttle_ts_ns;
        }
        return 1;
    }
    0
}
