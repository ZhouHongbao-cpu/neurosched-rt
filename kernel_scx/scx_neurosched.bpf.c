/* SPDX-License-Identifier: GPL-2.0 */
/*
 * NeuroSched-RT: Linux 6.12+ sched_ext (SCX) 确定性低抖动异构 AI 调度器内核态实现 (R2 重构定稿)
 *
 * 严格遵循 RFC-001 (v1.1-frozen) 与 TECH_BENCHMARK_AND_INNOVATION.md §4，并 100% 清零红队 R1 全部 P0/P1：
 *   - [P0-01] 自包含 SCX_OPS_DEFINE 与全部 kfunc 声明；.rodata 暴露 scx_flag_switch_partial_val
 *   - [P0-02] 使用 neuro_task_cgroup_id(p) (scx_bpf_task_cgroup + 配对 bpf_cgroup_release) 取代 current cgroup
 *   - [P0-03] neuro_select_cpu 全路径强制校验 bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr)
 *   - [P0-04] dispatch() P2 确定性防饥饿救济保底 (rescue_watch_map) + 节流态同时清扫残留 PREFILL_NORMAL
 *   - [P0-05] 真实可挂接的受管锁协同入口 (task_lock_hint_map -> quiescent/stopping/tick 触发 PIP 与解锁)
 *   - [P0-06] 嵌套解锁同步精确恢复次高锁 Partition Inheritance 计费域 (NEURO_LF_INHERITED_TIER_*)
 *   - [P0-07] 成对 .runnable() <-> .quiescent() + neuro_task_profile 快照记账，活跃与排队计数零漂移
 *   - [P0-08] per-LLC bpf_spin_lock 仅包裹纯标量带宽桶更新 (锁外唤醒，严守 [V-07]) + 原子 CAS flags
 *   - [P0-09/P1-03] 完整三轨一致 APS 法则 A 拥塞检查、固定相位步进窗口、P3 BE 抢回与 SMT 兄弟核避让
 *   - [P1-01/P1-02] __noinline BPF 子程序防双层展开膨胀 + 真实 smt_mask 选核 + 保护显式 hint->llc_pref
 */

#ifndef NEURO_HOST_MOCK_AUDIT
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#endif

#include "include/neuro_abi.h"
#include "include/scx_compat.bpf.h"

char _license[] SEC("license") = "GPL";

/* ============================================================================
 * 1. 全局 rodata 参数（用户态加载前配置）与退出诊断记录 ([P0-01]/[P2-02])
 * ============================================================================ */

const volatile u32 nr_cpu_ids = 8;
const volatile u32 nr_llc_domains_ro = 2;
const volatile u32 switch_partial = 0;

/* 向用户态加载器 CO-RE 暴露准确内核标志位，避免用户态硬编码未定义内核枚举 [P0-01] */
const volatile u64 scx_flag_switch_partial_val = SCX_OPS_SWITCH_PARTIAL;

struct neuro_exit_record exit_record = {0};

/* 隐式行为画像与精确计数快照（独立 TASK_STORAGE，保持 neuro_task_ctx 128B ABI 零破坏 [P0-07]） */
struct neuro_task_profile {
    u64 avg_burst_ns;        /* 定点 EWMA (>> 2) 连续运行突发时长 */
    u64 last_wakeup_ns;      /* 最近唤醒时间 */
    u32 vol_yield_streak;    /* 连续主动让出计数 */
    u32 slice_hit_streak;    /* 连续打满时间片计数 */
    u8  acct_active;         /* 1=已计入 LLC active_rt/decode_cnt 快照 */
    u8  acct_tier;           /* 记账时的 tier 快照 */
    u8  acct_llc;            /* 记账时的 llc 快照 */
    u8  acct_queued;         /* 1=已计入 aps.queued_cnt */
    u8  acct_queued_tier;    /* 计入 queued_cnt 时的 tier 快照 */
    u8  has_explicit_llc;    /* 1=用户态显式设置了 hint->llc_pref，enqueue 不可覆盖 [P1-02] */
    u16 reserved;
};

/* 受管锁阻塞/释放协同请求（由推理运行时/uprobe 写入，在合法 struct_ops 上下文安全执行 PIP [P0-05]） */
struct neuro_pip_req {
    u32 blocked_lock_id;
    u32 released_lock_id;
};

/* 带自旋锁保护的每 LLC 带宽桶槽位（锁内仅做纯内存标量计算，严禁任何 kfunc [P0-08]/[V-07]） */
struct neuro_bw_bucket_slot {
    struct bpf_spin_lock lock;
    struct neuro_bw_bucket bucket;
};

/* 低域反饥饿服务时间戳哨兵（保障内核态 P2 救济 100% 数学可达且杜绝 5s Watchdog [P0-04]） */
struct neuro_rescue_watch {
    u64 last_be_serve_ns;
    u64 last_pf_serve_ns[NEURO_MAX_LLC_DOMAINS];
};

/* ============================================================================
 * 2. BPF Maps 定义 ([V-06] 零动态分配)
 * ============================================================================ */

struct {
    __uint(type, BPF_MAP_TYPE_TASK_STORAGE);
    __uint(map_flags, BPF_F_NO_PREALLOC);
    __type(key, int);
    __type(value, struct neuro_task_ctx);
} task_ctx_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_TASK_STORAGE);
    __uint(map_flags, BPF_F_NO_PREALLOC);
    __type(key, int);
    __type(value, struct neuro_task_profile);
} task_profile_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct neuro_cpu_ctx);
} cpu_ctx_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct neuro_sched_cfg);
} cfg_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct neuro_aps_domain_state);
} aps_state_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct neuro_rescue_watch);
} rescue_watch_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, NEURO_MAX_LLC_DOMAINS);
    __type(key, u32);
    __type(value, struct neuro_bw_bucket_slot);
} bw_bucket_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 4096);
    __type(key, u32);
    __type(value, struct neuro_lock_ctx);
} lock_ctx_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 16384);
    __type(key, u32);
    __type(value, struct neuro_pip_req);
} task_lock_hint_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 16384);
    __type(key, u32);
    __type(value, struct neuro_tier_hint);
} task_tier_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 1024);
    __type(key, u64);
    __type(value, struct neuro_tier_hint);
} cgroup_tier_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, NEURO_MAX_CPUS);
    __type(key, u32);
    __type(value, u32);
} cpu_llc_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct neuro_global_stats);
} global_stats_map SEC(".maps");

/* ============================================================================
 * 3. 安全 Map 查询、原子并发辅助与精确快照记账 ([V-03]/[V-04]/[V-07]/[V-08])
 * ============================================================================ */

static __always_inline struct neuro_sched_cfg *get_cfg(void)
{
    u32 zero = 0;
    return bpf_map_lookup_elem(&cfg_map, &zero);
}

static __always_inline struct neuro_aps_domain_state *get_aps(void)
{
    u32 zero = 0;
    return bpf_map_lookup_elem(&aps_state_map, &zero);
}

static __always_inline struct neuro_rescue_watch *get_rescue_watch(void)
{
    u32 zero = 0;
    return bpf_map_lookup_elem(&rescue_watch_map, &zero);
}

static __always_inline struct neuro_global_stats *get_gstats(void)
{
    u32 zero = 0;
    return bpf_map_lookup_elem(&global_stats_map, &zero);
}

static __always_inline struct neuro_cpu_ctx *get_this_cpu_ctx(void)
{
    u32 zero = 0;
    return bpf_map_lookup_elem(&cpu_ctx_map, &zero);
}

static __always_inline struct neuro_bw_bucket_slot *get_bw_slot(u32 llc)
{
    if (llc >= NEURO_MAX_LLC_DOMAINS)
        llc = 0U;
    return bpf_map_lookup_elem(&bw_bucket_map, &llc);
}

static __always_inline u32 get_cpu_llc(s32 cpu)
{
    u32 key = (cpu >= 0 && (u32)cpu < NEURO_MAX_CPUS) ? (u32)cpu : 0U;
    u32 *val = bpf_map_lookup_elem(&cpu_llc_map, &key);
    u32 llc = val ? *val : 0U;
    if (llc >= NEURO_MAX_LLC_DOMAINS)
        llc = 0U;
    return llc;
}

static __always_inline void stat_add(u64 *field, u64 delta)
{
    if (field)
        __sync_fetch_and_add(field, delta);
}

/* 有界 4 次 CAS 原子更新 flags，消除跨核 PIP 与本地修改标志位撕裂 [P0-08]/[V-02] */
static __always_inline void neuro_atomic_update_flags(u32 *flags_ptr, u32 clear_mask, u32 set_mask)
{
    NEURO_UNROLL
    for (u32 retry = 0; retry < 4U; retry++) {
        u32 old_v = *flags_ptr;
        u32 new_v = (old_v & ~clear_mask) | set_mask;
        if (__sync_val_compare_and_swap(flags_ptr, old_v, new_v) == old_v)
            return;
    }
    /* 保底原子置位 */
    if (set_mask)
        __sync_fetch_and_or(flags_ptr, set_mask);
}

/* 原子调整 LLC 活跃 RT/Decode/Prefill 计数（持 per-LLC spinlock 纯内存更新，锁内零 kfunc [P0-08]） */
static __always_inline void neuro_bw_adjust_active(u32 llc, u8 tier, s32 delta)
{
    struct neuro_bw_bucket_slot *slot = get_bw_slot(llc);
    if (!slot)
        return;

    bpf_spin_lock(&slot->lock);
    if (tier == NEURO_TIER_RT_CRITICAL) {
        if (delta > 0)
            slot->bucket.active_rt_cnt += (u32)delta;
        else if (slot->bucket.active_rt_cnt > 0U)
            slot->bucket.active_rt_cnt--;
    } else if (tier == NEURO_TIER_AI_DECODE) {
        if (delta > 0)
            slot->bucket.active_decode_cnt += (u32)delta;
        else if (slot->bucket.active_decode_cnt > 0U)
            slot->bucket.active_decode_cnt--;
    } else if (tier == NEURO_TIER_AI_PREFILL) {
        if (delta > 0)
            slot->bucket.active_prefill_cnt += (u32)delta;
        else if (slot->bucket.active_prefill_cnt > 0U)
            slot->bucket.active_prefill_cnt--;
    }
    bpf_spin_unlock(&slot->lock);
}

/* 原子推进带宽令牌桶状态机并读回最新状态（解锁后再由调用方唤醒空闲核 [P0-08]/[V-07]） */
static __always_inline s32 neuro_bw_step_locked(
    u32 llc,
    const struct neuro_sched_cfg *cfg,
    u64 now_ns,
    u32 *out_state,
    u32 *out_active_pf,
    u32 *out_max_conc,
    u32 *out_pload)
{
    struct neuro_bw_bucket_slot *slot = get_bw_slot(llc);
    s32 tr = 0;

    if (!slot || !cfg) {
        if (out_state) *out_state = NEURO_BW_NORMAL;
        if (out_active_pf) *out_active_pf = 0U;
        if (out_max_conc) *out_max_conc = 1U;
        if (out_pload) *out_pload = 0U;
        return 0;
    }

    bpf_spin_lock(&slot->lock);
    tr = neuro_bw_step_state(&slot->bucket, cfg, now_ns);
    if (out_state) *out_state = slot->bucket.bw_state;
    if (out_active_pf) *out_active_pf = slot->bucket.active_prefill_cnt;
    if (out_max_conc) *out_max_conc = slot->bucket.max_throttled_conc;
    if (out_pload) *out_pload = neuro_bw_pressure_load(&slot->bucket);
    bpf_spin_unlock(&slot->lock);
    return tr;
}

/* 固定步进相位对齐 APS 50ms 滑动窗口滚动 (与 C++/Rust 1:1 对齐 [P0-08]/[P1-03]) */
static __always_inline void neuro_aps_maybe_roll(
    struct neuro_aps_domain_state *aps,
    const struct neuro_sched_cfg *cfg,
    u64 now_ns)
{
    u64 win_start;
    u64 elapsed;
    u64 next_start;

    if (!aps || !cfg || !(cfg->flags & NEURO_CFG_F_ENABLE_APS))
        return;

    win_start = aps->win_start_ns;
    elapsed = (now_ns > win_start) ? (now_ns - win_start) : 0ULL;
    if (elapsed < cfg->aps_window_ns)
        return;

    /* 常规单步推进严格保持窗口相位不变；长时间空闲超过 2 个窗口则对齐至 now_ns (无热路径除法 [V-08]) */
    next_start = win_start + cfg->aps_window_ns;
    if (now_ns >= next_start + cfg->aps_window_ns)
        next_start = now_ns;

    if (__sync_val_compare_and_swap(&aps->win_start_ns, win_start, next_start) == win_start) {
        __sync_fetch_and_add(&aps->aps_epoch, 1U);
        __sync_lock_test_and_set(&aps->over_budget_mask, 0U);
        NEURO_UNROLL
        for (u32 d = 0; d < NEURO_MAX_TIERS; d++) {
            __sync_lock_test_and_set(&aps->used_ns[d], 0ULL);
        }
    }
}

/* 精确同步任务快照记账：当任务 Tier 或 LLC 变更时无漂移迁移活跃压力计数 [P0-07] */
static __always_inline void neuro_acct_migrate_if_active(
    struct neuro_task_profile *prof,
    u8 new_tier,
    u8 new_llc)
{
    if (!prof || !prof->acct_active)
        return;
    if (prof->acct_tier == new_tier && prof->acct_llc == new_llc)
        return;

    if (prof->acct_tier <= NEURO_TIER_AI_DECODE)
        neuro_bw_adjust_active(prof->acct_llc, prof->acct_tier, -1);
    if (new_tier <= NEURO_TIER_AI_DECODE)
        neuro_bw_adjust_active(new_llc, new_tier, 1);

    prof->acct_tier = new_tier;
    prof->acct_llc = new_llc;
}

/* 查询用户态显式 Phase Hint (使用 neuro_task_cgroup_id(p) 彻底修复 P0-02，保护 llc_pref 修复 P1-02) */
static __always_inline void neuro_apply_phase_hint(
    struct task_struct *p,
    struct neuro_task_ctx *t,
    struct neuro_task_profile *prof,
    const struct neuro_sched_cfg *cfg)
{
    u32 pid = p->pid;
    u32 tgid = p->tgid;
    struct neuro_tier_hint *hint;

    hint = bpf_map_lookup_elem(&task_tier_map, &pid);
    if (!hint && tgid != pid)
        hint = bpf_map_lookup_elem(&task_tier_map, &tgid);

    if (!hint) {
        u64 cgid = neuro_task_cgroup_id(p);
        if (cgid != 0ULL)
            hint = bpf_map_lookup_elem(&cgroup_tier_map, &cgid);
    }

    if (hint) {
        u32 d = (u32)(hint->tier & 3U);
        u8 new_llc = t->llc_home;

        if (hint->llc_pref < NEURO_MAX_LLC_DOMAINS) {
            new_llc = hint->llc_pref;
            if (prof)
                prof->has_explicit_llc = 1U;
        }
        neuro_acct_migrate_if_active(prof, (u8)d, new_llc);

        t->tier = (u8)d;
        t->llc_home = new_llc;
        t->base_prio = cfg->base_prio[d];
        if (t->eff_prio < t->base_prio || t->state == NEURO_TS_CREATED)
            t->eff_prio = t->base_prio;
        neuro_atomic_update_flags(&t->flags, 0U, NEURO_TF_EXPLICIT_TIER);
        if (hint->bw_weight_per_ms > 0U)
            t->bw_weight_per_ms = hint->bw_weight_per_ms;
        else if (d == NEURO_TIER_AI_PREFILL)
            t->bw_weight_per_ms = cfg->bw_default_prefill_cost_per_ms;
    }
}

/* 检查 SMT 物理核兄弟线程是否正在运行 Tier-0/1 (O(1) 无锁 per-CPU 查询 [P1-03]) */
static __always_inline bool neuro_sibling_running_high_tier(s32 cpu)
{
    u32 zero = 0;
    u32 sib;
    struct neuro_cpu_ctx *sib_ctx;

    if (cpu < 0 || nr_cpu_ids < 2U)
        return false;
    sib = ((u32)cpu) ^ 1U;
    if (sib >= nr_cpu_ids || sib >= NEURO_MAX_CPUS)
        return false;

    sib_ctx = bpf_map_lookup_percpu_elem(&cpu_ctx_map, &zero, sib);
    if (!sib_ctx || sib_ctx->is_idle)
        return false;
    return (sib_ctx->curr_tier <= NEURO_TIER_AI_DECODE);
}

/* 带宽令牌桶解除节流时主动唤醒本 LLC 最多 2 个空闲核（严格在 spinlock 外执行 [V-07]/[V-13]） */
static __always_inline void neuro_bw_unthrottle_wake(
    u32 llc,
    struct neuro_global_stats *gs)
{
    s32 q_throt = scx_bpf_dsq_nr_queued(NEURO_DSQ_PREFILL_THROTTLED(llc));
    s32 q_norm  = scx_bpf_dsq_nr_queued(NEURO_DSQ_PREFILL_NORMAL(llc));
    s32 queued  = q_throt + q_norm;
    const struct cpumask *idle_mask;
    s32 cpu;

    if (queued <= 0)
        return;

    idle_mask = scx_bpf_get_idle_cpumask();
    if (!idle_mask)
        return;

    NEURO_UNROLL
    for (u32 k = 0; k < 2U; k++) {
        if ((s32)k >= queued)
            break;
        cpu = scx_bpf_pick_idle_cpu(idle_mask, 0);
        if (cpu >= 0) {
            scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
            if (gs)
                stat_add(&gs->nr_bw_unthrottle_kicks, 1ULL);
        } else {
            break;
        }
    }

    scx_bpf_put_idle_cpumask(idle_mask);
}

/* ============================================================================
 * 4. 有界链优先级继承 Bounded-Chain PIP (__noinline 子程序防展开膨胀 [P0-05/06/P1-01])
 * ============================================================================ */

static __noinline int neuro_pip_boost_chain(
    struct neuro_task_ctx *waiter,
    u32 target_lock_id,
    const struct neuro_sched_cfg *cfg,
    u64 now_ns)
{
    struct neuro_global_stats *gs = get_gstats();
    u32 cur_lock_id = target_lock_id;
    u16 boost_prio;
    u8  waiter_tier;
    u32 visited[NEURO_PIP_MAX_DEPTH] = {0};

    if (!waiter || !cfg || !(cfg->flags & NEURO_CFG_F_ENABLE_PIP))
        return 0;

    boost_prio  = waiter->eff_prio;
    waiter_tier = waiter->tier & 3U;
    waiter->blocked_on_lock_id = target_lock_id;

    for (u32 depth = 0; depth < NEURO_PIP_MAX_DEPTH; depth++) {
        struct neuro_lock_ctx *lctx = bpf_map_lookup_elem(&lock_ctx_map, &cur_lock_id);
        struct task_struct *owner_task;
        struct neuro_task_ctx *owner;
        u32 owner_pid;
        u32 next_lock_id = 0U;
        bool cycle = false;

        if (!lctx)
            return 0;

        if (boost_prio > lctx->inherited_prio) {
            lctx->inherited_prio = boost_prio;
            lctx->top_waiter_pid = waiter->pid;
            /* [P0-06] 同步记录该锁最高等待者所属域，支持嵌套解锁精准回退 Partition Inheritance */
            neuro_lock_set_inherited_tier(lctx, waiter_tier);
        }
        if ((u8)(depth + 1U) > lctx->max_chain_depth_seen)
            lctx->max_chain_depth_seen = (u8)(depth + 1U);

        owner_pid = lctx->owner_pid;
        if (owner_pid == 0U)
            return 0;

        if (owner_pid == waiter->pid) {
            lctx->flags |= NEURO_LF_DEADLOCK_DETECTED;
            if (gs)
                stat_add(&gs->nr_pip_deadlocks, 1ULL);
            return -35; /* -EDEADLK */
        }
        for (u32 j = 0; j < NEURO_PIP_MAX_DEPTH; j++) {
            if (j < depth && visited[j] == owner_pid) {
                cycle = true;
                break;
            }
        }
        if (cycle) {
            lctx->flags |= NEURO_LF_DEADLOCK_DETECTED;
            if (gs)
                stat_add(&gs->nr_pip_deadlocks, 1ULL);
            return -35; /* -EDEADLK */
        }
        visited[depth] = owner_pid;

        owner_task = bpf_task_from_pid((s32)owner_pid);
        if (!owner_task)
            return 0;

        owner = bpf_task_storage_get(&task_ctx_map, owner_task, NULL, 0);
        if (owner) {
            if (boost_prio > owner->pip_prio) {
                u32 set_bits = (((u32)waiter_tier) << NEURO_TF_PIP_TIER_SHIFT)
                             | NEURO_TF_PIP_BILLING
                             | NEURO_TF_PIP_BOOSTED;
                owner->pip_prio = boost_prio;
                neuro_atomic_update_flags(&owner->flags, NEURO_TF_PIP_TIER_MASK, set_bits);
                __sync_fetch_and_add(&lctx->pip_boost_cnt, 1U);
                if (gs)
                    stat_add(&gs->nr_pip_boosts, 1ULL);

                neuro_calc_eff_prio_ex(owner, cfg, now_ns, 0U);
                if (owner->state == NEURO_TS_QUEUED && owner->last_cpu < NEURO_MAX_CPUS) {
                    scx_bpf_kick_cpu((s32)owner->last_cpu, SCX_KICK_PREEMPT);
                    if (gs)
                        stat_add(&gs->nr_preempt_kicks, 1ULL);
                }
            }
            next_lock_id = owner->blocked_on_lock_id;
        }

        bpf_task_release(owner_task); /* 严格配对释放 [V-13] */

        if (next_lock_id == 0U)
            return 0;

        cur_lock_id = next_lock_id;
    }

    {
        struct neuro_lock_ctx *tl = bpf_map_lookup_elem(&lock_ctx_map, &target_lock_id);
        if (tl)
            tl->flags |= NEURO_LF_DEPTH_CAPPED;
    }
    if (gs)
        stat_add(&gs->nr_pip_depth_capped, 1ULL);
    return 0;
}

/* [P0-06]/[P1-01] __noinline 嵌套释锁：精准恢复次高剩余锁的 pip_prio 与 Partition Inheritance 计费域 */
static __noinline void neuro_pip_on_unlock(
    struct neuro_task_ctx *owner,
    struct neuro_lock_ctx *released_lock,
    const struct neuro_sched_cfg *cfg,
    u64 now_ns)
{
    u16 new_pip_prio = 0U;
    u8  best_pip_tier = NEURO_TIER_BEST_EFFORT;
    u8  has_best_tier = 0U;
    u8  new_cnt = 0U;

    if (!owner || !released_lock || !cfg)
        return;

    for (u32 i = 0; i < NEURO_MAX_HELD_LOCKS; i++) {
        u32 lid = owner->held_locks[i];
        struct neuro_lock_ctx *other;

        if (lid == 0U)
            continue;
        if (lid == released_lock->lock_id) {
            owner->held_locks[i] = 0U;
            continue;
        }
        new_cnt++;
        other = bpf_map_lookup_elem(&lock_ctx_map, &lid);
        if (other && other->inherited_prio > new_pip_prio) {
            new_pip_prio = other->inherited_prio;
            if (other->flags & NEURO_LF_INHERITED_VALID) {
                best_pip_tier = neuro_lock_get_inherited_tier(other);
                has_best_tier = 1U;
            }
        }
    }

    owner->held_lock_cnt = new_cnt;
    owner->pip_prio = new_pip_prio;
    if (new_pip_prio == 0U) {
        neuro_atomic_update_flags(
            &owner->flags,
            NEURO_TF_PIP_BOOSTED | NEURO_TF_PIP_BILLING | NEURO_TF_PIP_TIER_MASK,
            0U);
    } else if (has_best_tier) {
        /* 关键修复 [P0-06]：释放 RT 锁后精确将计费域回退为次高剩余锁所属域，绝不继续盗刷 RT 预算 */
        neuro_atomic_update_flags(
            &owner->flags,
            NEURO_TF_PIP_TIER_MASK,
            (((u32)(best_pip_tier & 3U)) << NEURO_TF_PIP_TIER_SHIFT) | NEURO_TF_PIP_BILLING | NEURO_TF_PIP_BOOSTED);
    }

    released_lock->owner_pid = 0U;
    if (released_lock->waiter_cnt == 0U) {
        released_lock->inherited_prio = 0U;
        released_lock->top_waiter_pid = 0U;
        neuro_lock_clear_inherited_tier(released_lock);
    }

    neuro_calc_eff_prio_ex(owner, cfg, now_ns, 0U);
}

/* 在合法 struct_ops 原子上下文消费受管锁释放请求 [P0-05] */
static __always_inline void neuro_check_pip_unlock_hint(
    struct neuro_task_ctx *t,
    const struct neuro_sched_cfg *cfg,
    u64 now_ns)
{
    u32 pid;
    struct neuro_pip_req *req;
    u32 rel_id;

    if (!t || !cfg || !(cfg->flags & NEURO_CFG_F_ENABLE_PIP))
        return;
    pid = t->pid;
    req = bpf_map_lookup_elem(&task_lock_hint_map, &pid);
    if (!req)
        return;

    rel_id = __sync_lock_test_and_set(&req->released_lock_id, 0U);
    if (rel_id != 0U) {
        struct neuro_lock_ctx *lctx = bpf_map_lookup_elem(&lock_ctx_map, &rel_id);
        if (lctx && lctx->owner_pid == pid)
            neuro_pip_on_unlock(t, lctx, cfg, now_ns);
    }
}

/* ============================================================================
 * 5. sched_ext_ops 核心调度回调实现 (RFC-001 §7.5)
 * ============================================================================ */

/* 5.1 init_task(): 预创建双 TASK_STORAGE，绑定显式或默认 Tier */
s32 BPF_STRUCT_OPS(neuro_init_task, struct task_struct *p,
                   struct scx_init_task_args *args)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_task_ctx *t;
    struct neuro_task_profile *prof;
    u64 now_ns = neuro_scx_now_ns();
    u32 d = NEURO_TIER_BEST_EFFORT;

    (void)args;
    if (!cfg)
        return 0;

    t = bpf_task_storage_get(&task_ctx_map, p, NULL, BPF_LOCAL_STORAGE_GET_F_CREATE);
    if (!t)
        return -12; /* -ENOMEM */

    prof = bpf_task_storage_get(&task_profile_map, p, NULL, BPF_LOCAL_STORAGE_GET_F_CREATE);
    if (prof) {
        prof->avg_burst_ns = 1000000ULL;
        prof->last_wakeup_ns = now_ns;
        prof->vol_yield_streak = 0U;
        prof->slice_hit_streak = 0U;
        prof->acct_active = 0U;
        prof->acct_tier = (u8)d;
        prof->acct_llc = 0U;
        prof->acct_queued = 0U;
        prof->acct_queued_tier = (u8)d;
        prof->has_explicit_llc = 0U;
        prof->reserved = 0U;
    }

    t->pid = p->pid;
    t->tgid = p->tgid;
    t->tier = (u8)d;
    t->state = NEURO_TS_CREATED;
    t->held_lock_cnt = 0U;
    t->llc_home = (u8)get_cpu_llc(scx_bpf_task_cpu(p));
    t->base_prio = cfg->base_prio[d];
    t->eff_prio = cfg->base_prio[d];
    t->pip_prio = 0U;
    t->last_cpu = (u16)scx_bpf_task_cpu(p);
    t->flags = 0U;
    t->blocked_on_lock_id = 0U;
    t->bw_weight_per_ms = 512U;
    t->ready_since_ns = now_ns;
    t->last_run_at_ns = now_ns;
    t->last_mig_ns = 0ULL;
    t->win_runtime_ns = 0ULL;
    t->debt_ns = 0ULL;
    t->slice_rem_ns = cfg->base_slice_ns[d];
    t->vtime_key = neuro_encode_vtime_key(t->eff_prio, now_ns);
    t->aps_epoch = 0U;
    t->mig_count = 0U;

    for (u32 i = 0; i < NEURO_MAX_HELD_LOCKS; i++)
        t->held_locks[i] = 0U;

    neuro_apply_phase_hint(p, t, prof, cfg);
    return 0;
}

/* 5.2 exit_task(): 清理孤儿锁 + 回收任何残留活跃/排队快照计数 [P0-07]/[P1-01] */
void BPF_STRUCT_OPS(neuro_exit_task, struct task_struct *p,
                    struct scx_exit_task_args *args)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    struct neuro_task_profile *prof = bpf_task_storage_get(&task_profile_map, p, NULL, 0);
    u64 now_ns = neuro_scx_now_ns();

    (void)args;
    if (!t)
        return;

    /* 回收快照计数，确保异常退出零泄漏 */
    if (prof) {
        if (prof->acct_active) {
            if (prof->acct_tier <= NEURO_TIER_AI_DECODE)
                neuro_bw_adjust_active(prof->acct_llc, prof->acct_tier, -1);
            prof->acct_active = 0U;
        }
        if (prof->acct_queued && aps) {
            u32 qd = prof->acct_queued_tier & 3U;
            if (aps->queued_cnt[qd] > 0U)
                __sync_fetch_and_sub(&aps->queued_cnt[qd], 1U);
            prof->acct_queued = 0U;
        }
    }

    /* 释放孤儿锁（调用 __noinline neuro_pip_on_unlock 杜绝 8x8 双层展开 [P1-01]） */
    if (cfg && t->held_lock_cnt > 0U) {
        for (u32 i = 0; i < NEURO_MAX_HELD_LOCKS; i++) {
            u32 lid = t->held_locks[i];
            if (lid != 0U) {
                struct neuro_lock_ctx *lctx = bpf_map_lookup_elem(&lock_ctx_map, &lid);
                if (lctx && lctx->owner_pid == t->pid)
                    neuro_pip_on_unlock(t, lctx, cfg, now_ns);
                t->held_locks[i] = 0U;
            }
        }
    }

    t->state = NEURO_TS_EXITED;
}

/* 5.3 runnable(): 与 quiescent() 严格 1:1 成对维护 LLC 活跃压力计数，不随快路径跳过 [P0-07] */
void BPF_STRUCT_OPS(neuro_runnable, struct task_struct *p, u64 enq_flags)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    struct neuro_task_profile *prof = bpf_task_storage_get(&task_profile_map, p, NULL, 0);
    u64 now_ns = neuro_scx_now_ns();

    (void)enq_flags;
    if (!cfg || !t || !prof)
        return;

    neuro_apply_phase_hint(p, t, prof, cfg);

    if (!prof->acct_active) {
        u8 d = t->tier & 3U;
        u8 llc = t->llc_home;
        if (llc >= NEURO_MAX_LLC_DOMAINS)
            llc = 0U;
        if (d <= NEURO_TIER_AI_DECODE)
            neuro_bw_adjust_active(llc, d, 1);
        prof->acct_active = 1U;
        prof->acct_tier = d;
        prof->acct_llc = llc;
    }

    t->ready_since_ns = now_ns;
    t->blocked_on_lock_id = 0U;
    prof->last_wakeup_ns = now_ns;
}

/* 5.4 select_cpu(): 强校验 cpus_ptr + 真实 smt_mask 选核 + 分层防乒乓 [P0-03]/[P1-01]/[P1-05] */
s32 BPF_STRUCT_OPS(neuro_select_cpu, struct task_struct *p, s32 prev_cpu,
                   u64 wake_flags)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    struct neuro_global_stats *gs = get_gstats();
    u64 now_ns = neuro_scx_now_ns();
    bool is_idle = false;
    bool prev_allowed;
    s32 cpu = prev_cpu;
    u32 d;

    if (!cfg || !t)
        return scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);

    d = (u32)(t->tier & 3U);

    /* [P0-03] 所有复用 prev_cpu 的路径必须先通过 p->cpus_ptr 合法性校验，杜绝 scx_ops_error */
    prev_allowed = (prev_cpu >= 0 && (u32)prev_cpu < nr_cpu_ids &&
                    bpf_cpumask_test_cpu((u32)prev_cpu, p->cpus_ptr));

    /* 1. 防乒乓：缓存热态或迁移冷却期内优先原地复用合法 prev_cpu */
    if ((cfg->flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG) && prev_allowed) {
        u64 since_run = (now_ns > t->last_run_at_ns) ? (now_ns - t->last_run_at_ns) : 0ULL;
        u64 since_mig = (now_ns > t->last_mig_ns) ? (now_ns - t->last_mig_ns) : cfg->mig_cooldown_ns;

        if ((since_run < cfg->cache_hot_ns[d] || since_mig < cfg->mig_cooldown_ns) &&
            scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
            is_idle = true;
            cpu = prev_cpu;
            goto picked_idle;
        }
        /* [P1-05] 仅对低优 Prefill/BE 施加冷却留核，Tier-0/1 可继续在同 LLC 寻找全空闲物理核 */
        if (since_mig < cfg->mig_cooldown_ns && d >= NEURO_TIER_AI_PREFILL) {
            if (gs)
                stat_add(&gs->nr_mig_blocked_cooldown, 1ULL);
            return prev_cpu;
        }
    }

    /* 2. SMT 物理核隔离：真实使用 smt_mask + any_and_distribute 优先全空闲物理核 [P1-01]/[V-13] */
    if ((cfg->flags & NEURO_CFG_F_ENABLE_SMT_ISOLATION) && d <= NEURO_TIER_AI_DECODE) {
        s32 smt_cpu = neuro_pick_idle_smt_cpu(p, nr_cpu_ids);
        if (smt_cpu >= 0) {
            cpu = smt_cpu;
            is_idle = true;
            if (gs)
                stat_add(&gs->nr_smt_isolated_picks, 1ULL);
            goto picked_idle;
        }
    }

    /* 3. 标准空闲核选取（内核内置保证在 p->cpus_ptr 内） */
    cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);

picked_idle:
    /* Tier-0 RT_CRITICAL 且非 Bankruptcy 态命中空闲核直通 SCX_DSQ_LOCAL (FIFO) [V-14] */
    if (is_idle && d == NEURO_TIER_RT_CRITICAL && !(t->flags & NEURO_TF_BANKRUPT)) {
        neuro_calc_eff_prio_ex(t, cfg, now_ns, 1U);
        neuro_scx_dsq_insert(p, SCX_DSQ_LOCAL, cfg->base_slice_ns[0], SCX_ENQ_PREEMPT);
        if (gs)
            stat_add(&gs->nr_local_fast_paths, 1ULL);
    }
    return cpu;
}

/* 5.5 enqueue(): 定点老化 + APS/BW 联合路由 + 单调 vtime_key 入队 ([V-10]/[V-14]/[P1-02]) */
void BPF_STRUCT_OPS(neuro_enqueue, struct task_struct *p, u64 enq_flags)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_global_stats *gs = get_gstats();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    struct neuro_task_profile *prof = bpf_task_storage_get(&task_profile_map, p, NULL, 0);
    u64 now_ns = neuro_scx_now_ns();
    u64 slice;
    u64 dsq_id;
    u32 d;
    u32 llc;
    u32 bw_state = NEURO_BW_NORMAL;
    s32 bw_tr;

    if (gs)
        stat_add(&gs->nr_enqueues, 1ULL);

    /* [V-03] 判空安全降级 */
    if (!cfg || !t) {
        neuro_scx_dsq_insert(p, SCX_DSQ_GLOBAL, SCX_SLICE_DFL, enq_flags);
        if (gs)
            stat_add(&gs->nr_fallback_global, 1ULL);
        return;
    }

    neuro_apply_phase_hint(p, t, prof, cfg);
    neuro_check_pip_unlock_hint(t, cfg, now_ns);

    d = (u32)(t->tier & 3U);
    /* [P1-02] 仅当未显式指定 hint->llc_pref 时才自动跟随当前核更新 llc_home */
    if (!prof || !prof->has_explicit_llc) {
        u32 cur_llc = get_cpu_llc(scx_bpf_task_cpu(p));
        neuro_acct_migrate_if_active(prof, (u8)d, (u8)cur_llc);
        t->llc_home = (u8)cur_llc;
    }
    llc = t->llc_home;
    if (llc >= NEURO_MAX_LLC_DOMAINS)
        llc = 0U;

    t->state = NEURO_TS_QUEUED;
    if (aps) {
        neuro_aps_maybe_roll(aps, cfg, now_ns);
        if (prof && !prof->acct_queued) {
            __sync_fetch_and_add(&aps->queued_cnt[d], 1U);
            prof->acct_queued = 1U;
            prof->acct_queued_tier = (u8)d;
        }
    }

    /* 原子步进每 LLC 带宽令牌桶（锁内纯内存，锁外唤醒 [P0-08]/[V-07]） */
    bw_tr = neuro_bw_step_locked(llc, cfg, now_ns, &bw_state, NULL, NULL, NULL);
    if (bw_tr == -1 && gs)
        stat_add(&gs->nr_bw_throttles, 1ULL);
    else if (bw_tr == 1)
        neuro_bw_unthrottle_wake(llc, gs);

    /* 定点防饥饿老化 + 债务半衰 + PIP 取最大 */
    neuro_calc_eff_prio_ex(t, cfg, now_ns, (enq_flags & SCX_ENQ_WAKEUP) ? 1U : 0U);
    t->vtime_key = neuro_encode_vtime_key(t->eff_prio, now_ns);

    /* 计算本次切片 */
    slice = cfg->base_slice_ns[d];
    if (t->flags & NEURO_TF_STARVATION_RESCUE) {
        slice = cfg->rescue_slice_ns;
    } else if (d == NEURO_TIER_AI_PREFILL &&
               (cfg->flags & NEURO_CFG_F_ENABLE_BW_TB) &&
               bw_state == NEURO_BW_THROTTLED) {
        slice = cfg->prefill_throttled_slice_ns;
    }
    if ((cfg->flags & NEURO_CFG_F_ENABLE_APS) && (t->flags & NEURO_TF_APS_PENALIZED)) {
        slice >>= 1;
        if (slice < cfg->min_granularity_ns)
            slice = cfg->min_granularity_ns;
    }
    t->slice_rem_ns = slice;

    /* [V-10] Bankruptcy 软熔断降级至 BE_FALLBACK 尾部，保留 Liveness Floor */
    if ((cfg->flags & NEURO_CFG_F_ENABLE_APS) &&
        (t->flags & NEURO_TF_BANKRUPT) &&
        !(t->flags & NEURO_TF_PIP_BOOSTED)) {
        u64 bankrupt_key = neuro_encode_vtime_key(10U, now_ns);
        neuro_scx_dsq_insert_vtime(p, NEURO_DSQ_BE_FALLBACK, slice, bankrupt_key, enq_flags);
        return;
    }

    /* 1. 防饥饿逃逸进入 NEURO_DSQ_RESCUE（已域级超支或背负债务的任务禁止滥用 Rescue [P1-QA-04]） */
    if ((t->flags & NEURO_TF_STARVATION_RESCUE) &&
        t->debt_ns == 0ULL &&
        !(aps && (cfg->flags & NEURO_CFG_F_ENABLE_APS) && (aps->over_budget_mask & (1U << d)))) {
        neuro_scx_dsq_insert_vtime(p, NEURO_DSQ_RESCUE, slice, t->vtime_key, enq_flags);
        return;
    }

    /* 2. Tier-0 RT_CRITICAL 或 PIP 抬升至 RT 级 */
    if (d == NEURO_TIER_RT_CRITICAL ||
        ((t->flags & NEURO_TF_PIP_BOOSTED) && t->eff_prio >= cfg->base_prio[NEURO_TIER_RT_CRITICAL])) {
        s32 cpu = scx_bpf_task_cpu(p);
        bool t0_over = (aps && (cfg->flags & NEURO_CFG_F_ENABLE_APS) &&
                        (aps->over_budget_mask & (1U << NEURO_TIER_RT_CRITICAL)));
        if (!t0_over && cpu >= 0 && bpf_cpumask_test_cpu((u32)cpu, p->cpus_ptr) &&
            scx_bpf_test_and_clear_cpu_idle(cpu)) {
            neuro_scx_dsq_insert(p, SCX_DSQ_LOCAL_ON | (u64)cpu, slice, enq_flags | SCX_ENQ_PREEMPT);
            scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT);
            if (gs)
                stat_add(&gs->nr_preempt_kicks, 1ULL);
        } else {
            neuro_scx_dsq_insert_vtime(p, NEURO_DSQ_RT_OVERFLOW, slice, t->vtime_key, enq_flags);
            if (cpu >= 0) {
                scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT);
                if (gs)
                    stat_add(&gs->nr_preempt_kicks, 1ULL);
            }
        }
        return;
    }

    /* 3. Tier-1 AI_DECODE 或 PIP 抬升至 Decode 级 */
    if (d == NEURO_TIER_AI_DECODE ||
        ((t->flags & NEURO_TF_PIP_BOOSTED) && t->eff_prio >= cfg->base_prio[NEURO_TIER_AI_DECODE])) {
        s32 cpu = scx_bpf_task_cpu(p);
        dsq_id = NEURO_DSQ_DECODE_SHARED(llc);
        neuro_scx_dsq_insert_vtime(p, dsq_id, slice, t->vtime_key, enq_flags);
        if (cpu >= 0) {
            scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT);
            if (gs)
                stat_add(&gs->nr_preempt_kicks, 1ULL);
        }
        return;
    }

    /* 4. Tier-2 AI_PREFILL（依据带宽令牌桶状态分流 NORMAL vs THROTTLED） */
    if (d == NEURO_TIER_AI_PREFILL) {
        if ((cfg->flags & NEURO_CFG_F_ENABLE_BW_TB) && bw_state == NEURO_BW_THROTTLED) {
            neuro_atomic_update_flags(&t->flags, 0U, NEURO_TF_BW_THROTTLED);
            dsq_id = NEURO_DSQ_PREFILL_THROTTLED(llc);
        } else {
            neuro_atomic_update_flags(&t->flags, NEURO_TF_BW_THROTTLED, 0U);
            dsq_id = NEURO_DSQ_PREFILL_NORMAL(llc);
        }
        neuro_scx_dsq_insert_vtime(p, dsq_id, slice, t->vtime_key, enq_flags);
        return;
    }

    /* 5. Tier-3 BEST_EFFORT */
    neuro_scx_dsq_insert_vtime(p, NEURO_DSQ_BE_FALLBACK, slice, t->vtime_key, enq_flags);
}

/* 5.6 dispatch(): P1~P6 确定性序位 + 数学可达防饥饿救济 + 节流残余清扫 + SMT 避让 [P0-04]/[P1-03] */
void BPF_STRUCT_OPS(neuro_dispatch, s32 cpu, struct task_struct *prev)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_rescue_watch *watch = get_rescue_watch();
    struct neuro_global_stats *gs = get_gstats();
    struct neuro_cpu_ctx *cctx = get_this_cpu_ctx();
    u64 now_ns = neuro_scx_now_ns();
    u32 llc = get_cpu_llc(cpu);
    u32 bw_state = NEURO_BW_NORMAL;
    u32 active_pf = 0U;
    u32 max_conc = 1U;
    u32 p_load = 0U;
    u32 nr_llcs;
    bool use_aps;
    bool use_bw;
    bool use_smt;
    bool smt_block_low;
    bool be_guaranteed;
    s32 bw_tr;

    (void)prev;
    if (gs)
        stat_add(&gs->nr_dispatches, 1ULL);
    if (!cfg) {
        neuro_scx_dsq_move_to_local(SCX_DSQ_GLOBAL);
        return;
    }

    if (aps)
        neuro_aps_maybe_roll(aps, cfg, now_ns);

    use_aps = (cfg->flags & NEURO_CFG_F_ENABLE_APS) != 0U;
    use_bw  = (cfg->flags & NEURO_CFG_F_ENABLE_BW_TB) != 0U;
    use_smt = (cfg->flags & NEURO_CFG_F_ENABLE_SMT_ISOLATION) != 0U;

    bw_tr = neuro_bw_step_locked(llc, cfg, now_ns, &bw_state, &active_pf, &max_conc, &p_load);
    if (bw_tr == 1)
        neuro_bw_unthrottle_wake(llc, gs);
    else if (bw_tr == -1 && gs)
        stat_add(&gs->nr_bw_throttles, 1ULL);

    /* P1: DSQ_RT_OVERFLOW */
    if (neuro_scx_dsq_move_to_local(NEURO_DSQ_RT_OVERFLOW))
        return;

    /* P2: DSQ_RESCUE + 确定性反饥饿保底通道 (100% 数学可达，杜绝 5s Watchdog 卸载 [P0-04]) */
    if (neuro_scx_dsq_move_to_local(NEURO_DSQ_RESCUE)) {
        if (cctx)
            cctx->rescue_cnt++;
        if (gs)
            stat_add(&gs->nr_starvation_rescues, 1ULL);
        return;
    }
    if ((cfg->flags & NEURO_CFG_F_ENABLE_AGING_RESCUE) && watch) {
        u64 be_idle = (now_ns > watch->last_be_serve_ns) ? (now_ns - watch->last_be_serve_ns) : 0ULL;
        if (scx_bpf_dsq_nr_queued(NEURO_DSQ_BE_FALLBACK) > 0 &&
            be_idle >= cfg->starve_thresh_ns[NEURO_TIER_BEST_EFFORT]) {
            if (neuro_scx_dsq_move_to_local(NEURO_DSQ_BE_FALLBACK)) {
                watch->last_be_serve_ns = now_ns;
                if (cctx)
                    cctx->rescue_cnt++;
                if (gs)
                    stat_add(&gs->nr_starvation_rescues, 1ULL);
                return;
            }
        }
        u64 pf_idle = (now_ns > watch->last_pf_serve_ns[llc]) ? (now_ns - watch->last_pf_serve_ns[llc]) : 0ULL;
        if (pf_idle >= (cfg->starve_thresh_ns[NEURO_TIER_AI_PREFILL] << 1)) {
            if (neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_THROTTLED(llc)) ||
                neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_NORMAL(llc))) {
                watch->last_pf_serve_ns[llc] = now_ns;
                if (cctx)
                    cctx->rescue_cnt++;
                if (gs)
                    stat_add(&gs->nr_starvation_rescues, 1ULL);
                return;
            }
        }
    }

    /* P3: Tier-1 超支时先放行守规 BE 守住 10% 底线，随后消费本 LLC DSQ_DECODE_SHARED(llc) [P1-03] */
    be_guaranteed = (use_aps && aps &&
                     !(aps->over_budget_mask & (1U << NEURO_TIER_BEST_EFFORT)) &&
                     aps->queued_cnt[NEURO_TIER_BEST_EFFORT] > 0U);
    if (be_guaranteed && (aps->over_budget_mask & (1U << NEURO_TIER_AI_DECODE))) {
        if (neuro_scx_dsq_move_to_local(NEURO_DSQ_BE_FALLBACK)) {
            if (watch)
                watch->last_be_serve_ns = now_ns;
            return;
        }
    }
    if (neuro_scx_dsq_move_to_local(NEURO_DSQ_DECODE_SHARED(llc)))
        return;

    /* SMT 物理核避让检查：兄弟核运行 RT/Decode 时避免启动重访存 Prefill [P1-03] */
    smt_block_low = use_smt && neuro_sibling_running_high_tier(cpu);

    /* P4: APS 保障优先检查 + 带宽令牌桶联合门控 (节流态亦清扫残留 PREFILL_NORMAL 杜绝孤岛 [P0-04]) */
    if (be_guaranteed && (aps->over_budget_mask & (1U << NEURO_TIER_AI_PREFILL))) {
        if (neuro_scx_dsq_move_to_local(NEURO_DSQ_BE_FALLBACK)) {
            if (watch)
                watch->last_be_serve_ns = now_ns;
            return;
        }
    }

    if (!smt_block_low) {
        if (!use_bw || bw_state == NEURO_BW_NORMAL) {
            if (neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_NORMAL(llc)) ||
                neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_THROTTLED(llc))) {
                if (watch)
                    watch->last_pf_serve_ns[llc] = now_ns;
                return;
            }
        } else {
            if (active_pf < max_conc || p_load == 0U) {
                /* [P0-04] 节流态同时清扫残留 PREFILL_NORMAL，防止切换瞬间遗留任务永久滞留 */
                if (neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_THROTTLED(llc)) ||
                    neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_NORMAL(llc))) {
                    if (watch)
                        watch->last_pf_serve_ns[llc] = now_ns;
                    return;
                }
            }
        }
    }

    /* P5: DSQ_BE_FALLBACK */
    if (!smt_block_low || (watch && now_ns > watch->last_be_serve_ns + 8000000ULL)) {
        if (neuro_scx_dsq_move_to_local(NEURO_DSQ_BE_FALLBACK)) {
            if (watch)
                watch->last_be_serve_ns = now_ns;
            return;
        }
    }

    /* P6: 有界防抖动跨 LLC Work-Stealing (NEURO_STEAL_MAX_PROBES = 4, 最小间隔 500us) */
    nr_llcs = cfg->nr_llc_domains;
    if (nr_llcs > 1U && nr_llcs <= NEURO_MAX_LLC_DOMAINS) {
        bool allow_steal = true;
        u32 thresh = (cfg->flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG)
                   ? (u32)cfg->mig_imbalance_thresh : 1U;

        if ((cfg->flags & NEURO_CFG_F_ENABLE_ANTI_PINGPONG) && cctx &&
            cctx->last_steal_ns > 0ULL &&
            now_ns > cctx->last_steal_ns &&
            (now_ns - cctx->last_steal_ns) < NEURO_DFL_STEAL_COOLDOWN_NS) {
            allow_steal = false;
        }

        if (allow_steal) {
            NEURO_UNROLL
            for (u32 i = 0; i < NEURO_STEAL_MAX_PROBES; i++) {
                u32 probe_llc;
                u32 pb_state = NEURO_BW_NORMAL;
                if (i + 1U >= nr_llcs)
                    break;
                probe_llc = llc + 1U + i;
                if (probe_llc >= nr_llcs)
                    probe_llc -= nr_llcs;
                if (probe_llc >= NEURO_MAX_LLC_DOMAINS)
                    probe_llc = 0U;

                if (scx_bpf_dsq_nr_queued(NEURO_DSQ_DECODE_SHARED(probe_llc)) >= (s32)thresh &&
                    neuro_scx_dsq_move_to_local(NEURO_DSQ_DECODE_SHARED(probe_llc))) {
                    if (cctx) {
                        cctx->last_steal_ns = now_ns;
                        cctx->steal_success_cnt++;
                    }
                    if (gs)
                        stat_add(&gs->nr_steal_success, 1ULL);
                    return;
                }

                if (!smt_block_low) {
                    (void)neuro_bw_step_locked(probe_llc, cfg, now_ns, &pb_state, NULL, NULL, NULL);
                    if ((!use_bw || pb_state == NEURO_BW_NORMAL) &&
                        scx_bpf_dsq_nr_queued(NEURO_DSQ_PREFILL_NORMAL(probe_llc)) >= (s32)thresh &&
                        neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_NORMAL(probe_llc))) {
                        if (watch)
                            watch->last_pf_serve_ns[probe_llc] = now_ns;
                        if (cctx) {
                            cctx->last_steal_ns = now_ns;
                            cctx->steal_success_cnt++;
                        }
                        if (gs)
                            stat_add(&gs->nr_steal_success, 1ULL);
                        return;
                    }
                }
            }
        }
    }

    /* SMT 长等保底与安全全局兜底 */
    if (smt_block_low && watch && now_ns > watch->last_pf_serve_ns[llc] + 15000000ULL &&
        (!use_bw || bw_state == NEURO_BW_NORMAL)) {
        if (neuro_scx_dsq_move_to_local(NEURO_DSQ_PREFILL_NORMAL(llc))) {
            watch->last_pf_serve_ns[llc] = now_ns;
            return;
        }
    }
    neuro_scx_dsq_move_to_local(SCX_DSQ_GLOBAL);
}

/* 5.7 running(): 精确配对扣减 queued_cnt、更新迁移与 Prefill 并发计数、阶段定向拉频 */
void BPF_STRUCT_OPS(neuro_running, struct task_struct *p)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_global_stats *gs = get_gstats();
    struct neuro_cpu_ctx *cctx = get_this_cpu_ctx();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    struct neuro_task_profile *prof = bpf_task_storage_get(&task_profile_map, p, NULL, 0);
    s32 cpu = scx_bpf_task_cpu(p);
    u64 now_ns = neuro_scx_now_ns();
    u32 llc = get_cpu_llc(cpu);
    u32 d;

    if (!cfg || !t)
        return;

    d = (u32)(t->tier & 3U);

    if (cpu >= 0 && t->last_cpu != (u16)cpu) {
        t->last_mig_ns = now_ns;
        t->mig_count++;
        if (gs)
            stat_add(&gs->nr_mig_total, 1ULL);
    }
    if (cpu >= 0)
        t->last_cpu = (u16)cpu;

    t->state = NEURO_TS_RUNNING;
    t->ready_since_ns = now_ns;
    t->last_run_at_ns = now_ns;
    neuro_atomic_update_flags(&t->flags, NEURO_TF_STARVATION_RESCUE, 0U);

    /* [P0-07] 仅当 acct_queued==1 时扣减 queued_cnt，快路径直通绝不借减 */
    if (prof && prof->acct_queued && aps) {
        u32 qd = prof->acct_queued_tier & 3U;
        if (aps->queued_cnt[qd] > 0U)
            __sync_fetch_and_sub(&aps->queued_cnt[qd], 1U);
        prof->acct_queued = 0U;
    }

    if (cctx) {
        cctx->cpu_id = (cpu >= 0) ? (u32)cpu : 0U;
        cctx->llc_id = llc;
        cctx->curr_pid = t->pid;
        cctx->curr_tier = (u8)d;
        cctx->is_idle = 0U;
        cctx->curr_eff_prio = t->eff_prio;
        cctx->last_sched_ns = now_ns;
        cctx->ctx_switch_cnt++;
    }

    if (d == NEURO_TIER_AI_PREFILL)
        neuro_bw_adjust_active(llc, NEURO_TIER_AI_PREFILL, 1);

    if ((cfg->flags & NEURO_CFG_F_ENABLE_CPUPERF) && cpu >= 0) {
        if (d <= NEURO_TIER_AI_DECODE || (t->flags & NEURO_TF_PIP_BOOSTED))
            neuro_scx_cpuperf_set(cpu, SCX_CPUPERF_ONE);
        else if (d == NEURO_TIER_BEST_EFFORT)
            neuro_scx_cpuperf_set(cpu, SCX_CPUPERF_ONE >> 1);
    }
}

/* 5.8 stopping(): 结算 APS (含法则 A 拥塞检查 + Partition Inheritance)、带宽令牌与 EWMA 画像 [P0-09] */
void BPF_STRUCT_OPS(neuro_stopping, struct task_struct *p, bool runnable)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_global_stats *gs = get_gstats();
    struct neuro_cpu_ctx *cctx = get_this_cpu_ctx();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    struct neuro_task_profile *prof = bpf_task_storage_get(&task_profile_map, p, NULL, 0);
    s32 cpu = scx_bpf_task_cpu(p);
    u64 now_ns = neuro_scx_now_ns();
    u64 delta_ns;
    u32 llc = get_cpu_llc(cpu);
    u32 d;

    if (!cfg || !t)
        return;

    /* 优先处理受管锁解锁协同提示 [P0-05] */
    neuro_check_pip_unlock_hint(t, cfg, now_ns);

    d = (u32)(t->tier & 3U);
    delta_ns = (now_ns > t->last_run_at_ns) ? (now_ns - t->last_run_at_ns) : 0ULL;
    if (delta_ns > 1000000000ULL)
        delta_ns = 1000000000ULL;

    t->last_run_at_ns = now_ns;

    if (cctx) {
        cctx->curr_pid = 0U;
        cctx->curr_tier = 0xFFU;
        cctx->is_idle = 1U;
        cctx->curr_eff_prio = 0U;
        cctx->domain_run_ns[d] += delta_ns;
    }

    /* 1. APS 窗口滚动、Partition Inheritance 与法则 A+C 拥塞态 Bankruptcy [P0-09]/[P0-11] */
    if (aps && (cfg->flags & NEURO_CFG_F_ENABLE_APS)) {
        u32 billed_d = d;
        u64 new_used;
        bool other_domain_contending = false;

        neuro_aps_maybe_roll(aps, cfg, now_ns);
        if (t->aps_epoch != aps->aps_epoch) {
            t->aps_epoch = aps->aps_epoch;
            t->win_runtime_ns = 0ULL;
        }
        t->win_runtime_ns += delta_ns;

        if (t->flags & NEURO_TF_PIP_BILLING)
            billed_d = (t->flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT;
        billed_d &= 3U;

        new_used = __sync_fetch_and_add(&aps->used_ns[billed_d], delta_ns) + delta_ns;
        if (new_used >= cfg->domain_budget_ns[billed_d])
            __sync_fetch_and_or(&aps->over_budget_mask, (1U << billed_d));

        NEURO_UNROLL
        for (u32 od = 0; od < NEURO_MAX_TIERS; od++) {
            if (od != d && aps->queued_cnt[od] > 0U && !(aps->over_budget_mask & (1U << od)))
                other_domain_contending = true;
        }

        /*
         * [P0-09/P0-11] 三轨一致 Bankruptcy 规则：
         *   - Tier-0/1 高优强占域：拥塞竞争 + 超 task_quota_ns + 域超支 -> 触发 Bankruptcy 软熔断
         *   - Tier-2 Prefill 批处理域：纯批无高优竞争时由 P4 APS_GUARANTEED 温和礼让 BE，
         *     仅当单任务持续超 2*task_quota_ns 且存在高优(RT/Decode)竞争时才触发 Bankruptcy 防误杀。
         */
        {
            bool high_tier_contending = (aps->queued_cnt[NEURO_TIER_RT_CRITICAL] > 0U ||
                                         aps->queued_cnt[NEURO_TIER_AI_DECODE] > 0U);
            bool qualify_bankrupt = (d <= NEURO_TIER_AI_DECODE)
                ? (other_domain_contending && t->win_runtime_ns > cfg->task_quota_ns[d])
                : (d == NEURO_TIER_AI_PREFILL && other_domain_contending && high_tier_contending &&
                   t->win_runtime_ns > (cfg->task_quota_ns[d] << 1));

            if (!(t->flags & NEURO_TF_PIP_BILLING) &&
                qualify_bankrupt &&
                (aps->over_budget_mask & (1U << d))) {
                if (!(t->flags & NEURO_TF_BANKRUPT) && gs)
                    stat_add(&gs->nr_aps_bankruptcies, 1ULL);
                neuro_atomic_update_flags(&t->flags, 0U, NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT);
                t->debt_ns += delta_ns;
                if (t->debt_ns > cfg->max_debt_ns)
                    t->debt_ns = cfg->max_debt_ns;
            }
        }
    }

    /* 2. Prefill 并发减一 + 原子扣减带宽令牌桶（锁内纯标量，锁外唤醒 [P0-08]） */
    if (d == NEURO_TIER_AI_PREFILL) {
        struct neuro_bw_bucket_slot *slot = get_bw_slot(llc);
        s32 bw_tr = 0;

        if (slot) {
            bpf_spin_lock(&slot->lock);
            if (slot->bucket.active_prefill_cnt > 0U)
                slot->bucket.active_prefill_cnt--;
            if (cfg->flags & NEURO_CFG_F_ENABLE_BW_TB) {
                neuro_bw_consume_tokens(&slot->bucket, delta_ns, t->bw_weight_per_ms);
                bw_tr = neuro_bw_step_state(&slot->bucket, cfg, now_ns);
            }
            bpf_spin_unlock(&slot->lock);

            if (bw_tr == -1 && gs)
                stat_add(&gs->nr_bw_throttles, 1ULL);
            else if (bw_tr == 1)
                neuro_bw_unthrottle_wake(llc, gs);
        }
    }

    /* 3. 隐式定点 EWMA 行为画像 (变更 tier 时同步迁移快照防计数泄漏 [P0-07]) */
    if (prof && !(t->flags & NEURO_TF_EXPLICIT_TIER)) {
        prof->avg_burst_ns = prof->avg_burst_ns - (prof->avg_burst_ns >> 2) + (delta_ns >> 2);
        if (!runnable && delta_ns < 2000000ULL) {
            prof->vol_yield_streak++;
            prof->slice_hit_streak = 0U;
            if (prof->vol_yield_streak >= 4U && t->tier > NEURO_TIER_AI_DECODE) {
                neuro_acct_migrate_if_active(prof, NEURO_TIER_AI_DECODE, t->llc_home);
                t->tier = NEURO_TIER_AI_DECODE;
                t->base_prio = cfg->base_prio[NEURO_TIER_AI_DECODE];
            }
        } else if (runnable && p->scx.slice == 0ULL) {
            prof->slice_hit_streak++;
            prof->vol_yield_streak = 0U;
            if (prof->slice_hit_streak >= 3U && t->tier < NEURO_TIER_AI_PREFILL) {
                neuro_acct_migrate_if_active(prof, NEURO_TIER_AI_PREFILL, t->llc_home);
                t->tier = NEURO_TIER_AI_PREFILL;
                t->base_prio = cfg->base_prio[NEURO_TIER_AI_PREFILL];
                t->bw_weight_per_ms = cfg->bw_default_prefill_cost_per_ms;
            }
        }
    }
}

/* 5.9 quiescent(): 按快照精准扣减活跃计数 + 受管锁阻塞触发 Bounded-Chain PIP [P0-05]/[P0-07] */
void BPF_STRUCT_OPS(neuro_quiescent, struct task_struct *p, u64 deq_flags)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_global_stats *gs = get_gstats();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    struct neuro_task_profile *prof = bpf_task_storage_get(&task_profile_map, p, NULL, 0);
    u64 now_ns = neuro_scx_now_ns();
    u32 acct_llc = 0U;

    (void)deq_flags;
    if (!cfg || !t)
        return;

    /* [P0-05] 检查受管锁阻塞协同提示：在合法 struct_ops 上下文真实执行 Bounded-Chain PIP！ */
    if (cfg->flags & NEURO_CFG_F_ENABLE_PIP) {
        u32 pid = t->pid;
        struct neuro_pip_req *req = bpf_map_lookup_elem(&task_lock_hint_map, &pid);
        if (req) {
            u32 blk_id = __sync_lock_test_and_set(&req->blocked_lock_id, 0U);
            if (blk_id != 0U) {
                t->state = NEURO_TS_BLOCKED_LOCK;
                (void)neuro_pip_boost_chain(t, blk_id, cfg, now_ns);
            } else {
                t->state = NEURO_TS_BLOCKED_IO;
            }
        } else {
            t->state = NEURO_TS_BLOCKED_IO;
        }
    } else {
        t->state = NEURO_TS_BLOCKED_IO;
    }

    /* [P0-07] 严格按快照配对扣减 LLC 活跃计数与残留 queued_cnt */
    if (prof) {
        acct_llc = prof->acct_llc;
        if (prof->acct_active) {
            if (prof->acct_tier <= NEURO_TIER_AI_DECODE)
                neuro_bw_adjust_active(acct_llc, prof->acct_tier, -1);
            prof->acct_active = 0U;
        }
        if (prof->acct_queued && aps) {
            u32 qd = prof->acct_queued_tier & 3U;
            if (aps->queued_cnt[qd] > 0U)
                __sync_fetch_and_sub(&aps->queued_cnt[qd], 1U);
            prof->acct_queued = 0U;
        }
    } else {
        acct_llc = t->llc_home;
    }

    if (neuro_bw_step_locked(acct_llc, cfg, now_ns, NULL, NULL, NULL, NULL) == 1)
        neuro_bw_unthrottle_wake(acct_llc, gs);
}

/* 5.10 tick(): 复检解锁提示、高优队列积压与长 Prefill 带宽超限让出 */
void BPF_STRUCT_OPS(neuro_tick, struct task_struct *p)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_task_ctx *t = bpf_task_storage_get(&task_ctx_map, p, NULL, 0);
    u64 now_ns = neuro_scx_now_ns();
    u32 d;
    u32 llc;

    if (!cfg || !t)
        return;

    if (aps)
        neuro_aps_maybe_roll(aps, cfg, now_ns);

    neuro_check_pip_unlock_hint(t, cfg, now_ns);

    d = (u32)(t->tier & 3U);
    llc = get_cpu_llc(scx_bpf_task_cpu(p));

    if (d >= NEURO_TIER_AI_PREFILL && !(t->flags & NEURO_TF_PIP_BOOSTED)) {
        if (scx_bpf_dsq_nr_queued(NEURO_DSQ_RT_OVERFLOW) > 0 ||
            scx_bpf_dsq_nr_queued(NEURO_DSQ_RESCUE) > 0 ||
            scx_bpf_dsq_nr_queued(NEURO_DSQ_DECODE_SHARED(llc)) > 0) {
            p->scx.slice = 0ULL;
            return;
        }
    }

    if (d == NEURO_TIER_AI_PREFILL && (cfg->flags & NEURO_CFG_F_ENABLE_BW_TB)) {
        u32 bw_state = NEURO_BW_NORMAL;
        u32 active_pf = 0U;
        u32 max_conc = 1U;
        u32 p_load = 0U;
        (void)neuro_bw_step_locked(llc, cfg, now_ns, &bw_state, &active_pf, &max_conc, &p_load);
        if (bw_state == NEURO_BW_THROTTLED && p_load > 0U && active_pf > max_conc)
            p->scx.slice = 0ULL;
    }
}

/* 5.11 init(): Sleepable 上下文创建全部自定义 DSQ 并初始化令牌桶、APS 与反饥饿哨兵 ([V-11]) */
s32 BPF_STRUCT_OPS_SLEEPABLE(neuro_init)
{
    struct neuro_sched_cfg *cfg = get_cfg();
    struct neuro_aps_domain_state *aps = get_aps();
    struct neuro_rescue_watch *watch = get_rescue_watch();
    u64 now_ns = neuro_scx_now_ns();
    u32 nr_llcs = nr_llc_domains_ro;
    s32 ret;

    if (nr_llcs == 0U || nr_llcs > NEURO_MAX_LLC_DOMAINS)
        nr_llcs = 1U;

    if (cfg && cfg->version != NEURO_ABI_VERSION)
        neuro_cfg_init_default(cfg, nr_cpu_ids, nr_llcs);

    if (aps) {
        aps->win_start_ns = now_ns;
        aps->aps_epoch = 1U;
        aps->over_budget_mask = 0U;
    }
    if (watch)
        watch->last_be_serve_ns = now_ns;

    ret = scx_bpf_create_dsq(NEURO_DSQ_RT_OVERFLOW, -1);
    if (ret) return ret;
    ret = scx_bpf_create_dsq(NEURO_DSQ_RESCUE, -1);
    if (ret) return ret;
    ret = scx_bpf_create_dsq(NEURO_DSQ_BE_FALLBACK, -1);
    if (ret) return ret;

    for (u32 l = 0; l < NEURO_MAX_LLC_DOMAINS; l++) {
        struct neuro_bw_bucket_slot *slot;
        if (l >= nr_llcs)
            break;

        ret = scx_bpf_create_dsq(NEURO_DSQ_DECODE_SHARED(l), -1);
        if (ret) return ret;
        ret = scx_bpf_create_dsq(NEURO_DSQ_PREFILL_NORMAL(l), -1);
        if (ret) return ret;
        ret = scx_bpf_create_dsq(NEURO_DSQ_PREFILL_THROTTLED(l), -1);
        if (ret) return ret;

        if (watch)
            watch->last_pf_serve_ns[l] = now_ns;

        slot = get_bw_slot(l);
        if (slot && cfg) {
            bpf_spin_lock(&slot->lock);
            neuro_bw_bucket_init(&slot->bucket, cfg, l, now_ns);
            bpf_spin_unlock(&slot->lock);
        }
    }

    return 0;
}

/* 5.12 exit(): 精确签名 struct scx_exit_info *ei */
void BPF_STRUCT_OPS(neuro_exit, struct scx_exit_info *ei)
{
    neuro_record_exit_info(&exit_record, ei);
}

/* ============================================================================
 * 6. struct sched_ext_ops 注册表（含精确成对 runnable/quiescent）
 * ============================================================================ */

SCX_OPS_DEFINE(neurosched_ops,
    .select_cpu     = (void *)neuro_select_cpu,
    .enqueue        = (void *)neuro_enqueue,
    .dispatch       = (void *)neuro_dispatch,
    .running        = (void *)neuro_running,
    .stopping       = (void *)neuro_stopping,
    .runnable       = (void *)neuro_runnable,
    .quiescent      = (void *)neuro_quiescent,
    .tick           = (void *)neuro_tick,
    .init_task      = (void *)neuro_init_task,
    .exit_task      = (void *)neuro_exit_task,
    .init           = (void *)neuro_init,
    .exit           = (void *)neuro_exit,
    .timeout_ms     = 5000U,
    .flags          = SCX_OPS_KEEP_BUILTIN_IDLE | SCX_OPS_ENQ_LAST,
    .name           = "neurosched_rt",
);
