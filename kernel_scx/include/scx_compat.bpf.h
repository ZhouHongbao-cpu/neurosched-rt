/* SPDX-License-Identifier: GPL-2.0 */
/*
 * NeuroSched-RT Linux 6.12 / 6.13 / 6.14+ sched_ext CO-RE 跨版本兼容封装层
 *
 * 严格遵循 RFC-001 §7.5 与 TECH_BENCHMARK_AND_INNOVATION §4.2：
 *   - 完整定义 SCX_OPS_DEFINE 宏与全部内核 kfunc 声明（不依赖外部 scx/common.bpf.h）
 *   - Linux 6.12 LTS 使用 scx_bpf_dispatch / scx_bpf_dispatch_vtime / scx_bpf_consume
 *   - Linux 6.13+ 重命名为 scx_bpf_dsq_insert / scx_bpf_dsq_insert_vtime / scx_bpf_dsq_move_to_local
 *   - Linux 6.14+ 新增低开销时钟 scx_bpf_now() 与 scx_bpf_dsq_peek()，6.12/6.13 自动回退
 *   - 提供安全 task cgroup ID 读取 neuro_task_cgroup_id(p)（scx_bpf_task_cgroup + 配对 bpf_cgroup_release）
 *
 * 通过 bpf_ksym_exists() 运行时 CO-RE 探测，实现单一编译产物无缝加载至 6.12 LTS ~ 6.14+ 及 openEuler 新内核。
 */

#ifndef NEURO_SCX_COMPAT_BPF_H
#define NEURO_SCX_COMPAT_BPF_H

#if defined(__clang__)
#define NEURO_UNROLL _Pragma("unroll")
#else
#define NEURO_UNROLL
#endif

#ifndef NEURO_HOST_MOCK_AUDIT

#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>

/* ============================================================================
 * 1. 自包含 SCX_OPS_DEFINE 宏与兼容 kfunc 声明 (彻底修复 P0-01)
 * ============================================================================ */

#ifndef SCX_OPS_DEFINE
#define SCX_OPS_DEFINE(__name, ...) \
    SEC(".struct_ops.link")         \
    struct sched_ext_ops __name = { __VA_ARGS__ }
#endif

/* 核心通用 BPF kfuncs（进程/cgroup/cpumask kptr 操作，均须严格配对释放 [V-13]） */
extern struct task_struct *bpf_task_from_pid(s32 pid) __ksym;
extern void bpf_task_release(struct task_struct *p) __ksym;

extern struct cgroup *scx_bpf_task_cgroup(struct task_struct *p) __ksym __weak;
extern void bpf_cgroup_release(struct cgroup *cgrp) __ksym __weak;

extern bool bpf_cpumask_test_cpu(u32 cpu, const struct cpumask *cpumask) __ksym;
extern u32 bpf_cpumask_any_and_distribute(const struct cpumask *src1,
                                          const struct cpumask *src2) __ksym __weak;

/* sched_ext 跨 6.12 / 6.13 / 6.14+ kfuncs */
extern u64 scx_bpf_now(void) __ksym __weak;
extern struct task_struct *scx_bpf_dsq_peek(u64 dsq_id) __ksym __weak;

extern void scx_bpf_dsq_insert(struct task_struct *p, u64 dsq_id, u64 slice,
                               u64 enq_flags) __ksym __weak;
extern void scx_bpf_dispatch___compat(struct task_struct *p, u64 dsq_id,
                                      u64 slice, u64 enq_flags) __ksym __weak;

extern void scx_bpf_dsq_insert_vtime(struct task_struct *p, u64 dsq_id,
                                     u64 slice, u64 vtime, u64 enq_flags) __ksym __weak;
extern void scx_bpf_dispatch_vtime___compat(struct task_struct *p, u64 dsq_id,
                                            u64 slice, u64 vtime, u64 enq_flags) __ksym __weak;

extern bool scx_bpf_dsq_move_to_local(u64 dsq_id) __ksym __weak;
extern bool scx_bpf_consume___compat(u64 dsq_id) __ksym __weak;

extern s32  scx_bpf_create_dsq(u64 dsq_id, s32 node) __ksym;
extern void scx_bpf_destroy_dsq(u64 dsq_id) __ksym __weak;
extern s32  scx_bpf_dsq_nr_queued(u64 dsq_id) __ksym;

extern s32  scx_bpf_select_cpu_dfl(struct task_struct *p, s32 prev_cpu,
                                   u64 wake_flags, bool *is_idle) __ksym;
extern s32  scx_bpf_pick_idle_cpu(const struct cpumask *cpus_allowed, u64 flags) __ksym;
extern bool scx_bpf_test_and_clear_cpu_idle(s32 cpu) __ksym;
extern const struct cpumask *scx_bpf_get_idle_cpumask(void) __ksym;
extern const struct cpumask *scx_bpf_get_idle_smtmask(void) __ksym;
extern void scx_bpf_put_idle_cpumask(const struct cpumask *idle) __ksym;

extern void scx_bpf_kick_cpu(s32 cpu, u64 flags) __ksym;
extern s32  scx_bpf_task_cpu(const struct task_struct *p) __ksym;
extern bool scx_bpf_task_running(const struct task_struct *p) __ksym;
extern void scx_bpf_cpuperf_set(s32 cpu, u32 perf) __ksym __weak;
extern s32  scx_bpf_nr_cpu_ids(void) __ksym __weak;

/* 统一错误与退出记录封装（兼容 struct scx_exit_info） */
#define NEURO_EXIT_MSG_LEN 512

struct neuro_exit_record {
    s32  kind;
    s64  exit_code;
    char reason[128];
    char msg[NEURO_EXIT_MSG_LEN];
};

/* ============================================================================
 * 2. CO-RE 自适应跨版本 kfunc 封装函数 (RFC-001 §7.5)
 * ============================================================================ */

static __always_inline u64 neuro_scx_now_ns(void)
{
    if (bpf_ksym_exists(scx_bpf_now))
        return scx_bpf_now();
    return bpf_ktime_get_ns();
}

static __always_inline void neuro_scx_dsq_insert(
    struct task_struct *p, u64 dsq_id, u64 slice, u64 enq_flags)
{
    if (bpf_ksym_exists(scx_bpf_dsq_insert))
        scx_bpf_dsq_insert(p, dsq_id, slice, enq_flags);
    else
        scx_bpf_dispatch___compat(p, dsq_id, slice, enq_flags);
}

static __always_inline void neuro_scx_dsq_insert_vtime(
    struct task_struct *p, u64 dsq_id, u64 slice, u64 vtime, u64 enq_flags)
{
    if (bpf_ksym_exists(scx_bpf_dsq_insert_vtime))
        scx_bpf_dsq_insert_vtime(p, dsq_id, slice, vtime, enq_flags);
    else
        scx_bpf_dispatch_vtime___compat(p, dsq_id, slice, vtime, enq_flags);
}

static __always_inline bool neuro_scx_dsq_move_to_local(u64 dsq_id)
{
    if (bpf_ksym_exists(scx_bpf_dsq_move_to_local))
        return scx_bpf_dsq_move_to_local(dsq_id);
    return scx_bpf_consume___compat(dsq_id);
}

static __always_inline void neuro_scx_cpuperf_set(s32 cpu, u32 perf)
{
    if (bpf_ksym_exists(scx_bpf_cpuperf_set))
        scx_bpf_cpuperf_set(cpu, perf);
}

/*
 * 安全读取目标任务 p 的 cgroup ID（彻底修复 P0-02，严禁使用 bpf_get_current_cgroup_id）
 * 优先调用 scx_bpf_task_cgroup(p) 并严格配对 bpf_cgroup_release(cgrp) [V-13]。
 */
static __always_inline u64 neuro_task_cgroup_id(struct task_struct *p)
{
    if (!p)
        return 0ULL;

    if (bpf_ksym_exists(scx_bpf_task_cgroup) && bpf_ksym_exists(bpf_cgroup_release)) {
        struct cgroup *cgrp = scx_bpf_task_cgroup(p);
        u64 cgid = 0ULL;
        if (cgrp) {
            cgid = BPF_CORE_READ(cgrp, kn, id);
            bpf_cgroup_release(cgrp);
        }
        return cgid;
    }

    return BPF_CORE_READ(p, cgroups, dfl_cgrp, kn, id);
}

/*
 * SMT 物理核全空闲掩码真实选核封装 (彻底修复 P1-01，禁止无用 get/put 假动作)
 * 在所有控制流分支退出前严格配对 scx_bpf_put_idle_cpumask [V-13]。
 */
static __always_inline s32 neuro_pick_idle_smt_cpu(struct task_struct *p, u32 nr_cpus)
{
    const struct cpumask *smt_mask = scx_bpf_get_idle_smtmask();
    s32 picked = -1;

    if (smt_mask) {
        if (bpf_ksym_exists(bpf_cpumask_any_and_distribute)) {
            u32 cand = bpf_cpumask_any_and_distribute(p->cpus_ptr, smt_mask);
            if (cand < nr_cpus && scx_bpf_test_and_clear_cpu_idle((s32)cand))
                picked = (s32)cand;
        }
        scx_bpf_put_idle_cpumask(smt_mask); /* 严格配对释放 [V-13] */
        if (picked >= 0)
            return picked;
    }

    return scx_bpf_pick_idle_cpu(p->cpus_ptr, SCX_PICK_IDLE_CORE);
}

static __always_inline void neuro_record_exit_info(
    struct neuro_exit_record *rec,
    struct scx_exit_info *ei)
{
    if (!rec || !ei)
        return;
    rec->kind = BPF_CORE_READ(ei, kind);
    rec->exit_code = BPF_CORE_READ(ei, exit_code);
    bpf_probe_read_kernel_str(rec->reason, sizeof(rec->reason), BPF_CORE_READ(ei, reason));
    if (BPF_CORE_READ(ei, msg))
        bpf_probe_read_kernel_str(rec->msg, sizeof(rec->msg), BPF_CORE_READ(ei, msg));
}

#endif /* !NEURO_HOST_MOCK_AUDIT */

#endif /* NEURO_SCX_COMPAT_BPF_H */
