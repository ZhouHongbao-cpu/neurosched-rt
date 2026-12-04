/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NeuroSched-RT libbpf 用户态控制面与调度器加载器
 *
 * 功能：
 *   1. 打开并加载 BPF skeleton (scx_neurosched.skel.h)，配置 rodata 参数
 *   2. 写入冻结默认或用户定制的 struct neuro_sched_cfg (支持 7 位消融掩码 --flags)
 *   3. 自动探测或映射 CPU -> LLC 拓扑至 cpu_llc_map (热路径零除法)
 *   4. 支持零拷贝下发 AI 阶段语义提示至 task_tier_map / cgroup_tier_map
 *   5. 周期性轮询 global_stats_map / aps_state_map / bw_bucket_map 实时输出遥测
 *   6. 捕获 SIGINT/SIGTERM 优雅卸载并打印内核 struct scx_exit_info 退出诊断
 */

#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/bpf.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "include/neuro_abi.h"
#include "scx_neurosched.skel.h"

static volatile sig_atomic_t g_exit_req = 0;

static void handle_signal(int sig)
{
    (void)sig;
    g_exit_req = 1;
}

static int libbpf_print_cb(enum libbpf_print_level level, const char *fmt, va_list args)
{
    if (level == LIBBPF_DEBUG)
        return 0;
    return vfprintf(stderr, fmt, args);
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0ULL;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct hint_arg {
    uint64_t key;
    uint8_t  tier;
    uint32_t bw_weight;
    bool     is_cgroup;
};

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "NeuroSched-RT Linux 6.12+ sched_ext Loader & Control Plane\n"
            "Usage: %s [options]\n\n"
            "Options:\n"
            "  -f, --flags <hex>          7-bit feature/ablation mask (default: 0x7f)\n"
            "  -l, --llcs <n>             LLC/NUMA domain count (default: auto/2)\n"
            "  -p, --partial              Enable SCX_OPS_SWITCH_PARTIAL (only SCHED_EXT tasks)\n"
            "  -t, --task-tier <pid:tier[:bw]>  Set explicit Phase Hint for PID/TGID (tier 0..3)\n"
            "  -c, --cgroup-tier <cgid:tier>    Set explicit Phase Hint for cgroup_id (tier 0..3)\n"
            "  -i, --interval <sec>       Telemetry print interval in seconds (default: 1)\n"
            "  -h, --help                 Show this help message\n",
            prog);
}

static uint32_t detect_online_cpus(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 0)
        return 1U;
    if (n > (long)NEURO_MAX_CPUS)
        return NEURO_MAX_CPUS;
    return (uint32_t)n;
}

/* 尝试从 sysfs 读取每个 CPU 的 L3 LLC 共享域编号；失败则按均匀拓扑回退 */
static void populate_cpu_llc_map(int map_fd, uint32_t nr_cpus, uint32_t nr_llcs)
{
    for (uint32_t cpu = 0; cpu < nr_cpus && cpu < NEURO_MAX_CPUS; ++cpu) {
        uint32_t llc = (cpu * nr_llcs) / (nr_cpus > 0 ? nr_cpus : 1U);
        char path[128];
        FILE *fp;

        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%u/cache/index3/id", cpu);
        fp = fopen(path, "r");
        if (fp) {
            unsigned int sys_id = 0;
            if (fscanf(fp, "%u", &sys_id) == 1 && sys_id < nr_llcs)
                llc = sys_id;
            fclose(fp);
        }
        if (llc >= NEURO_MAX_LLC_DOMAINS)
            llc = 0;
        (void)bpf_map_update_elem(map_fd, &cpu, &llc, BPF_ANY);
    }
}

static bool parse_hint_arg(const char *s, bool is_cgroup, struct hint_arg *out)
{
    unsigned long long key = 0;
    unsigned int tier = 0;
    unsigned int bw = 0;
    int matched = sscanf(s, "%llu:%u:%u", &key, &tier, &bw);
    if (matched < 2 || tier >= NEURO_MAX_TIERS)
        return false;
    out->key = (uint64_t)key;
    out->tier = (uint8_t)tier;
    out->bw_weight = (matched >= 3) ? (uint32_t)bw : 0U;
    out->is_cgroup = is_cgroup;
    return true;
}

struct neuro_bw_bucket_slot_user {
    struct bpf_spin_lock lock;
    struct neuro_bw_bucket bucket;
};

static void print_telemetry(struct scx_neurosched_bpf *skel, uint32_t nr_llcs)
{
    uint32_t zero = 0;
    struct neuro_global_stats gs;
    struct neuro_aps_domain_state aps;
    struct neuro_bw_bucket_slot_user slot;

    memset(&gs, 0, sizeof(gs));
    memset(&aps, 0, sizeof(aps));

    (void)bpf_map_lookup_elem(bpf_map__fd(skel->maps.global_stats_map), &zero, &gs);
    (void)bpf_map_lookup_elem(bpf_map__fd(skel->maps.aps_state_map), &zero, &aps);

    printf("[NeuroSched-RT] enq=%" PRIu64 " disp=%" PRIu64 " fast=%" PRIu64
           " kick=%" PRIu64 " pip=%" PRIu64 "(cap=%" PRIu64 ",dlk=%" PRIu64 ")"
           " rescue=%" PRIu64 " bankrupt=%" PRIu64 " smt_iso=%" PRIu64
           " mig=%" PRIu64 "(blk=%" PRIu64 ") steal=%" PRIu64
           " aps_ep=%u over=0x%x\n",
           gs.nr_enqueues, gs.nr_dispatches, gs.nr_local_fast_paths,
           gs.nr_preempt_kicks, gs.nr_pip_boosts, gs.nr_pip_depth_capped,
           gs.nr_pip_deadlocks, gs.nr_starvation_rescues, gs.nr_aps_bankruptcies,
           gs.nr_smt_isolated_picks, gs.nr_mig_total, gs.nr_mig_blocked_cooldown,
           gs.nr_steal_success, aps.aps_epoch, aps.over_budget_mask);

    for (uint32_t l = 0; l < nr_llcs && l < NEURO_MAX_LLC_DOMAINS; ++l) {
        memset(&slot, 0, sizeof(slot));
        if (bpf_map_lookup_elem_flags(bpf_map__fd(skel->maps.bw_bucket_map), &l, &slot, BPF_F_LOCK) == 0) {
            const struct neuro_bw_bucket *b = &slot.bucket;
            printf("  LLC[%u]: state=%s tokens=%" PRIu64 "/%" PRIu64
                   " refill=%" PRIu64 "/ms rt=%u dec=%u pf=%u throt_cnt=%" PRIu64 "\n",
                   l, (b->bw_state == NEURO_BW_THROTTLED) ? "THROTTLED" : "NORMAL",
                   b->tokens, b->capacity, b->eff_refill_per_ms,
                   b->active_rt_cnt, b->active_decode_cnt, b->active_prefill_cnt,
                   b->throttle_enter_cnt);
        }
    }
    fflush(stdout);
}

int main(int argc, char **argv)
{
    static const struct option long_opts[] = {
        {"flags",       required_argument, NULL, 'f'},
        {"llcs",        required_argument, NULL, 'l'},
        {"partial",     no_argument,       NULL, 'p'},
        {"task-tier",   required_argument, NULL, 't'},
        {"cgroup-tier", required_argument, NULL, 'c'},
        {"interval",    required_argument, NULL, 'i'},
        {"help",        no_argument,       NULL, 'h'},
        {NULL,          0,                 NULL, 0}
    };

    uint32_t flags = NEURO_CFG_F_ALL;
    uint32_t nr_llcs = 2U;
    uint32_t interval_sec = 1U;
    bool partial = false;
    struct hint_arg hints[64];
    size_t nr_hints = 0;
    int opt;

    while ((opt = getopt_long(argc, argv, "f:l:pt:c:i:h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'f':
            flags = (uint32_t)strtoul(optarg, NULL, 0) & NEURO_CFG_F_ALL;
            break;
        case 'l':
            nr_llcs = (uint32_t)strtoul(optarg, NULL, 0);
            if (nr_llcs == 0 || nr_llcs > NEURO_MAX_LLC_DOMAINS) {
                fprintf(stderr, "Invalid --llcs: %u (range 1..%u)\n", nr_llcs, NEURO_MAX_LLC_DOMAINS);
                return 2;
            }
            break;
        case 'p':
            partial = true;
            break;
        case 't':
            if (nr_hints < 64 && parse_hint_arg(optarg, false, &hints[nr_hints])) {
                nr_hints++;
            } else {
                fprintf(stderr, "Invalid --task-tier: %s\n", optarg);
                return 2;
            }
            break;
        case 'c':
            if (nr_hints < 64 && parse_hint_arg(optarg, true, &hints[nr_hints])) {
                nr_hints++;
            } else {
                fprintf(stderr, "Invalid --cgroup-tier: %s\n", optarg);
                return 2;
            }
            break;
        case 'i':
            interval_sec = (uint32_t)strtoul(optarg, NULL, 0);
            if (interval_sec == 0) interval_sec = 1U;
            break;
        case 'h':
        default:
            print_usage(argv[0]);
            return (opt == 'h') ? 0 : 2;
        }
    }

    uint32_t nr_cpus = detect_online_cpus();
    if (nr_llcs > nr_cpus)
        nr_llcs = nr_cpus;

    libbpf_set_print(libbpf_print_cb);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    struct scx_neurosched_bpf *skel = scx_neurosched_bpf__open();
    if (!skel) {
        fprintf(stderr, "ERROR: Failed to open BPF skeleton\n");
        return 1;
    }

    skel->rodata->nr_cpu_ids = nr_cpus;
    skel->rodata->nr_llc_domains_ro = nr_llcs;
    skel->rodata->switch_partial = partial ? 1U : 0U;
    if (partial)
        skel->struct_ops.neurosched_ops->flags |= skel->rodata->scx_flag_switch_partial_val;

    int err = scx_neurosched_bpf__load(skel);
    if (err) {
        fprintf(stderr, "ERROR: Failed to load BPF skeleton (err=%d: %s)\n", err, strerror(-err));
        scx_neurosched_bpf__destroy(skel);
        return 1;
    }

    /* 下发冻结 ABI 配置与 7 位消融掩码 */
    struct neuro_sched_cfg cfg;
    uint32_t zero = 0;
    neuro_cfg_init_default(&cfg, nr_cpus, nr_llcs);
    cfg.flags = flags;
    if (bpf_map_update_elem(bpf_map__fd(skel->maps.cfg_map), &zero, &cfg, BPF_ANY) != 0) {
        fprintf(stderr, "ERROR: Failed to update cfg_map: %s\n", strerror(errno));
        scx_neurosched_bpf__destroy(skel);
        return 1;
    }

    /* 初始化 CPU -> LLC 拓扑表 */
    populate_cpu_llc_map(bpf_map__fd(skel->maps.cpu_llc_map), nr_cpus, nr_llcs);

    /* 下发初始显式 AI 阶段语义提示 */
    uint64_t now = monotonic_ns();
    for (size_t i = 0; i < nr_hints; ++i) {
        struct neuro_tier_hint h;
        memset(&h, 0, sizeof(h));
        h.tier = hints[i].tier;
        h.llc_pref = 0xFFU;
        h.bw_weight_per_ms = hints[i].bw_weight;
        h.updated_ns = now;
        if (hints[i].is_cgroup) {
            uint64_t k = hints[i].key;
            (void)bpf_map_update_elem(bpf_map__fd(skel->maps.cgroup_tier_map), &k, &h, BPF_ANY);
        } else {
            uint32_t k = (uint32_t)hints[i].key;
            (void)bpf_map_update_elem(bpf_map__fd(skel->maps.task_tier_map), &k, &h, BPF_ANY);
        }
    }

    struct bpf_link *link = bpf_map__attach_struct_ops(skel->maps.neurosched_ops);
    if (!link) {
        fprintf(stderr, "ERROR: Failed to attach sched_ext struct_ops: %s\n", strerror(errno));
        scx_neurosched_bpf__destroy(skel);
        return 1;
    }

    printf("NeuroSched-RT attached! cpus=%u llcs=%u flags=0x%02x partial=%s\n",
           nr_cpus, nr_llcs, flags, partial ? "true" : "false");
    printf("Press Ctrl+C to gracefully detach and restore EEVDF.\n");

    while (!g_exit_req && skel->bss->exit_record.kind == 0) {
        sleep(interval_sec);
        print_telemetry(skel, nr_llcs);
    }

    bpf_link__destroy(link);
    printf("NeuroSched-RT detached. exit_kind=%d exit_code=%" PRId64 " reason='%s' msg='%s'\n",
           skel->bss->exit_record.kind,
           (int64_t)skel->bss->exit_record.exit_code,
           skel->bss->exit_record.reason,
           skel->bss->exit_record.msg);

    scx_neurosched_bpf__destroy(skel);
    return 0;
}
