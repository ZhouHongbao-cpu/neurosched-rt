//! NeuroSched-RT 核心多核调度器状态机 (RFC-001 §6 1:1 Rust 对等实现)
//!
//! 实现完整的分级 DSQ 路由、单调 `vtime_key` 排序、P1~P6 确定性消费序位、
//! APS 域预算隔离、Bounded-Chain PIP 与每 LLC 带宽令牌桶协同决策。

use std::collections::{BTreeMap, HashMap};

use crate::abi::{
    neuro_dsq_decode_shared, neuro_dsq_prefill_normal, neuro_dsq_prefill_throttled,
    neuro_encode_vtime_key, NeuroApsDomainState, NeuroBwBucket, NeuroCpuCtx, NeuroGlobalStats,
    NeuroLockCtx, NeuroSchedCfg, NeuroTaskCtx, NEURO_BW_NORMAL, NEURO_BW_THROTTLED,
    NEURO_CFG_F_ENABLE_AGING_RESCUE, NEURO_CFG_F_ENABLE_ANTI_PINGPONG, NEURO_CFG_F_ENABLE_APS,
    NEURO_CFG_F_ENABLE_BW_TB, NEURO_CFG_F_ENABLE_SMT_ISOLATION, NEURO_DFL_STEAL_COOLDOWN_NS,
    NEURO_DSQ_BE_FALLBACK, NEURO_DSQ_RESCUE, NEURO_DSQ_RT_OVERFLOW, NEURO_MAX_LLC_DOMAINS,
    NEURO_STEAL_MAX_PROBES, NEURO_TF_APS_PENALIZED, NEURO_TF_BANKRUPT, NEURO_TF_BW_THROTTLED,
    NEURO_TF_PIP_BOOSTED, NEURO_TF_STARVATION_RESCUE, NEURO_TIER_AI_DECODE, NEURO_TIER_AI_PREFILL,
    NEURO_TIER_BEST_EFFORT, NEURO_TIER_RT_CRITICAL, NEURO_TS_QUEUED, NEURO_TS_RUNNING,
};
use crate::aging::calc_eff_prio_ex;
use crate::aps::{account_runtime, maybe_roll_window};
use crate::pip::{pip_boost_chain, pip_on_unlock, PipOutcome};
use crate::token_bucket::{bucket_init, consume_tokens, pressure_load, step_state};

pub struct NeuroSchedulerCore {
    pub cfg: NeuroSchedCfg,
    pub aps: NeuroApsDomainState,
    pub stats: NeuroGlobalStats,
    pub cpus: Vec<NeuroCpuCtx>,
    pub buckets: Vec<NeuroBwBucket>,
    pub tasks: HashMap<u32, NeuroTaskCtx>,
    pub locks: HashMap<u32, NeuroLockCtx>,
    /// 自定义有序 DSQ: dsq_id -> BTreeMap<(vtime_key, pid), pid>
    dsqs: HashMap<u64, BTreeMap<(u64, u32), u32>>,
}

impl NeuroSchedulerCore {
    pub fn new(nr_cpus: u32, nr_llcs: u32, flags: u32, init_now_ns: u64) -> Self {
        let mut cfg = NeuroSchedCfg::default_for(nr_cpus, nr_llcs);
        cfg.flags = flags & crate::abi::NEURO_CFG_F_ALL;

        let mut cpus = Vec::with_capacity(cfg.nr_cpus as usize);
        for c in 0..cfg.nr_cpus {
            let mut ctx = NeuroCpuCtx::default();
            ctx.cpu_id = c;
            ctx.llc_id = (c * cfg.nr_llc_domains) / cfg.nr_cpus;
            ctx.curr_tier = 0xFF;
            ctx.is_idle = 1;
            cpus.push(ctx);
        }

        let mut buckets = vec![NeuroBwBucket::default(); cfg.nr_llc_domains as usize];
        let mut dsqs = HashMap::new();
        dsqs.insert(NEURO_DSQ_RT_OVERFLOW, BTreeMap::new());
        dsqs.insert(NEURO_DSQ_RESCUE, BTreeMap::new());
        dsqs.insert(NEURO_DSQ_BE_FALLBACK, BTreeMap::new());

        for l in 0..cfg.nr_llc_domains {
            bucket_init(&mut buckets[l as usize], &cfg, l, init_now_ns);
            dsqs.insert(neuro_dsq_decode_shared(l), BTreeMap::new());
            dsqs.insert(neuro_dsq_prefill_normal(l), BTreeMap::new());
            dsqs.insert(neuro_dsq_prefill_throttled(l), BTreeMap::new());
        }

        let mut aps = NeuroApsDomainState::default();
        aps.win_start_ns = init_now_ns;
        aps.aps_epoch = 1;

        Self {
            cfg,
            aps,
            stats: NeuroGlobalStats::default(),
            cpus,
            buckets,
            tasks: HashMap::new(),
            locks: HashMap::new(),
            dsqs,
        }
    }

    pub fn register_task(&mut self, pid: u32, tier: u8, llc_home: u8, now_ns: u64) {
        let d = (tier & 3) as usize;
        let llc = (llc_home as u32 % self.cfg.nr_llc_domains) as u8;
        let mut ctx = NeuroTaskCtx::default();
        ctx.pid = pid;
        ctx.tgid = pid;
        ctx.tier = d as u8;
        ctx.llc_home = llc;
        ctx.base_prio = self.cfg.base_prio[d];
        ctx.eff_prio = ctx.base_prio;
        ctx.slice_rem_ns = self.cfg.base_slice_ns[d];
        ctx.bw_weight_per_ms = if d as u8 == NEURO_TIER_AI_PREFILL {
            self.cfg.bw_default_prefill_cost_per_ms
        } else {
            512
        };
        ctx.ready_since_ns = now_ns;
        ctx.last_run_at_ns = now_ns;
        self.tasks.insert(pid, ctx);
    }

    pub fn enqueue(&mut self, pid: u32, now_ns: u64, is_wakeup: bool) -> Option<u64> {
        self.stats.nr_enqueues += 1;
        maybe_roll_window(&mut self.aps, &self.cfg, now_ns);

        let (d, llc) = {
            let t = self.tasks.get(&pid)?;
            ((t.tier & 3) as usize, (t.llc_home as usize).min(self.buckets.len() - 1))
        };

        if is_wakeup {
            if d as u8 == NEURO_TIER_RT_CRITICAL {
                self.buckets[llc].active_rt_cnt += 1;
            } else if d as u8 == NEURO_TIER_AI_DECODE {
                self.buckets[llc].active_decode_cnt += 1;
            }
        }
        let bw_tr = step_state(&mut self.buckets[llc], &self.cfg, now_ns);
        if bw_tr == -1 {
            self.stats.nr_bw_throttles += 1;
        }
        let bw_state = self.buckets[llc].bw_state;

        let t = self.tasks.get_mut(&pid)?;
        if is_wakeup {
            t.ready_since_ns = now_ns;
        }
        t.state = NEURO_TS_QUEUED;
        calc_eff_prio_ex(t, &self.cfg, now_ns, is_wakeup);

        let mut slice = self.cfg.base_slice_ns[d];
        if (t.flags & NEURO_TF_STARVATION_RESCUE) != 0 {
            slice = self.cfg.rescue_slice_ns;
        } else if d as u8 == NEURO_TIER_AI_PREFILL
            && (self.cfg.flags & NEURO_CFG_F_ENABLE_BW_TB) != 0
            && bw_state == NEURO_BW_THROTTLED
        {
            slice = self.cfg.prefill_throttled_slice_ns;
        }
        if (self.cfg.flags & NEURO_CFG_F_ENABLE_APS) != 0 && (t.flags & NEURO_TF_APS_PENALIZED) != 0
        {
            slice = (slice >> 1).max(self.cfg.min_granularity_ns);
        }
        t.slice_rem_ns = slice;

        let is_bankrupt = (self.cfg.flags & NEURO_CFG_F_ENABLE_APS) != 0
            && (t.flags & NEURO_TF_BANKRUPT) != 0
            && (t.flags & NEURO_TF_PIP_BOOSTED) == 0;

        let (dsq_id, vtime_key) = if is_bankrupt {
            (NEURO_DSQ_BE_FALLBACK, neuro_encode_vtime_key(10, now_ns))
        } else if (t.flags & NEURO_TF_STARVATION_RESCUE) != 0 {
            (NEURO_DSQ_RESCUE, neuro_encode_vtime_key(t.eff_prio, now_ns))
        } else if d as u8 == NEURO_TIER_RT_CRITICAL
            || ((t.flags & NEURO_TF_PIP_BOOSTED) != 0
                && t.eff_prio >= self.cfg.base_prio[NEURO_TIER_RT_CRITICAL as usize])
        {
            (NEURO_DSQ_RT_OVERFLOW, neuro_encode_vtime_key(t.eff_prio, now_ns))
        } else if d as u8 == NEURO_TIER_AI_DECODE
            || ((t.flags & NEURO_TF_PIP_BOOSTED) != 0
                && t.eff_prio >= self.cfg.base_prio[NEURO_TIER_AI_DECODE as usize])
        {
            (
                neuro_dsq_decode_shared(llc as u32),
                neuro_encode_vtime_key(t.eff_prio, now_ns),
            )
        } else if d as u8 == NEURO_TIER_AI_PREFILL {
            if (self.cfg.flags & NEURO_CFG_F_ENABLE_BW_TB) != 0 && bw_state == NEURO_BW_THROTTLED {
                t.flags |= NEURO_TF_BW_THROTTLED;
                (
                    neuro_dsq_prefill_throttled(llc as u32),
                    neuro_encode_vtime_key(t.eff_prio, now_ns),
                )
            } else {
                t.flags &= !NEURO_TF_BW_THROTTLED;
                (
                    neuro_dsq_prefill_normal(llc as u32),
                    neuro_encode_vtime_key(t.eff_prio, now_ns),
                )
            }
        } else {
            (NEURO_DSQ_BE_FALLBACK, neuro_encode_vtime_key(t.eff_prio, now_ns))
        };

        t.vtime_key = vtime_key;
        self.aps.queued_cnt[d] += 1;
        self.dsqs
            .entry(dsq_id)
            .or_default()
            .insert((vtime_key, pid), pid);
        Some(dsq_id)
    }

    fn pop_dsq(&mut self, dsq_id: u64) -> Option<u32> {
        let q = self.dsqs.get_mut(&dsq_id)?;
        let first_key = *q.keys().next()?;
        let pid = q.remove(&first_key)?;
        if let Some(t) = self.tasks.get(&pid) {
            let d = (t.tier & 3) as usize;
            self.aps.queued_cnt[d] = self.aps.queued_cnt[d].saturating_sub(1);
        }
        Some(pid)
    }

    fn smt_sibling(&self, cpu: u32) -> u32 {
        let sib = cpu ^ 1;
        if (sib as usize) < self.cpus.len() {
            sib
        } else {
            cpu
        }
    }

    fn is_phys_core_fully_idle(&self, cpu: u32) -> bool {
        let sib = self.smt_sibling(cpu);
        self.cpus[cpu as usize].is_idle == 1
            && (sib == cpu || self.cpus[sib as usize].is_idle == 1)
    }

    fn is_sibling_running_high_tier(&self, cpu: u32) -> bool {
        let sib = self.smt_sibling(cpu);
        if sib == cpu {
            return false;
        }
        let sctx = &self.cpus[sib as usize];
        sctx.is_idle == 0 && sctx.curr_tier <= NEURO_TIER_AI_DECODE
    }

    /// [P1-03] 1:1 对齐 C++/BPF select_cpu()：分级防乒乓冷却 + SMT 全空闲物理核优先
    pub fn select_cpu(&mut self, pid: u32, now_ns: u64) -> Option<(u32, bool)> {
        let t = *self.tasks.get(&pid)?;
        let d = (t.tier & 3) as usize;
        let home_llc = t.llc_home as u32;
        let use_anti_pp = (self.cfg.flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG) != 0;
        let use_smt = (self.cfg.flags & NEURO_CFG_F_ENABLE_SMT_ISOLATION) != 0;
        let prev = t.last_cpu as u32;
        let in_cooldown = use_anti_pp
            && (prev as usize) < self.cpus.len()
            && t.last_mig_ns > 0
            && now_ns.saturating_sub(t.last_mig_ns) < self.cfg.mig_cooldown_ns;

        if use_anti_pp && (prev as usize) < self.cpus.len() {
            if self.cpus[prev as usize].is_idle == 1 {
                let smt_ok = !use_smt
                    || (d <= NEURO_TIER_AI_DECODE as usize && self.is_phys_core_fully_idle(prev))
                    || (d >= NEURO_TIER_AI_PREFILL as usize
                        && !self.is_sibling_running_high_tier(prev));
                if smt_ok || in_cooldown {
                    return Some((prev, true));
                }
            } else if in_cooldown && d >= NEURO_TIER_AI_PREFILL as usize {
                self.stats.nr_mig_blocked_cooldown += 1;
                return Some((prev, false));
            }
        }

        if use_smt && d <= NEURO_TIER_AI_DECODE as usize {
            for pass in 0..2 {
                if pass == 1 && in_cooldown && d != NEURO_TIER_RT_CRITICAL as usize {
                    self.stats.nr_mig_blocked_cooldown += 1;
                    break;
                }
                for c in 0..self.cpus.len() as u32 {
                    if pass == 0 && self.cpus[c as usize].llc_id != home_llc {
                        continue;
                    }
                    if pass == 1 && self.cpus[c as usize].llc_id == home_llc {
                        continue;
                    }
                    if self.is_phys_core_fully_idle(c) {
                        self.stats.nr_smt_isolated_picks += 1;
                        return Some((c, true));
                    }
                }
            }
        }

        for pass in 0..2 {
            if pass == 1 && in_cooldown {
                break;
            }
            for c in 0..self.cpus.len() as u32 {
                if use_anti_pp {
                    if pass == 0 && self.cpus[c as usize].llc_id != home_llc {
                        continue;
                    }
                    if pass == 1 && self.cpus[c as usize].llc_id == home_llc {
                        continue;
                    }
                } else if pass == 1 {
                    break;
                }
                if self.cpus[c as usize].is_idle != 1 {
                    continue;
                }
                if use_smt
                    && d >= NEURO_TIER_AI_PREFILL as usize
                    && self.is_sibling_running_high_tier(c)
                {
                    continue;
                }
                return Some((c, true));
            }
        }
        Some((prev.min((self.cpus.len() - 1) as u32), false))
    }

    /// [P1-03] 周期性有界防饥饿救援扫描（严禁流氓破产任务进入 DSQ_RESCUE，对齐 C++/BPF）
    pub fn periodic_rescue(&mut self, now_ns: u64) -> usize {
        if (self.cfg.flags & NEURO_CFG_F_ENABLE_AGING_RESCUE) == 0 {
            return 0;
        }
        let max_inflight = (self.cfg.nr_cpus as usize / 4).max(1);
        let cur_rescue = self.dsqs.get(&NEURO_DSQ_RESCUE).map_or(0, |q| q.len());
        if cur_rescue >= max_inflight {
            return 0;
        }
        let mut budget = max_inflight - cur_rescue;
        let mut promoted = 0usize;

        let mut cand_dsqs = vec![NEURO_DSQ_BE_FALLBACK];
        for l in 0..self.cfg.nr_llc_domains {
            cand_dsqs.push(neuro_dsq_decode_shared(l));
            cand_dsqs.push(neuro_dsq_prefill_normal(l));
            cand_dsqs.push(neuro_dsq_prefill_throttled(l));
        }

        for dsq_id in cand_dsqs {
            if budget == 0 {
                break;
            }
            let is_throt = dsq_id >= crate::abi::NEURO_DSQ_PREFILL_THROT_BASE
                && dsq_id < NEURO_DSQ_BE_FALLBACK;
            let keys_to_move: Vec<(u64, u32)> = self
                .dsqs
                .get(&dsq_id)
                .map(|q| {
                    q.keys()
                        .copied()
                        .filter(|&(_, pid)| {
                            if let Some(t) = self.tasks.get(&pid) {
                                let d = (t.tier & 3) as usize;
                                let domain_over = (self.cfg.flags & NEURO_CFG_F_ENABLE_APS) != 0
                                    && (self.aps.over_budget_mask & (1u32 << d)) != 0;
                                if d < NEURO_TIER_AI_DECODE as usize
                                    || domain_over
                                    || (t.flags & (NEURO_TF_BANKRUPT | NEURO_TF_APS_PENALIZED)) != 0
                                    || t.debt_ns > 0
                                {
                                    return false;
                                }
                                let th = if is_throt {
                                    self.cfg.starve_thresh_ns[d] * 2
                                } else {
                                    self.cfg.starve_thresh_ns[d]
                                };
                                now_ns.saturating_sub(t.ready_since_ns) >= th
                            } else {
                                false
                            }
                        })
                        .take(budget)
                        .collect()
                })
                .unwrap_or_default();

            for key in keys_to_move {
                if let Some(q) = self.dsqs.get_mut(&dsq_id) {
                    q.remove(&key);
                }
                let pid = key.1;
                if let Some(t) = self.tasks.get_mut(&pid) {
                    t.flags |= NEURO_TF_STARVATION_RESCUE;
                    t.eff_prio = t.eff_prio.max(self.cfg.rescue_prio);
                    t.vtime_key = neuro_encode_vtime_key(t.eff_prio, t.ready_since_ns);
                    t.slice_rem_ns = self.cfg.rescue_slice_ns;
                    self.dsqs
                        .entry(NEURO_DSQ_RESCUE)
                        .or_default()
                        .insert((t.vtime_key, pid), pid);
                    promoted += 1;
                    budget -= 1;
                }
            }
        }
        promoted
    }

    /// RFC-001 §6.3 P1~P6 确定性消费序位（三轨 1:1 严格对齐 [P0-04]/[P1-03]）
    pub fn dispatch(&mut self, cpu: u32, now_ns: u64) -> Option<u32> {
        self.stats.nr_dispatches += 1;
        maybe_roll_window(&mut self.aps, &self.cfg, now_ns);

        let llc = self.cpus.get(cpu as usize)?.llc_id as usize;
        let use_aps = (self.cfg.flags & NEURO_CFG_F_ENABLE_APS) != 0;
        let use_bw = (self.cfg.flags & NEURO_CFG_F_ENABLE_BW_TB) != 0;
        let use_smt = (self.cfg.flags & NEURO_CFG_F_ENABLE_SMT_ISOLATION) != 0;
        let use_anti_pp = (self.cfg.flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG) != 0;

        let _ = step_state(&mut self.buckets[llc], &self.cfg, now_ns);

        // P1: DSQ_RT_OVERFLOW
        if let Some(pid) = self.pop_dsq(NEURO_DSQ_RT_OVERFLOW) {
            self.mark_running(cpu, pid, now_ns);
            return Some(pid);
        }
        // P2: DSQ_RESCUE
        if let Some(pid) = self.pop_dsq(NEURO_DSQ_RESCUE) {
            self.stats.nr_starvation_rescues += 1;
            self.cpus[cpu as usize].rescue_cnt += 1;
            self.mark_running(cpu, pid, now_ns);
            return Some(pid);
        }
        // P3: Tier-1 超支时先放行守规 BE 保障 10% 底线，随后消费 DSQ_DECODE_SHARED(llc) [P1-03]
        let be_guaranteed = use_aps
            && (self.aps.over_budget_mask & (1u32 << NEURO_TIER_BEST_EFFORT)) == 0
            && self.aps.queued_cnt[NEURO_TIER_BEST_EFFORT as usize] > 0;
        if be_guaranteed && (self.aps.over_budget_mask & (1u32 << NEURO_TIER_AI_DECODE)) != 0 {
            if let Some(pid) = self.pop_dsq(NEURO_DSQ_BE_FALLBACK) {
                self.mark_running(cpu, pid, now_ns);
                return Some(pid);
            }
        }
        if let Some(pid) = self.pop_dsq(neuro_dsq_decode_shared(llc as u32)) {
            self.mark_running(cpu, pid, now_ns);
            return Some(pid);
        }

        let smt_block_low = use_smt && self.is_sibling_running_high_tier(cpu);

        // P4: APS 保障 + 带宽令牌桶联合裁决（节流态同时清扫残留 PREFILL_NORMAL [P0-04]）
        if be_guaranteed && (self.aps.over_budget_mask & (1u32 << NEURO_TIER_AI_PREFILL)) != 0 {
            if let Some(pid) = self.pop_dsq(NEURO_DSQ_BE_FALLBACK) {
                self.mark_running(cpu, pid, now_ns);
                return Some(pid);
            }
        }
        if !smt_block_low {
            if !use_bw || self.buckets[llc].bw_state == NEURO_BW_NORMAL {
                if let Some(pid) = self.pop_dsq(neuro_dsq_prefill_normal(llc as u32)) {
                    self.mark_running(cpu, pid, now_ns);
                    return Some(pid);
                }
                if let Some(pid) = self.pop_dsq(neuro_dsq_prefill_throttled(llc as u32)) {
                    self.mark_running(cpu, pid, now_ns);
                    return Some(pid);
                }
            } else {
                let p_load = pressure_load(&self.buckets[llc]);
                if self.buckets[llc].active_prefill_cnt < self.buckets[llc].max_throttled_conc
                    || p_load == 0
                {
                    if let Some(pid) = self.pop_dsq(neuro_dsq_prefill_throttled(llc as u32)) {
                        self.mark_running(cpu, pid, now_ns);
                        return Some(pid);
                    }
                    if let Some(pid) = self.pop_dsq(neuro_dsq_prefill_normal(llc as u32)) {
                        self.mark_running(cpu, pid, now_ns);
                        return Some(pid);
                    }
                }
            }
        }
        // P5: DSQ_BE_FALLBACK
        if !smt_block_low {
            if let Some(pid) = self.pop_dsq(NEURO_DSQ_BE_FALLBACK) {
                self.mark_running(cpu, pid, now_ns);
                return Some(pid);
            }
        }
        // P6: 有界防抖动跨 LLC Work-Stealing (NEURO_STEAL_MAX_PROBES = 4, 含 500us 冷却与 Prefill 窃取 [P1-03])
        let nr_llcs = self.cfg.nr_llc_domains as usize;
        let steal_ready = !use_anti_pp
            || self.cpus[cpu as usize].last_steal_ns == 0
            || now_ns.saturating_sub(self.cpus[cpu as usize].last_steal_ns)
                >= NEURO_DFL_STEAL_COOLDOWN_NS;
        if nr_llcs > 1 && nr_llcs <= NEURO_MAX_LLC_DOMAINS && steal_ready {
            let thresh = if use_anti_pp {
                self.cfg.mig_imbalance_thresh as usize
            } else {
                1
            };
            let max_probes = NEURO_STEAL_MAX_PROBES.min(nr_llcs - 1);
            for i in 0..max_probes {
                let probe_llc = (llc + 1 + i) % nr_llcs;
                let dec_dsq = neuro_dsq_decode_shared(probe_llc as u32);
                if self.dsqs.get(&dec_dsq).map_or(0, |q| q.len()) >= thresh {
                    if let Some(pid) = self.pop_dsq(dec_dsq) {
                        self.cpus[cpu as usize].last_steal_ns = now_ns;
                        self.cpus[cpu as usize].steal_success_cnt += 1;
                        self.stats.nr_steal_success += 1;
                        self.mark_running(cpu, pid, now_ns);
                        return Some(pid);
                    }
                }
                let pf_dsq = neuro_dsq_prefill_normal(probe_llc as u32);
                if !smt_block_low
                    && (!use_bw || self.buckets[probe_llc].bw_state == NEURO_BW_NORMAL)
                    && self.dsqs.get(&pf_dsq).map_or(0, |q| q.len()) >= thresh
                {
                    if let Some(pid) = self.pop_dsq(pf_dsq) {
                        self.cpus[cpu as usize].last_steal_ns = now_ns;
                        self.cpus[cpu as usize].steal_success_cnt += 1;
                        self.stats.nr_steal_success += 1;
                        self.mark_running(cpu, pid, now_ns);
                        return Some(pid);
                    }
                }
            }
        }
        None
    }

    fn mark_running(&mut self, cpu: u32, pid: u32, now_ns: u64) {
        if let Some(t) = self.tasks.get_mut(&pid) {
            if t.last_cpu as u32 != cpu && t.last_run_at_ns > 0 {
                t.mig_count += 1;
                t.last_mig_ns = now_ns;
                self.stats.nr_mig_total += 1;
            }
            t.last_cpu = cpu as u16;
            t.state = NEURO_TS_RUNNING;
            t.ready_since_ns = now_ns;
            t.last_run_at_ns = now_ns;
            let d = t.tier;
            let llc = self.cpus[cpu as usize].llc_id as usize;
            if d == NEURO_TIER_AI_PREFILL {
                self.buckets[llc].active_prefill_cnt += 1;
            }
            let cctx = &mut self.cpus[cpu as usize];
            cctx.curr_pid = pid;
            cctx.curr_tier = d;
            cctx.is_idle = 0;
            cctx.curr_eff_prio = t.eff_prio;
            cctx.ctx_switch_cnt += 1;
        }
    }

    pub fn stopping(&mut self, cpu: u32, pid: u32, delta_ns: u64, now_ns: u64, runnable: bool) {
        let llc = self.cpus[cpu as usize].llc_id as usize;
        if let Some(t) = self.tasks.get_mut(&pid) {
            let d = t.tier & 3;
            t.last_run_at_ns = now_ns;
            if account_runtime(&mut self.aps, t, &self.cfg, delta_ns, now_ns) {
                self.stats.nr_aps_bankruptcies += 1;
            }
            if d == NEURO_TIER_AI_PREFILL {
                self.buckets[llc].active_prefill_cnt =
                    self.buckets[llc].active_prefill_cnt.saturating_sub(1);
                if (self.cfg.flags & NEURO_CFG_F_ENABLE_BW_TB) != 0 {
                    consume_tokens(&mut self.buckets[llc], delta_ns, t.bw_weight_per_ms);
                    let _ = step_state(&mut self.buckets[llc], &self.cfg, now_ns);
                }
            }
            if !runnable {
                let h_llc = (t.llc_home as usize).min(self.buckets.len() - 1);
                if d == NEURO_TIER_RT_CRITICAL {
                    self.buckets[h_llc].active_rt_cnt =
                        self.buckets[h_llc].active_rt_cnt.saturating_sub(1);
                } else if d == NEURO_TIER_AI_DECODE {
                    self.buckets[h_llc].active_decode_cnt =
                        self.buckets[h_llc].active_decode_cnt.saturating_sub(1);
                }
            }
            let cctx = &mut self.cpus[cpu as usize];
            cctx.curr_pid = 0;
            cctx.curr_tier = 0xFF;
            cctx.is_idle = 1;
            cctx.domain_run_ns[d as usize] += delta_ns;
        }
    }

    pub fn pip_contend(&mut self, waiter_pid: u32, lock_id: u32, now_ns: u64) -> PipOutcome {
        let out = pip_boost_chain(
            &mut self.tasks,
            &mut self.locks,
            waiter_pid,
            lock_id,
            &self.cfg,
            now_ns,
        );
        match out {
            PipOutcome::Ok { boosted_hops } => self.stats.nr_pip_boosts += boosted_hops as u64,
            PipOutcome::DepthCapped { boosted_hops } => {
                self.stats.nr_pip_boosts += boosted_hops as u64;
                self.stats.nr_pip_depth_capped += 1;
            }
            PipOutcome::DeadlockDetected => self.stats.nr_pip_deadlocks += 1,
        }
        out
    }

    pub fn pip_unlock(&mut self, owner_pid: u32, lock_id: u32, now_ns: u64) {
        pip_on_unlock(
            &mut self.tasks,
            &mut self.locks,
            owner_pid,
            lock_id,
            &self.cfg,
            now_ns,
        );
    }
}
