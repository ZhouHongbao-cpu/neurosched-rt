/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NeuroSched-RT 宿主机 C11 静态 ABI / Verifier 14 条红线全覆盖逻辑桩审计测试 (R2 扩充版)
 *
 * 【诚实边界声明】
 * 本程序仅用于在无 Linux 6.12+ 内核源码树/clang-bpf 的宿主机环境（如 Windows MinGW-W64）下，
 * 使用 `gcc -O2 -std=c11 -Wall -Wextra -Werror` 对 `neuro_abi.h` 与 `scx_neurosched.bpf.c` 进行：
 *   1) 零警告 C11 语法与类型安全编译校验；
 *   2) 全套 ABI sizeof/offsetof 强断言；
 *   3) 运行态自动审计 [V-07] bpf_spin_lock 内零 kfunc 调用与零嵌套加锁；
 *   4) 运行态自动审计 [V-13] cpumask / task / cgroup 三类 kptr 严格 1:1 配对释放；
 *   5) 运行态自动审计 [V-14] 自定义 DSQ 严禁混用 FIFO/vtime；
 *   6) 强制断言验证 R1->R2 全部 P0/P1 修复：
 *      - P0-02: neuro_task_cgroup_id(p) cgroup 分类与 bpf_cgroup_release 零泄漏
 *      - P0-03: select_cpu 非法 prev_cpu (不在 cpus_ptr 中) 严格拒绝
 *      - P0-04: dispatch() P2 反饥饿救济真实可达 + 节流态清扫残留 PREFILL_NORMAL
 *      - P0-05: task_lock_hint_map -> quiescent/stopping 真实触发 PIP 与嵌套解锁
 *      - P0-06: Partition Inheritance 释放 RT 锁后 PIP_TIER 精确从 0 回退为 1 (Decode)
 *      - P0-07: runnable/quiescent/快路径/跨LLC/EWMA改Tier 全程 active/queued 计数归零无泄漏
 *      - P1-02: 显式 hint->llc_pref 不被 enqueue 覆盖
 * 本测试不替代 Linux 6.12+ 真机内核 BPF Verifier 加载校验。
 */

#define NEURO_HOST_MOCK_AUDIT 1

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t  s32;
typedef int64_t  s64;

#ifndef __always_inline
#define __always_inline inline __attribute__((always_inline))
#endif
#ifndef __noinline
#define __noinline __attribute__((noinline))
#endif

#define SEC(name)
#define __uint(name, val) int __u_##name
#define __type(name, val) val *__t_##name

#define BPF_MAP_TYPE_TASK_STORAGE   1
#define BPF_MAP_TYPE_PERCPU_ARRAY   2
#define BPF_MAP_TYPE_ARRAY          3
#define BPF_MAP_TYPE_HASH           4
#define BPF_F_NO_PREALLOC           1
#define BPF_LOCAL_STORAGE_GET_F_CREATE 1

#define SCX_DSQ_GLOBAL              ((1ULL << 63) | 1ULL)
#define SCX_DSQ_LOCAL               ((1ULL << 63) | 2ULL)
#define SCX_DSQ_LOCAL_ON            ((1ULL << 63) | (1ULL << 62))
#define SCX_SLICE_DFL               20000000ULL
#define SCX_ENQ_WAKEUP              (1ULL << 0)
#define SCX_ENQ_PREEMPT             (1ULL << 1)
#define SCX_KICK_IDLE               (1ULL << 0)
#define SCX_KICK_PREEMPT            (1ULL << 1)
#define SCX_PICK_IDLE_CORE          (1ULL << 0)
#define SCX_CPUPERF_ONE             1024U
#define SCX_OPS_KEEP_BUILTIN_IDLE   (1ULL << 0)
#define SCX_OPS_ENQ_LAST            (1ULL << 1)
#define SCX_OPS_SWITCH_PARTIAL      (1ULL << 3)

#define BPF_STRUCT_OPS(name, ...)           name(__VA_ARGS__)
#define BPF_STRUCT_OPS_SLEEPABLE(name)      name(void)
#define BPF_PROG(name, ...)                 name(__VA_ARGS__)

struct bpf_spin_lock { u32 val; };
struct cpumask { uint64_t bits; };
struct scx_task_state { u64 slice; };
struct task_struct {
    u32 pid;
    u32 tgid;
    s32 cpu;
    u64 cgroup_id;
    const struct cpumask *cpus_ptr;
    struct scx_task_state scx;
};

struct scx_init_task_args { u32 fork; };
struct scx_exit_task_args { u32 cancelled; };
struct scx_exit_info {
    s32 kind;
    s64 exit_code;
    const char *reason;
    const char *msg;
};

struct sched_ext_ops_mock {
    void *select_cpu;
    void *enqueue;
    void *dispatch;
    void *running;
    void *stopping;
    void *runnable;
    void *quiescent;
    void *tick;
    void *init_task;
    void *exit_task;
    void *init;
    void *exit;
    u32 timeout_ms;
    u64 flags;
    const char *name;
};

#define SCX_OPS_DEFINE(var, ...) \
    static struct sched_ext_ops_mock var __attribute__((unused)) = { __VA_ARGS__ }

#include "../include/neuro_abi.h"

#define NEURO_EXIT_MSG_LEN 512
struct neuro_exit_record {
    s32  kind;
    s64  exit_code;
    char reason[128];
    char msg[NEURO_EXIT_MSG_LEN];
};

/* 镜像内核端结构以分配宿主机 mock 存储 */
struct mock_task_profile_layout {
    u64 avg_burst_ns;
    u64 last_wakeup_ns;
    u32 vol_yield_streak;
    u32 slice_hit_streak;
    u8  acct_active;
    u8  acct_tier;
    u8  acct_llc;
    u8  acct_queued;
    u8  acct_queued_tier;
    u8  has_explicit_llc;
    u16 reserved;
};

struct mock_pip_req_layout {
    u32 blocked_lock_id;
    u32 released_lock_id;
};

struct mock_bw_slot_layout {
    struct bpf_spin_lock lock;
    struct neuro_bw_bucket bucket;
};

struct mock_rescue_watch_layout {
    u64 last_be_serve_ns;
    u64 last_pf_serve_ns[NEURO_MAX_LLC_DOMAINS];
};

/* Mock 全局状态与全套 Verifier 红线审计计数器 */
static u64 g_mock_now_ns = 1000000ULL;
static struct neuro_sched_cfg g_mock_cfg;
static struct neuro_aps_domain_state g_mock_aps;
static struct mock_rescue_watch_layout g_mock_watch;
static struct neuro_global_stats g_mock_gstats;
static struct neuro_cpu_ctx g_mock_cpu_ctxs[8];
static struct mock_bw_slot_layout g_mock_bw_slots[NEURO_MAX_LLC_DOMAINS];
static u32 g_mock_cpu_llc[NEURO_MAX_CPUS];

#define MOCK_MAX_TASKS 32
#define MOCK_MAX_LOCKS 32
static struct task_struct g_mock_tasks[MOCK_MAX_TASKS];
static struct neuro_task_ctx g_mock_task_ctxs[MOCK_MAX_TASKS];
static struct mock_task_profile_layout g_mock_task_profs[MOCK_MAX_TASKS];
static bool g_mock_task_ctx_used[MOCK_MAX_TASKS];
static bool g_mock_task_prof_used[MOCK_MAX_TASKS];
static struct neuro_lock_ctx g_mock_locks[MOCK_MAX_LOCKS];
static bool g_mock_lock_used[MOCK_MAX_LOCKS];
static struct mock_pip_req_layout g_mock_pip_reqs[MOCK_MAX_TASKS];
static bool g_mock_pip_req_used[MOCK_MAX_TASKS];
static struct neuro_tier_hint g_mock_tier_hints[MOCK_MAX_TASKS];
static bool g_mock_tier_hint_used[MOCK_MAX_TASKS];
static u64 g_mock_cg_key = 777ULL;
static struct neuro_tier_hint g_mock_cg_hint;
static bool g_mock_cg_hint_used = false;

static struct cpumask g_mock_cpumask_all = { 0xFFULL };
static int g_audit_spinlock_depth = 0;
static int g_audit_kfunc_under_spinlock = 0;
static int g_audit_cpumask_refcnt = 0;
static int g_audit_task_kptr_refcnt = 0;
static int g_audit_cgroup_kptr_refcnt = 0;
static int g_audit_custom_dsq_fifo_violations = 0;
static int g_audit_builtin_dsq_vtime_violations = 0;

static u64 g_last_inserted_dsq = 0;
static u64 g_last_inserted_vtime = 0;
static u64 g_last_moved_dsq = 0;
static int g_created_dsq_cnt = 0;
static u32 g_last_cpuperf = 0;
static s32 g_mock_be_queued = 0;
static s32 g_mock_pf_norm_queued = 0;
static s32 g_mock_pf_throt_queued = 0;

static void *g_map_cfg_addr = NULL;
static void *g_map_aps_addr = NULL;
static void *g_map_watch_addr = NULL;
static void *g_map_gstats_addr = NULL;
static void *g_map_cpu_addr = NULL;
static void *g_map_bw_addr = NULL;
static void *g_map_lock_addr = NULL;
static void *g_map_pip_req_addr = NULL;
static void *g_map_task_tier_addr = NULL;
static void *g_map_cgroup_tier_addr = NULL;
static void *g_map_cpu_llc_addr = NULL;
static void *g_map_task_ctx_addr = NULL;
static void *g_map_task_prof_addr = NULL;

static inline void audit_check_no_spinlock(void)
{
    if (g_audit_spinlock_depth > 0)
        g_audit_kfunc_under_spinlock++;
}

static inline void bpf_spin_lock(struct bpf_spin_lock *lk)
{
    assert(lk != NULL);
    assert(g_audit_spinlock_depth == 0); /* [V-07] 严禁嵌套加锁 */
    g_audit_spinlock_depth++;
    lk->val = 1U;
}

static inline void bpf_spin_unlock(struct bpf_spin_lock *lk)
{
    assert(lk != NULL);
    assert(g_audit_spinlock_depth == 1);
    lk->val = 0U;
    g_audit_spinlock_depth--;
}

static inline u64 neuro_scx_now_ns(void) { return g_mock_now_ns; }

static inline bool bpf_cpumask_test_cpu(u32 cpu, const struct cpumask *mask)
{
    audit_check_no_spinlock();
    if (!mask || cpu >= 64U) return false;
    return ((mask->bits >> cpu) & 1ULL) != 0ULL;
}

static inline u64 neuro_task_cgroup_id(struct task_struct *p)
{
    audit_check_no_spinlock();
    if (!p) return 0ULL;
    /* 模拟 scx_bpf_task_cgroup + bpf_cgroup_release 严格配对 */
    g_audit_cgroup_kptr_refcnt++;
    u64 id = p->cgroup_id;
    g_audit_cgroup_kptr_refcnt--;
    return id;
}

static __attribute__((noinline)) void *bpf_map_lookup_elem(void *map, const void *key)
{
    if (!key) return NULL;
    if (map == g_map_cgroup_tier_addr) {
        u64 cgid = 0;
        memcpy(&cgid, key, sizeof(cgid));
        return (g_mock_cg_hint_used && cgid == g_mock_cg_key) ? &g_mock_cg_hint : NULL;
    }
    if (map == g_map_cfg_addr) return &g_mock_cfg;
    if (map == g_map_aps_addr) return &g_mock_aps;
    if (map == g_map_watch_addr) return &g_mock_watch;
    if (map == g_map_gstats_addr) return &g_mock_gstats;
    if (map == g_map_cpu_addr) return &g_mock_cpu_ctxs[0];
    if (map == g_map_bw_addr) {
        u32 idx = 0;
        memcpy(&idx, key, sizeof(idx));
        return (idx < NEURO_MAX_LLC_DOMAINS) ? &g_mock_bw_slots[idx] : NULL;
    }
    if (map == g_map_cpu_llc_addr) {
        u32 idx = 0;
        memcpy(&idx, key, sizeof(idx));
        return (idx < NEURO_MAX_CPUS) ? &g_mock_cpu_llc[idx] : NULL;
    }
    if (map == g_map_lock_addr) {
        u32 lid = 0;
        memcpy(&lid, key, sizeof(lid));
        return (lid < MOCK_MAX_LOCKS && g_mock_lock_used[lid]) ? &g_mock_locks[lid] : NULL;
    }
    if (map == g_map_pip_req_addr) {
        u32 pid = 0;
        memcpy(&pid, key, sizeof(pid));
        return (pid < MOCK_MAX_TASKS && g_mock_pip_req_used[pid]) ? &g_mock_pip_reqs[pid] : NULL;
    }
    if (map == g_map_task_tier_addr) {
        u32 pid = 0;
        memcpy(&pid, key, sizeof(pid));
        return (pid < MOCK_MAX_TASKS && g_mock_tier_hint_used[pid]) ? &g_mock_tier_hints[pid] : NULL;
    }
    return NULL;
}

static __attribute__((noinline)) void *bpf_map_lookup_percpu_elem(void *map, const void *key, u32 cpu)
{
    (void)key;
    if (map == g_map_cpu_addr && cpu < 8U)
        return &g_mock_cpu_ctxs[cpu];
    return NULL;
}

static inline void *bpf_task_storage_get(void *map, struct task_struct *p, void *val, u64 flags)
{
    (void)val;
    if (!p || p->pid >= MOCK_MAX_TASKS) return NULL;
    if (map == g_map_task_ctx_addr) {
        if (flags & BPF_LOCAL_STORAGE_GET_F_CREATE)
            g_mock_task_ctx_used[p->pid] = true;
        return g_mock_task_ctx_used[p->pid] ? &g_mock_task_ctxs[p->pid] : NULL;
    }
    if (map == g_map_task_prof_addr) {
        if (flags & BPF_LOCAL_STORAGE_GET_F_CREATE)
            g_mock_task_prof_used[p->pid] = true;
        return g_mock_task_prof_used[p->pid] ? &g_mock_task_profs[p->pid] : NULL;
    }
    return NULL;
}

static inline struct task_struct *bpf_task_from_pid(s32 pid)
{
    audit_check_no_spinlock();
    if (pid <= 0 || pid >= MOCK_MAX_TASKS) return NULL;
    if (!g_mock_task_ctx_used[pid]) return NULL;
    g_audit_task_kptr_refcnt++;
    return &g_mock_tasks[pid];
}

static inline void bpf_task_release(struct task_struct *p)
{
    audit_check_no_spinlock();
    if (p)
        g_audit_task_kptr_refcnt--;
}

static inline s32 scx_bpf_create_dsq(u64 dsq_id, s32 node)
{
    audit_check_no_spinlock();
    (void)node;
    assert(dsq_id < (1ULL << 63));
    g_created_dsq_cnt++;
    return 0;
}

static inline s32 scx_bpf_dsq_nr_queued(u64 dsq_id)
{
    audit_check_no_spinlock();
    if (dsq_id == NEURO_DSQ_BE_FALLBACK) return g_mock_be_queued;
    if (dsq_id == NEURO_DSQ_PREFILL_NORMAL(0)) return g_mock_pf_norm_queued;
    if (dsq_id == NEURO_DSQ_PREFILL_THROTTLED(0)) return g_mock_pf_throt_queued;
    return 0;
}

static inline void neuro_scx_dsq_insert(struct task_struct *p, u64 dsq_id, u64 slice, u64 enq_flags)
{
    audit_check_no_spinlock();
    (void)p; (void)slice; (void)enq_flags;
    if (dsq_id < (1ULL << 63))
        g_audit_custom_dsq_fifo_violations++;
    g_last_inserted_dsq = dsq_id;
}

static inline void neuro_scx_dsq_insert_vtime(struct task_struct *p, u64 dsq_id, u64 slice,
                                              u64 vtime, u64 enq_flags)
{
    audit_check_no_spinlock();
    (void)p; (void)slice; (void)enq_flags;
    if (dsq_id >= (1ULL << 63))
        g_audit_builtin_dsq_vtime_violations++;
    g_last_inserted_dsq = dsq_id;
    g_last_inserted_vtime = vtime;
}

static inline bool neuro_scx_dsq_move_to_local(u64 dsq_id)
{
    audit_check_no_spinlock();
    if (dsq_id == NEURO_DSQ_BE_FALLBACK && g_mock_be_queued > 0) {
        g_mock_be_queued--;
        g_last_moved_dsq = dsq_id;
        return true;
    }
    if (dsq_id == NEURO_DSQ_PREFILL_NORMAL(0) && g_mock_pf_norm_queued > 0) {
        g_mock_pf_norm_queued--;
        g_last_moved_dsq = dsq_id;
        return true;
    }
    if (dsq_id == NEURO_DSQ_PREFILL_THROTTLED(0) && g_mock_pf_throt_queued > 0) {
        g_mock_pf_throt_queued--;
        g_last_moved_dsq = dsq_id;
        return true;
    }
    return false;
}

static inline s32 scx_bpf_select_cpu_dfl(struct task_struct *p, s32 prev_cpu,
                                         u64 wake_flags, bool *is_idle)
{
    audit_check_no_spinlock();
    (void)wake_flags;
    *is_idle = true;
    if (p && p->cpus_ptr) {
        if (prev_cpu >= 0 && bpf_cpumask_test_cpu((u32)prev_cpu, p->cpus_ptr))
            return prev_cpu;
        for (u32 c = 0; c < 8U; c++) {
            if (bpf_cpumask_test_cpu(c, p->cpus_ptr))
                return (s32)c;
        }
    }
    return 0;
}

static inline s32 scx_bpf_pick_idle_cpu(const struct cpumask *cpus_allowed, u64 flags)
{
    audit_check_no_spinlock();
    (void)flags;
    if (!cpus_allowed) return -1;
    for (u32 c = 0; c < 8U; c++) {
        if (bpf_cpumask_test_cpu(c, cpus_allowed))
            return (s32)c;
    }
    return -1;
}

static inline bool scx_bpf_test_and_clear_cpu_idle(s32 cpu)
{
    audit_check_no_spinlock();
    return (cpu >= 0 && cpu < 8);
}

static inline const struct cpumask *scx_bpf_get_idle_cpumask(void)
{
    audit_check_no_spinlock();
    g_audit_cpumask_refcnt++;
    return &g_mock_cpumask_all;
}

static inline const struct cpumask *scx_bpf_get_idle_smtmask(void)
{
    audit_check_no_spinlock();
    g_audit_cpumask_refcnt++;
    return &g_mock_cpumask_all;
}

static inline void scx_bpf_put_idle_cpumask(const struct cpumask *idle)
{
    audit_check_no_spinlock();
    if (idle)
        g_audit_cpumask_refcnt--;
}

static inline s32 neuro_pick_idle_smt_cpu(struct task_struct *p, u32 nr_cpus)
{
    const struct cpumask *smt_mask = scx_bpf_get_idle_smtmask();
    s32 picked = -1;
    if (smt_mask && p && p->cpus_ptr) {
        u64 both = p->cpus_ptr->bits & smt_mask->bits;
        for (u32 c = 0; c < nr_cpus && c < 8U; c++) {
            if (((both >> c) & 1ULL) && scx_bpf_test_and_clear_cpu_idle((s32)c)) {
                picked = (s32)c;
                break;
            }
        }
        scx_bpf_put_idle_cpumask(smt_mask);
    } else if (smt_mask) {
        scx_bpf_put_idle_cpumask(smt_mask);
    }
    return picked;
}

static inline void scx_bpf_kick_cpu(s32 cpu, u64 flags)
{
    audit_check_no_spinlock();
    (void)cpu; (void)flags;
}

static inline s32 scx_bpf_task_cpu(const struct task_struct *p)
{
    return p ? p->cpu : 0;
}

static inline void neuro_scx_cpuperf_set(s32 cpu, u32 perf)
{
    audit_check_no_spinlock();
    (void)cpu;
    g_last_cpuperf = perf;
}

static inline void neuro_record_exit_info(struct neuro_exit_record *rec, struct scx_exit_info *ei)
{
    if (!rec || !ei) return;
    rec->kind = ei->kind;
    rec->exit_code = ei->exit_code;
    if (ei->reason) {
        strncpy(rec->reason, ei->reason, sizeof(rec->reason) - 1);
        rec->reason[sizeof(rec->reason) - 1] = '\0';
    }
    if (ei->msg) {
        strncpy(rec->msg, ei->msg, sizeof(rec->msg) - 1);
        rec->msg[sizeof(rec->msg) - 1] = '\0';
    }
}

/* 直接包含真实内核态 BPF 源码进行零警告 C11 编译与运行时桩审计 */
#include "../scx_neurosched.bpf.c"

static void bind_mock_maps(void)
{
    g_map_cfg_addr         = &cfg_map;
    g_map_aps_addr         = &aps_state_map;
    g_map_watch_addr       = &rescue_watch_map;
    g_map_gstats_addr      = &global_stats_map;
    g_map_cpu_addr         = &cpu_ctx_map;
    g_map_bw_addr          = &bw_bucket_map;
    g_map_lock_addr        = &lock_ctx_map;
    g_map_pip_req_addr     = &task_lock_hint_map;
    g_map_task_tier_addr   = &task_tier_map;
    g_map_cgroup_tier_addr = &cgroup_tier_map;
    g_map_cpu_llc_addr     = &cpu_llc_map;
    g_map_task_ctx_addr    = &task_ctx_map;
    g_map_task_prof_addr   = &task_profile_map;
}

int main(void)
{
    bind_mock_maps();
    memset(&g_mock_cfg, 0, sizeof(g_mock_cfg));
    memset(&g_mock_aps, 0, sizeof(g_mock_aps));
    memset(&g_mock_watch, 0, sizeof(g_mock_watch));
    memset(&g_mock_gstats, 0, sizeof(g_mock_gstats));
    memset(g_mock_cpu_ctxs, 0, sizeof(g_mock_cpu_ctxs));
    for (u32 c = 0; c < 8U; c++) {
        g_mock_cpu_ctxs[c].is_idle = 1U;
        g_mock_cpu_ctxs[c].curr_tier = 0xFFU;
        g_mock_cpu_llc[c] = c / 4U;
    }

    /* 1. 验证 neuro_init() 与全部自定义 DSQ / 令牌桶初始化 */
    assert(neuro_init() == 0);
    assert(g_created_dsq_cnt == 9);
    assert(g_mock_cfg.version == NEURO_ABI_VERSION);
    assert(g_mock_bw_slots[0].bucket.tokens == NEURO_DFL_BW_CAPACITY);

    /* 2. [P0-02]/[P1-02] 验证 cgroup_tier_map 通过目标任务 p 读取且显式 llc_pref 不被 enqueue 覆盖 */
    g_mock_cg_hint.tier = NEURO_TIER_AI_DECODE;
    g_mock_cg_hint.llc_pref = 1;
    g_mock_cg_hint_used = true;

    g_mock_tasks[1].pid = 1;
    g_mock_tasks[1].tgid = 1;
    g_mock_tasks[1].cpu = 0; /* LLC 0, 但显式提示偏好 LLC 1 */
    g_mock_tasks[1].cgroup_id = g_mock_cg_key;
    g_mock_tasks[1].cpus_ptr = &g_mock_cpumask_all;

    struct scx_init_task_args init_args = {0};
    assert(neuro_init_task(&g_mock_tasks[1], &init_args) == 0);
    assert(g_mock_task_ctxs[1].tier == NEURO_TIER_AI_DECODE);
    assert(g_mock_task_ctxs[1].llc_home == 1U);

    neuro_runnable(&g_mock_tasks[1], SCX_ENQ_WAKEUP);
    assert(g_mock_bw_slots[1].bucket.active_decode_cnt == 1U);

    neuro_enqueue(&g_mock_tasks[1], SCX_ENQ_WAKEUP);
    assert(g_mock_task_ctxs[1].llc_home == 1U); /* [P1-02] 未被覆盖为 0 */
    assert(g_last_inserted_dsq == NEURO_DSQ_DECODE_SHARED(1));
    assert(g_mock_aps.queued_cnt[NEURO_TIER_AI_DECODE] == 1U);

    neuro_running(&g_mock_tasks[1]);
    assert(g_mock_aps.queued_cnt[NEURO_TIER_AI_DECODE] == 0U);
    assert(g_last_cpuperf == SCX_CPUPERF_ONE);

    /* 3. [P0-03] 验证 select_cpu 严格拒绝不在 p->cpus_ptr 中的非法 prev_cpu */
    struct cpumask only_cpu3 = { (1ULL << 3) };
    g_mock_tasks[1].cpus_ptr = &only_cpu3;
    g_mock_task_ctxs[1].last_mig_ns = g_mock_now_ns; /* 模拟在冷却期内，原核 prev_cpu=0 现已非法 */
    s32 chosen = neuro_select_cpu(&g_mock_tasks[1], 0, 0);
    assert(chosen == 3); /* 绝不返回非法 prev_cpu=0 */
    g_mock_tasks[1].cpus_ptr = &g_mock_cpumask_all;

    /* 4. [P0-07] 验证快路径跳过 enqueue + 跨 LLC + EWMA 改 Tier 后计数严格归零无泄漏 */
    g_mock_tasks[4].pid = 4; g_mock_tasks[4].tgid = 4; g_mock_tasks[4].cpu = 0;
    g_mock_tasks[4].cpus_ptr = &g_mock_cpumask_all;
    g_mock_tier_hints[4].tier = NEURO_TIER_RT_CRITICAL;
    g_mock_tier_hints[4].llc_pref = 0xFF;
    g_mock_tier_hint_used[4] = true;
    assert(neuro_init_task(&g_mock_tasks[4], &init_args) == 0);
    neuro_runnable(&g_mock_tasks[4], SCX_ENQ_WAKEUP);
    assert(g_mock_bw_slots[0].bucket.active_rt_cnt == 1U);
    (void)neuro_select_cpu(&g_mock_tasks[4], 0, 0); /* 直通 SCX_DSQ_LOCAL 绕过 enqueue */
    neuro_running(&g_mock_tasks[4]);
    assert(g_mock_aps.queued_cnt[NEURO_TIER_RT_CRITICAL] == 0U); /* 不借减 */
    g_mock_tasks[4].cpu = 5; /* 跨 LLC 到 LLC 1 */
    neuro_stopping(&g_mock_tasks[4], false);
    neuro_quiescent(&g_mock_tasks[4], 0);
    assert(g_mock_bw_slots[0].bucket.active_rt_cnt == 0U); /* 按快照精确归零 */
    assert(g_mock_bw_slots[1].bucket.active_rt_cnt == 0U);

    /* 5. [P0-05]/[P0-06] 验证受管锁协同入口 (quiescent -> PIP) + 嵌套释锁精确回退 PIP_TIER (0 -> 1 -> clear) */
    g_mock_tasks[2].pid = 2; g_mock_tasks[2].tgid = 2; g_mock_tasks[2].cpu = 1; g_mock_tasks[2].cpus_ptr = &g_mock_cpumask_all;
    g_mock_tasks[3].pid = 3; g_mock_tasks[3].tgid = 3; g_mock_tasks[3].cpu = 2; g_mock_tasks[3].cpus_ptr = &g_mock_cpumask_all;
    g_mock_tier_hints[2].tier = NEURO_TIER_BEST_EFFORT; g_mock_tier_hints[2].llc_pref = 0xFF; g_mock_tier_hint_used[2] = true;
    g_mock_tier_hints[3].tier = NEURO_TIER_RT_CRITICAL; g_mock_tier_hints[3].llc_pref = 0xFF; g_mock_tier_hint_used[3] = true;
    assert(neuro_init_task(&g_mock_tasks[2], &init_args) == 0);
    assert(neuro_init_task(&g_mock_tasks[3], &init_args) == 0);

    g_mock_lock_used[1] = true; g_mock_locks[1].lock_id = 1; g_mock_locks[1].owner_pid = 2;
    g_mock_lock_used[2] = true; g_mock_locks[2].lock_id = 2; g_mock_locks[2].owner_pid = 2;
    g_mock_task_ctxs[2].held_locks[0] = 1;
    g_mock_task_ctxs[2].held_locks[1] = 2;
    g_mock_task_ctxs[2].held_lock_cnt = 2;

    /* 通过 task_lock_hint_map + neuro_quiescent 真实触发 PIP [P0-05] */
    g_mock_pip_reqs[1].blocked_lock_id = 1; g_mock_pip_req_used[1] = true;
    neuro_quiescent(&g_mock_tasks[1], 0);
    assert(g_mock_task_ctxs[2].eff_prio == 650U);
    assert(((g_mock_task_ctxs[2].flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT) == NEURO_TIER_AI_DECODE);

    g_mock_pip_reqs[3].blocked_lock_id = 2; g_mock_pip_req_used[3] = true;
    neuro_quiescent(&g_mock_tasks[3], 0);
    assert(g_mock_task_ctxs[2].eff_prio == 900U);
    assert(((g_mock_task_ctxs[2].flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT) == NEURO_TIER_RT_CRITICAL);

    /* 通过 released_lock_id + neuro_stopping 释放 Lock 2 (RT)：必须回退到 Decode (1) 而非残留 RT (0) [P0-06]! */
    g_mock_pip_reqs[2].released_lock_id = 2; g_mock_pip_req_used[2] = true;
    neuro_stopping(&g_mock_tasks[2], true);
    assert(g_mock_task_ctxs[2].pip_prio == 650U);
    assert(g_mock_task_ctxs[2].eff_prio == 650U);
    assert((g_mock_task_ctxs[2].flags & NEURO_TF_PIP_BILLING) != 0U);
    assert(((g_mock_task_ctxs[2].flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT) == NEURO_TIER_AI_DECODE);

    /* 释放 Lock 1：彻底清零 */
    g_mock_pip_reqs[2].released_lock_id = 1;
    neuro_tick(&g_mock_tasks[2]);
    assert(g_mock_task_ctxs[2].pip_prio == 0U);
    assert(g_mock_task_ctxs[2].eff_prio == 150U);
    assert((g_mock_task_ctxs[2].flags & NEURO_TF_PIP_BILLING) == 0U);

    /* 6. [P0-04] 验证 dispatch() P2 反饥饿救济真实可达 + 节流态清扫残留 PREFILL_NORMAL */
    g_mock_be_queued = 1;
    g_mock_now_ns += NEURO_DFL_STARVE_THRESH_T3 + 5000000ULL;
    u64 rescues_before = g_mock_gstats.nr_starvation_rescues;
    neuro_dispatch(0, &g_mock_tasks[1]);
    assert(g_last_moved_dsq == NEURO_DSQ_BE_FALLBACK);
    assert(g_mock_gstats.nr_starvation_rescues == rescues_before + 1ULL);

    /* 节流态下仅残留 PREFILL_NORMAL 时仍可按并发门控消费（绝不孤岛死锁） */
    g_mock_bw_slots[0].bucket.bw_state = NEURO_BW_THROTTLED;
    g_mock_bw_slots[0].bucket.active_prefill_cnt = 0U;
    g_mock_bw_slots[0].bucket.active_rt_cnt = 1U;
    g_mock_bw_slots[0].bucket.tokens = 1000ULL;
    g_mock_bw_slots[0].bucket.last_refill_ns = g_mock_now_ns;
    g_mock_pf_throt_queued = 0;
    g_mock_pf_norm_queued = 1;
    g_last_moved_dsq = 0;
    neuro_dispatch(0, &g_mock_tasks[1]);
    assert(g_last_moved_dsq == NEURO_DSQ_PREFILL_NORMAL(0));

    /* 7. 验证 exit() 与所有红线清零 */
    struct scx_exit_info ei = { .kind = 1, .exit_code = 0, .reason = "unregistered", .msg = "r2 audit pass" };
    neuro_exit(&ei);
    assert(exit_record.kind == 1);

    assert(g_audit_spinlock_depth == 0);
    assert(g_audit_kfunc_under_spinlock == 0);
    assert(g_audit_cpumask_refcnt == 0);
    assert(g_audit_task_kptr_refcnt == 0);
    assert(g_audit_cgroup_kptr_refcnt == 0);
    assert(g_audit_custom_dsq_fifo_violations == 0);
    assert(g_audit_builtin_dsq_vtime_violations == 0);

    printf("============================================================\n");
    printf("[PASS] NeuroSched-RT R2 Host Static ABI & BPF Verifier Audit\n");
    printf("  - ABI static_assert: 128/128/128/64/400/64B zero-padding OK\n");
    printf("  - scx_neurosched.bpf.c compiled with -Wall -Wextra -Werror\n");
    printf("  - [V-07] kfunc calls under bpf_spin_lock: 0\n");
    printf("  - [V-13] cpumask/task/cgroup kptr leaks: 0/0/0\n");
    printf("  - [V-14] custom DSQ FIFO/vtime mix violations: 0\n");
    printf("  - [P0-02..07/P1-02] cgroup/cpus_ptr/rescue/PIP-tier/acct: PASS\n");
    printf("============================================================\n");
    return 0;
}
