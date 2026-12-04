/* SPDX-License-Identifier: GPL-2.0 OR Apache-2.0 */
/*
 * NeuroSched-RT Dual-Track Shared ABI Contract (RFC-001 v1.1-frozen)
 *
 * 严格遵循 RFC-001 第 7 节冻结契约：
 *   - 内核态 eBPF C (kernel_scx/)
 *   - 高精度多核仿真核 C++20 (sim_core/cpp_engine/)
 *   - 宿主机 C11 静态审计测试 (kernel_scx/tests/)
 *   - 与 Rust #[repr(C)] 结构体 (sim_core/rust_core/src/abi.rs) 100% 字节级同步
 *
 * 所有结构体均满足自然对齐、零隐式填充，并通过编译期静态断言强制校验 sizeof 与 offsetof。
 * 所有核心算术函数均满足 BPF Verifier 红线 [V-01]/[V-04]/[V-08]/[V-09]/[V-12]：
 * 零浮点、热路径无变量除法、无符号时间差防下溢、数组下标掩码收敛。
 */

#ifndef NEUROSCHED_ABI_H
#define NEUROSCHED_ABI_H

#if defined(__BPF__) || defined(__TARGET_ARCH_x86) || defined(__TARGET_ARCH_arm64) || defined(__TARGET_ARCH_riscv)
/* eBPF 内核态编译环境：依赖 vmlinux.h 提供的标准整数类型 */
#ifndef NEURO_BPF_TYPES_DEFINED
#define NEURO_BPF_TYPES_DEFINED
typedef __u8  neuro_u8;
typedef __u16 neuro_u16;
typedef __u32 neuro_u32;
typedef __u64 neuro_u64;
typedef __s32 neuro_s32;
typedef __s64 neuro_s64;
#endif
#ifndef NEURO_INLINE
#define NEURO_INLINE static __always_inline
#endif
#define NEURO_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#define NEURO_OFFSETOF(type, member)   __builtin_offsetof(type, member)
#else
/* 宿主机 C11 / C++20 编译环境 */
#ifdef __cplusplus
#include <cstdint>
#include <cstddef>
#else
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#endif
typedef uint8_t  neuro_u8;
typedef uint16_t neuro_u16;
typedef uint32_t neuro_u32;
typedef uint64_t neuro_u64;
typedef int32_t  neuro_s32;
typedef int64_t  neuro_s64;

#ifndef NEURO_INLINE
#if defined(__GNUC__) || defined(__clang__)
#define NEURO_INLINE static inline __attribute__((always_inline))
#else
#define NEURO_INLINE static inline
#endif
#endif

#ifdef __cplusplus
#define NEURO_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define NEURO_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif
#define NEURO_OFFSETOF(type, member)   offsetof(type, member)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. 核心版本与系统上限常量 (RFC-001 §7.1)
 * ============================================================================ */

#define NEURO_ABI_VERSION              0x00010000U
#define NEURO_MAX_TIERS                4U
#define NEURO_MAX_HELD_LOCKS           8U
#define NEURO_PIP_MAX_DEPTH            8U
#define NEURO_MAX_LLC_DOMAINS          16U
#define NEURO_MAX_CPUS                 256U
#define NEURO_PRIO_MAX                 1023U
#define NEURO_STEAL_MAX_PROBES         4U

/* ============================================================================
 * 2. 四级异构任务域、任务状态、带宽状态与共享锁分类枚举
 * ============================================================================ */

enum neuro_tier {
    NEURO_TIER_RT_CRITICAL = 0,
    NEURO_TIER_AI_DECODE   = 1,
    NEURO_TIER_AI_PREFILL  = 2,
    NEURO_TIER_BEST_EFFORT = 3,
};

enum neuro_task_state {
    NEURO_TS_CREATED      = 0,
    NEURO_TS_QUEUED       = 1,
    NEURO_TS_RUNNING      = 2,
    NEURO_TS_BLOCKED_LOCK = 3,
    NEURO_TS_BLOCKED_IO   = 4,
    NEURO_TS_EXITED       = 5,
};

enum neuro_bw_state {
    NEURO_BW_NORMAL    = 0,
    NEURO_BW_THROTTLED = 1,
};

enum neuro_lock_class {
    NEURO_LOCK_GENERIC   = 0,
    NEURO_LOCK_KV_CACHE  = 1,
    NEURO_LOCK_GPU_QUEUE = 2,
    NEURO_LOCK_IPC_RING  = 3,
};

/* ============================================================================
 * 3. 任务标志、锁标志与 7 位消融特性开关
 * ============================================================================ */

/* neuro_task_ctx.flags 位定义 */
#define NEURO_TF_EXPLICIT_TIER         (1U << 0)  /* 用户态控制面显式 Phase Hint 标注 */
#define NEURO_TF_STARVATION_RESCUE     (1U << 1)  /* 触发防饥饿救济 */
#define NEURO_TF_PIP_BOOSTED           (1U << 2)  /* 当前受 PIP 优先级提升 */
#define NEURO_TF_BW_THROTTLED          (1U << 3)  /* 当前处于带宽节流队列 */
#define NEURO_TF_APS_PENALIZED         (1U << 4)  /* 当前存在 debt 超支惩罚 */
#define NEURO_TF_PINNED_CPU            (1U << 5)  /* 显式亲和绑核任务 */
#define NEURO_TF_BANKRUPT              (1U << 6)  /* 触发 APS Bankruptcy 软熔断（保留 Liveness Floor） */
#define NEURO_TF_PIP_BILLING           (1U << 7)  /* Partition Inheritance 计费继承生效 */
#define NEURO_TF_PIP_TIER_SHIFT        8U         /* bit 8..9 存储 PIP 代理计费目标域 ID (0..3) */
#define NEURO_TF_PIP_TIER_MASK         (3U << NEURO_TF_PIP_TIER_SHIFT)

/* neuro_lock_ctx.flags 位定义 (RFC-001 v1.1-frozen 零破坏 64B ABI 布局) */
#define NEURO_LF_DEADLOCK_DETECTED     (1U << 0)  /* 检测到 PIP 环路死锁 */
#define NEURO_LF_DEPTH_CAPPED          (1U << 1)  /* 传递链触达 D_max=8 上限 */
#define NEURO_LF_INHERITED_VALID       (1U << 2)  /* bit 2 标识锁存在有效等待者计费域 */
#define NEURO_LF_INHERITED_TIER_SHIFT  8U         /* bit 8..9 存储该锁最高等待者所属域 ID (0..3) */
#define NEURO_LF_INHERITED_TIER_MASK   (3U << NEURO_LF_INHERITED_TIER_SHIFT)

/* neuro_sched_cfg.flags 7 位特性消融开关 (Ablation Study) */
#define NEURO_CFG_F_ENABLE_APS           (1U << 0)
#define NEURO_CFG_F_ENABLE_PIP           (1U << 1)
#define NEURO_CFG_F_ENABLE_BW_TB         (1U << 2)
#define NEURO_CFG_F_ENABLE_ANTI_PINGPONG (1U << 3)
#define NEURO_CFG_F_ENABLE_AGING_RESCUE  (1U << 4)
#define NEURO_CFG_F_ENABLE_SMT_ISOLATION (1U << 5)
#define NEURO_CFG_F_ENABLE_CPUPERF       (1U << 6)
#define NEURO_CFG_F_ALL                  (0x7FU)

/* ============================================================================
 * 4. 用户自定义 DSQ ID 拓扑编码 (严格满足 < 1ULL << 63)
 * ============================================================================ */

#define NEURO_DSQ_RT_OVERFLOW            0x100ULL
#define NEURO_DSQ_RESCUE                 0x101ULL
#define NEURO_DSQ_DECODE_BASE            0x200ULL
#define NEURO_DSQ_PREFILL_NORM_BASE      0x300ULL
#define NEURO_DSQ_PREFILL_THROT_BASE     0x400ULL
#define NEURO_DSQ_BE_FALLBACK            0x500ULL

#define NEURO_DSQ_DECODE_SHARED(llc)     (NEURO_DSQ_DECODE_BASE + ((neuro_u64)(llc) & 0x3FULL))
#define NEURO_DSQ_PREFILL_NORMAL(llc)    (NEURO_DSQ_PREFILL_NORM_BASE + ((neuro_u64)(llc) & 0x3FULL))
#define NEURO_DSQ_PREFILL_THROTTLED(llc) (NEURO_DSQ_PREFILL_THROT_BASE + ((neuro_u64)(llc) & 0x3FULL))

/* ============================================================================
 * 5. RFC-001 §7.4 全套默认超参数常量
 * ============================================================================ */

#define NEURO_DFL_APS_WINDOW_NS          50000000ULL    /* 50 ms */
#define NEURO_DFL_MIN_GRANULARITY_NS     200000ULL      /* 200 us */
#define NEURO_DFL_RESCUE_SLICE_NS        1000000ULL     /* 1 ms */
#define NEURO_DFL_DEBT_DECAY_PERIOD_NS   16777216ULL    /* 2^24 ns (~16.78 ms) */
#define NEURO_DFL_MAX_DEBT_NS            100000000ULL   /* 100 ms */
#define NEURO_DFL_PREFILL_THROT_SLICE_NS 1500000ULL     /* 1.5 ms */
#define NEURO_DFL_MIG_COOLDOWN_NS        5000000ULL     /* 5 ms */
#define NEURO_DFL_STEAL_COOLDOWN_NS      500000ULL      /* 500 us */
#define NEURO_DFL_WATCHDOG_TIMEOUT_NS    5000000000ULL  /* 5 s */

#define NEURO_DFL_RESCUE_PRIO            880U
#define NEURO_DFL_MIG_IMBALANCE_THRESH   2U

#define NEURO_DFL_APS_SHARE_T0           250U
#define NEURO_DFL_APS_SHARE_T1           400U
#define NEURO_DFL_APS_SHARE_T2           250U
#define NEURO_DFL_APS_SHARE_T3           100U

#define NEURO_DFL_BASE_PRIO_T0           900U
#define NEURO_DFL_BASE_PRIO_T1           650U
#define NEURO_DFL_BASE_PRIO_T2           400U
#define NEURO_DFL_BASE_PRIO_T3           150U

#define NEURO_DFL_PRIO_FLOOR_T0          800U
#define NEURO_DFL_PRIO_FLOOR_T1          500U
#define NEURO_DFL_PRIO_FLOOR_T2          250U
#define NEURO_DFL_PRIO_FLOOR_T3          50U

#define NEURO_DFL_PRIO_CEIL_T0           999U
#define NEURO_DFL_PRIO_CEIL_T1           849U
#define NEURO_DFL_PRIO_CEIL_T2           620U
#define NEURO_DFL_PRIO_CEIL_T3           380U

#define NEURO_DFL_BASE_SLICE_T0          1000000ULL     /* 1 ms */
#define NEURO_DFL_BASE_SLICE_T1          2000000ULL     /* 2 ms */
#define NEURO_DFL_BASE_SLICE_T2          4000000ULL     /* 4 ms */
#define NEURO_DFL_BASE_SLICE_T3          2000000ULL     /* 2 ms */

#define NEURO_DFL_CACHE_HOT_T0           1000000ULL     /* 1 ms */
#define NEURO_DFL_CACHE_HOT_T1           2000000ULL     /* 2 ms */
#define NEURO_DFL_CACHE_HOT_T2           4000000ULL     /* 4 ms */
#define NEURO_DFL_CACHE_HOT_T3           2000000ULL     /* 2 ms */

#define NEURO_DFL_STARVE_THRESH_T0       4000000ULL     /* 4 ms */
#define NEURO_DFL_STARVE_THRESH_T1       10000000ULL    /* 10 ms */
#define NEURO_DFL_STARVE_THRESH_T2       40000000ULL    /* 40 ms */
#define NEURO_DFL_STARVE_THRESH_T3       80000000ULL    /* 80 ms */

#define NEURO_DFL_TASK_QUOTA_T0          12500000ULL    /* 12.5 ms */
#define NEURO_DFL_TASK_QUOTA_T1          20000000ULL    /* 20 ms */
#define NEURO_DFL_TASK_QUOTA_T2          20000000ULL    /* 20 ms */
#define NEURO_DFL_TASK_QUOTA_T3          10000000ULL    /* 10 ms */

#define NEURO_DFL_AGE_RATE_Q10_T0        4096U
#define NEURO_DFL_AGE_RATE_Q10_T1        8192U
#define NEURO_DFL_AGE_RATE_Q10_T2        3072U
#define NEURO_DFL_AGE_RATE_Q10_T3        2048U

#define NEURO_DFL_MAX_AGE_BOOST_T0       99U
#define NEURO_DFL_MAX_AGE_BOOST_T1       199U
#define NEURO_DFL_MAX_AGE_BOOST_T2       220U
#define NEURO_DFL_MAX_AGE_BOOST_T3       230U

#define NEURO_DFL_DEBT_PEN_Q10_T0        2048U
#define NEURO_DFL_DEBT_PEN_Q10_T1        2048U
#define NEURO_DFL_DEBT_PEN_Q10_T2        4096U
#define NEURO_DFL_DEBT_PEN_Q10_T3        4096U

#define NEURO_DFL_MAX_DEBT_PEN_T0        100U
#define NEURO_DFL_MAX_DEBT_PEN_T1        150U
#define NEURO_DFL_MAX_DEBT_PEN_T2        150U
#define NEURO_DFL_MAX_DEBT_PEN_T3        100U

#define NEURO_DFL_BW_CAPACITY            65536ULL       /* 64 MB 等效信用 */
#define NEURO_DFL_BW_BASE_REFILL_PER_MS  16384ULL       /* 16 GB/s */
#define NEURO_DFL_BW_MIN_REFILL_PER_MS   1024ULL        /* 1 GB/s */
#define NEURO_DFL_BW_THROT_LOW_WM        8192ULL        /* 12.5% */
#define NEURO_DFL_BW_UNTHROT_HIGH_WM     24576ULL       /* 37.5% */
#define NEURO_DFL_BW_PREFILL_COST_PER_MS 4096U          /* 4 GB/s/核 */
#define NEURO_DFL_BW_MAX_THROT_CONC      1U
#define NEURO_DFL_BW_PRESSURE_LVL1       1U
#define NEURO_DFL_BW_PRESSURE_LVL2       3U
#define NEURO_DFL_BW_PRESSURE_LVL3       6U

/* ============================================================================
 * 6. 六大冻结核心 ABI 结构体 (零隐式填充, RFC-001 §7.2)
 * ============================================================================ */

/* 1. 任务调度上下文：精确 128 字节 (2 Cache Lines)，零隐式填充 */
struct neuro_task_ctx {
    neuro_u32 pid;                              /* offset   0 (4B) */
    neuro_u32 tgid;                             /* offset   4 (4B) */
    neuro_u8  tier;                             /* offset   8 (1B) enum neuro_tier */
    neuro_u8  state;                            /* offset   9 (1B) enum neuro_task_state */
    neuro_u8  held_lock_cnt;                    /* offset  10 (1B) 0..NEURO_MAX_HELD_LOCKS */
    neuro_u8  llc_home;                         /* offset  11 (1B) 亲和 LLC 域 ID */
    neuro_u16 base_prio;                        /* offset  12 (2B) 0..1023 */
    neuro_u16 eff_prio;                         /* offset  14 (2B) 0..1023 当前有效优先级 */
    neuro_u16 pip_prio;                         /* offset  16 (2B) 0..1023 PIP 继承优先级 */
    neuro_u16 last_cpu;                         /* offset  18 (2B) 最近运行的逻辑 CPU */
    neuro_u32 flags;                            /* offset  20 (4B) NEURO_TF_* 位掩码 */
    neuro_u32 blocked_on_lock_id;               /* offset  24 (4B) 正在阻塞的锁 ID (0=无) */
    neuro_u32 bw_weight_per_ms;                 /* offset  28 (4B) 带宽消耗权重 tokens/ms */
    neuro_u64 ready_since_ns;                   /* offset  32 (8B) 连续就绪起始时间戳 */
    neuro_u64 last_run_at_ns;                   /* offset  40 (8B) 最近运行结束/切换时间戳 */
    neuro_u64 last_mig_ns;                      /* offset  48 (8B) 最近跨核迁移时间戳 */
    neuro_u64 win_runtime_ns;                   /* offset  56 (8B) 当前 APS 窗口累计运行时间 */
    neuro_u64 debt_ns;                          /* offset  64 (8B) 流氓预算超支债务时间 */
    neuro_u64 slice_rem_ns;                     /* offset  72 (8B) 残余/当前分配时间片 */
    neuro_u64 vtime_key;                        /* offset  80 (8B) 单调编码 DSQ 排序键 */
    neuro_u32 aps_epoch;                        /* offset  88 (4B) 上次记账的 APS 窗口编号 */
    neuro_u32 mig_count;                        /* offset  92 (4B) 累计跨核迁移次数 */
    neuro_u32 held_locks[NEURO_MAX_HELD_LOCKS]; /* offset  96 (32B) 定长嵌套持锁 ID 数组 */
}; /* sizeof == 128 */

/* 2. 无锁每核状态上下文：64 字节对齐，精确 128 字节，消除 False Sharing */
struct __attribute__((aligned(64))) neuro_cpu_ctx {
    neuro_u32 cpu_id;                           /* offset   0 (4B) */
    neuro_u32 llc_id;                           /* offset   4 (4B) */
    neuro_u32 curr_pid;                         /* offset   8 (4B) 0 表示当前 idle */
    neuro_u8  curr_tier;                        /* offset  12 (1B) 0xFF 表示 idle */
    neuro_u8  is_idle;                          /* offset  13 (1B) 1=空闲, 0=忙 */
    neuro_u16 curr_eff_prio;                    /* offset  14 (2B) 当前运行任务有效优先级 */
    neuro_u32 nr_local_queued;                  /* offset  16 (4B) 本地队列深度估算 */
    neuro_u32 nr_active_rt;                     /* offset  20 (4B) 本核活跃 Tier-0 计数 */
    neuro_u32 nr_active_decode;                 /* offset  24 (4B) 本核活跃 Tier-1 计数 */
    neuro_u32 nr_active_prefill;                /* offset  28 (4B) 本核活跃 Tier-2 计数 */
    neuro_u64 last_sched_ns;                    /* offset  32 (8B) 上次调度决策时间 */
    neuro_u64 last_steal_ns;                    /* offset  40 (8B) 上次 Work-Stealing 时间 */
    neuro_u64 local_dispatch_cnt;               /* offset  48 (8B) 本地直通派发计数 */
    neuro_u64 steal_success_cnt;                /* offset  56 (8B) 跨核窃取成功计数 */
    neuro_u64 preempt_kick_cnt;                 /* offset  64 (8B) 抢占 IPI 触发计数 */
    neuro_u64 mig_blocked_cooldown_cnt;         /* offset  72 (8B) 冷却期拦截乒乓次数 */
    neuro_u64 domain_run_ns[NEURO_MAX_TIERS];   /* offset  80 (32B) 本核各域累计运行时间 */
    neuro_u64 rescue_cnt;                       /* offset 112 (8B) 本核执行防饥饿救济次数 */
    neuro_u64 ctx_switch_cnt;                   /* offset 120 (8B) 本核上下文切换总次数 */
}; /* sizeof == 128 */

/* 3. 每 LLC 域显存/Cache 带宽感知令牌桶：64 字节对齐，精确 128 字节 */
struct __attribute__((aligned(64))) neuro_bw_bucket {
    neuro_u32 llc_id;                           /* offset   0 (4B) */
    neuro_u32 bw_state;                         /* offset   4 (4B) enum neuro_bw_state */
    neuro_u64 tokens;                           /* offset   8 (8B) 当前剩余令牌 */
    neuro_u64 capacity;                         /* offset  16 (8B) 桶最大容量 */
    neuro_u64 base_refill_per_ms;               /* offset  24 (8B) 无压基准补充速率 */
    neuro_u64 min_refill_per_ms;                /* offset  32 (8B) 极高压兜底速率 */
    neuro_u64 throttle_low_wm;                  /* offset  40 (8B) 触发节流下水位 */
    neuro_u64 unthrottle_high_wm;               /* offset  48 (8B) 解除节流上水位 */
    neuro_u64 last_refill_ns;                   /* offset  56 (8B) 上次惰性补充时间戳 */
    neuro_u32 active_rt_cnt;                    /* offset  64 (4B) 本 LLC 活跃 RT 总数 */
    neuro_u32 active_decode_cnt;                /* offset  68 (4B) 本 LLC 活跃 Decode 总数 */
    neuro_u32 active_prefill_cnt;               /* offset  72 (4B) 当前并发运行 Prefill 核数 */
    neuro_u32 max_throttled_conc;               /* offset  76 (4B) 节流态最大 Prefill 并发核数 */
    neuro_u64 throttle_enter_cnt;               /* offset  80 (8B) 累计进入节流态次数 */
    neuro_u64 throttle_duration_ns;             /* offset  88 (8B) 累计处于节流态时长 */
    neuro_u64 tokens_consumed_total;            /* offset  96 (8B) 累计消耗令牌数 */
    neuro_u64 last_throttle_ts_ns;              /* offset 104 (8B) 最近进入节流时间戳 */
    neuro_u64 eff_refill_per_ms;                /* offset 112 (8B) 当前生效动态补充速率 */
    neuro_u64 reserved;                         /* offset 120 (8B) 预留对齐 */
}; /* sizeof == 128 */

/* 4. 有界链 PIP 受管锁上下文：64 字节对齐，精确 64 字节 */
struct __attribute__((aligned(64))) neuro_lock_ctx {
    neuro_u32 lock_id;                          /* offset   0 (4B) 非 0 唯一标识 */
    neuro_u32 owner_pid;                        /* offset   4 (4B) 当前持锁者 PID (0=未持有) */
    neuro_u32 top_waiter_pid;                   /* offset   8 (4B) 最高优等待者 PID */
    neuro_u16 inherited_prio;                   /* offset  12 (2B) 等待队列最高优先级 */
    neuro_u16 waiter_cnt;                       /* offset  14 (2B) 当前等待者总数 */
    neuro_u8  lock_class;                       /* offset  16 (1B) enum neuro_lock_class */
    neuro_u8  max_chain_depth_seen;             /* offset  17 (1B) 历史最大 PIP 传递深度 */
    neuro_u16 flags;                            /* offset  18 (2B) NEURO_LF_* 位掩码 */
    neuro_u32 pip_boost_cnt;                    /* offset  20 (4B) 触发 PIP 提升次数 */
    neuro_u64 acquire_ts_ns;                    /* offset  24 (8B) 最近获锁时间戳 */
    neuro_u64 max_hold_ns;                      /* offset  32 (8B) 历史最长持锁临界区时长 */
    neuro_u64 total_contend_cnt;                /* offset  40 (8B) 累计发生争用次数 */
    neuro_u64 total_wait_ns;                    /* offset  48 (8B) 累计等待时长 */
    neuro_u64 reserved;                         /* offset  56 (8B) 预留对齐 */
}; /* sizeof == 64 */

/* 5. 全局调度超参数与 APS 域配置表：精确 400 字节，零隐式填充 */
struct neuro_sched_cfg {
    neuro_u32 version;                               /* offset   0 (4B) NEURO_ABI_VERSION */
    neuro_u32 nr_cpus;                               /* offset   4 (4B) */
    neuro_u32 nr_llc_domains;                        /* offset   8 (4B) */
    neuro_u32 flags;                                 /* offset  12 (4B) NEURO_CFG_F_* 特性开关 */
    neuro_u64 aps_window_ns;                         /* offset  16 (8B) APS 滑动窗口长度 */
    neuro_u64 min_granularity_ns;                    /* offset  24 (8B) 最短抢占时间片下限 */
    neuro_u64 rescue_slice_ns;                       /* offset  32 (8B) 防饥饿救济时间片 */
    neuro_u64 debt_decay_period_ns;                  /* offset  40 (8B) 债务半衰周期 (2^24 ns) */
    neuro_u64 max_debt_ns;                           /* offset  48 (8B) 最大债务上限 */
    neuro_u64 cache_hot_ns[NEURO_MAX_TIERS];         /* offset  56 (32B) 各域缓存粘滞窗口 */
    neuro_u64 mig_cooldown_ns;                       /* offset  88 (8B) 跨核迁移冷却期 */
    neuro_u64 base_slice_ns[NEURO_MAX_TIERS];        /* offset  96 (32B) 各域基础时间片 */
    neuro_u64 prefill_throttled_slice_ns;            /* offset 128 (8B) Prefill 节流态时间片 */
    neuro_u64 starve_thresh_ns[NEURO_MAX_TIERS];     /* offset 136 (32B) 各域防饥饿红线 */
    neuro_u64 domain_budget_ns[NEURO_MAX_TIERS];     /* offset 168 (32B) 预计算每窗口域保障核时 */
    neuro_u64 task_quota_ns[NEURO_MAX_TIERS];        /* offset 200 (32B) 单任务单窗口软配额 */
    neuro_u32 aps_share_permille[NEURO_MAX_TIERS];   /* offset 232 (16B) 域保障千分比 */
    neuro_u16 base_prio[NEURO_MAX_TIERS];            /* offset 248 (8B) */
    neuro_u16 prio_floor[NEURO_MAX_TIERS];           /* offset 256 (8B) */
    neuro_u16 prio_ceil[NEURO_MAX_TIERS];            /* offset 264 (8B) */
    neuro_u16 rescue_prio;                           /* offset 272 (2B) 防饥饿救济优先级 (880) */
    neuro_u16 pip_max_depth;                         /* offset 274 (2B) PIP 最大链深 (8) */
    neuro_u16 mig_imbalance_thresh;                  /* offset 276 (2B) 迁移负载差滞回阈值 (2) */
    neuro_u16 steal_max_probes;                      /* offset 278 (2B) 单次最大窃取探测数 (4) */
    neuro_u32 age_rate_q10[NEURO_MAX_TIERS];         /* offset 280 (16B) Q10 定点老化斜率 */
    neuro_u16 max_age_boost[NEURO_MAX_TIERS];        /* offset 296 (8B) 老化增益上限 */
    neuro_u32 debt_pen_q10[NEURO_MAX_TIERS];         /* offset 304 (16B) Q10 定点债务惩罚斜率 */
    neuro_u16 max_debt_pen[NEURO_MAX_TIERS];         /* offset 320 (8B) 债务惩罚上限 */
    neuro_u64 bw_capacity;                           /* offset 328 (8B) */
    neuro_u64 bw_base_refill_per_ms;                 /* offset 336 (8B) */
    neuro_u64 bw_min_refill_per_ms;                  /* offset 344 (8B) */
    neuro_u64 bw_throttle_low_wm;                    /* offset 352 (8B) */
    neuro_u64 bw_unthrottle_high_wm;                 /* offset 360 (8B) */
    neuro_u32 bw_default_prefill_cost_per_ms;        /* offset 368 (4B) */
    neuro_u32 bw_max_throttled_conc;                 /* offset 372 (4B) */
    neuro_u32 bw_pressure_lvl1;                      /* offset 376 (4B) */
    neuro_u32 bw_pressure_lvl2;                      /* offset 380 (4B) */
    neuro_u32 bw_pressure_lvl3;                      /* offset 384 (4B) */
    neuro_u32 reserved;                              /* offset 388 (4B) */
    neuro_u64 watchdog_timeout_ns;                   /* offset 392 (8B) 自检防僵死超时阈值 */
}; /* sizeof == 400 */

/* 6. 全局 APS 域实时窗口账本：64 字节对齐，精确 64 字节 */
struct __attribute__((aligned(64))) neuro_aps_domain_state {
    neuro_u64 win_start_ns;                          /* offset   0 (8B) 当前窗口起始时间戳 */
    neuro_u32 aps_epoch;                             /* offset   8 (4B) 单调递增窗口纪元号 */
    neuro_u32 over_budget_mask;                      /* offset  12 (4B) bit d=1 表示域 d 已超支 */
    neuro_u64 used_ns[NEURO_MAX_TIERS];              /* offset  16 (32B) 本窗口各域累计核时 */
    neuro_u32 queued_cnt[NEURO_MAX_TIERS];           /* offset  48 (16B) 各域全局就绪任务计数 */
}; /* sizeof == 64 */

/* 7. 用户态/内核态显式 AI 阶段语义提示 (task_tier_map / cgroup_tier_map 值结构): 精确 16 字节 */
struct neuro_tier_hint {
    neuro_u8  tier;                                  /* offset  0 (1B) enum neuro_tier */
    neuro_u8  llc_pref;                              /* offset  1 (1B) 0xFF=自动 */
    neuro_u16 flags;                                 /* offset  2 (2B) 附加标志 */
    neuro_u32 bw_weight_per_ms;                      /* offset  4 (4B) 0=使用默认权重 */
    neuro_u64 updated_ns;                            /* offset  8 (8B) 更新时间戳 */
}; /* sizeof == 16 */

/* 8. 全局遥测统计结构 (供内核态统计与用户态控制面实时轮询): 精确 128 字节 */
struct __attribute__((aligned(64))) neuro_global_stats {
    neuro_u64 nr_enqueues;                           /* offset   0 (8B) */
    neuro_u64 nr_dispatches;                         /* offset   8 (8B) */
    neuro_u64 nr_local_fast_paths;                   /* offset  16 (8B) */
    neuro_u64 nr_preempt_kicks;                      /* offset  24 (8B) */
    neuro_u64 nr_starvation_rescues;                 /* offset  32 (8B) */
    neuro_u64 nr_aps_bankruptcies;                   /* offset  40 (8B) */
    neuro_u64 nr_pip_boosts;                         /* offset  48 (8B) */
    neuro_u64 nr_pip_depth_capped;                   /* offset  56 (8B) */
    neuro_u64 nr_pip_deadlocks;                      /* offset  64 (8B) */
    neuro_u64 nr_bw_throttles;                       /* offset  72 (8B) */
    neuro_u64 nr_bw_unthrottle_kicks;                /* offset  80 (8B) */
    neuro_u64 nr_smt_isolated_picks;                 /* offset  88 (8B) */
    neuro_u64 nr_mig_total;                          /* offset  96 (8B) */
    neuro_u64 nr_mig_blocked_cooldown;               /* offset 104 (8B) */
    neuro_u64 nr_steal_success;                      /* offset 112 (8B) */
    neuro_u64 nr_fallback_global;                    /* offset 120 (8B) */
}; /* sizeof == 128 */

/* ============================================================================
 * 7. 编译期 ABI 尺寸与偏移强断言 (零隐式填充验证)
 * ============================================================================ */

NEURO_STATIC_ASSERT(sizeof(struct neuro_task_ctx) == 128, "neuro_task_ctx must be 128 bytes");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_task_ctx, ready_since_ns) == 32, "task_ctx.ready_since_ns offset");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_task_ctx, held_locks) == 96, "task_ctx.held_locks offset");

NEURO_STATIC_ASSERT(sizeof(struct neuro_cpu_ctx) == 128, "neuro_cpu_ctx must be 128 bytes");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_cpu_ctx, domain_run_ns) == 80, "cpu_ctx.domain_run_ns offset");

NEURO_STATIC_ASSERT(sizeof(struct neuro_bw_bucket) == 128, "neuro_bw_bucket must be 128 bytes");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_bw_bucket, active_rt_cnt) == 64, "bw_bucket.active_rt_cnt offset");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_bw_bucket, eff_refill_per_ms) == 112, "bw_bucket.eff_refill_per_ms offset");

NEURO_STATIC_ASSERT(sizeof(struct neuro_lock_ctx) == 64, "neuro_lock_ctx must be 64 bytes");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_lock_ctx, acquire_ts_ns) == 24, "lock_ctx.acquire_ts_ns offset");

NEURO_STATIC_ASSERT(sizeof(struct neuro_sched_cfg) == 400, "neuro_sched_cfg must be 400 bytes");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_sched_cfg, cache_hot_ns) == 56, "sched_cfg.cache_hot_ns offset");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_sched_cfg, aps_share_permille) == 232, "sched_cfg.aps_share_permille offset");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_sched_cfg, bw_capacity) == 328, "sched_cfg.bw_capacity offset");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_sched_cfg, watchdog_timeout_ns) == 392, "sched_cfg.watchdog_timeout_ns offset");

NEURO_STATIC_ASSERT(sizeof(struct neuro_aps_domain_state) == 64, "neuro_aps_domain_state must be 64 bytes");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_aps_domain_state, used_ns) == 16, "aps_state.used_ns offset");
NEURO_STATIC_ASSERT(NEURO_OFFSETOF(struct neuro_aps_domain_state, queued_cnt) == 48, "aps_state.queued_cnt offset");

NEURO_STATIC_ASSERT(sizeof(struct neuro_tier_hint) == 16, "neuro_tier_hint must be 16 bytes");
NEURO_STATIC_ASSERT(sizeof(struct neuro_global_stats) == 128, "neuro_global_stats must be 128 bytes");

/* 关键优先级隔离不变量验证 */
NEURO_STATIC_ASSERT(NEURO_DFL_PRIO_CEIL_T1 < NEURO_DFL_RESCUE_PRIO, "Tier-1 ceil must be < rescue_prio");
NEURO_STATIC_ASSERT(NEURO_DFL_RESCUE_PRIO < NEURO_DFL_BASE_PRIO_T0, "rescue_prio must be < Tier-0 base_prio");
NEURO_STATIC_ASSERT((NEURO_DFL_APS_SHARE_T0 + NEURO_DFL_APS_SHARE_T1 + NEURO_DFL_APS_SHARE_T2 + NEURO_DFL_APS_SHARE_T3) == 1000U,
                    "APS permille sum must equal 1000");

/* ============================================================================
 * 8. 双轨 1:1 纯整数核心决策函数 (RFC-001 §3.1, §5.2, §5.3, §6.2, [V-12])
 * ============================================================================ */

/* Partition Inheritance 锁计费域辅助读写 (零破坏 64B neuro_lock_ctx ABI) */
NEURO_INLINE void neuro_lock_set_inherited_tier(struct neuro_lock_ctx *lctx, neuro_u8 tier)
{
    lctx->flags = (neuro_u16)((lctx->flags & (neuro_u16)(~NEURO_LF_INHERITED_TIER_MASK))
                | (neuro_u16)(((neuro_u32)(tier & 3U)) << NEURO_LF_INHERITED_TIER_SHIFT)
                | (neuro_u16)NEURO_LF_INHERITED_VALID);
}

NEURO_INLINE void neuro_lock_clear_inherited_tier(struct neuro_lock_ctx *lctx)
{
    lctx->flags = (neuro_u16)(lctx->flags & (neuro_u16)(~(NEURO_LF_INHERITED_TIER_MASK | NEURO_LF_INHERITED_VALID)));
}

NEURO_INLINE neuro_u8 neuro_lock_get_inherited_tier(const struct neuro_lock_ctx *lctx)
{
    return (neuro_u8)((lctx->flags & NEURO_LF_INHERITED_TIER_MASK) >> NEURO_LF_INHERITED_TIER_SHIFT);
}

/* 初始化冻结默认超参数并预计算 domain_budget_ns（仅在 init 路径执行除法） */
NEURO_INLINE void neuro_cfg_init_default(
    struct neuro_sched_cfg *cfg,
    neuro_u32 nr_cpus,
    neuro_u32 nr_llc_domains)
{
    neuro_u32 cpus = (nr_cpus == 0U) ? 1U : ((nr_cpus > NEURO_MAX_CPUS) ? NEURO_MAX_CPUS : nr_cpus);
    neuro_u32 llcs = (nr_llc_domains == 0U) ? 1U : ((nr_llc_domains > NEURO_MAX_LLC_DOMAINS) ? NEURO_MAX_LLC_DOMAINS : nr_llc_domains);

    cfg->version                    = NEURO_ABI_VERSION;
    cfg->nr_cpus                    = cpus;
    cfg->nr_llc_domains             = llcs;
    cfg->flags                      = NEURO_CFG_F_ALL;

    cfg->aps_window_ns              = NEURO_DFL_APS_WINDOW_NS;
    cfg->min_granularity_ns         = NEURO_DFL_MIN_GRANULARITY_NS;
    cfg->rescue_slice_ns            = NEURO_DFL_RESCUE_SLICE_NS;
    cfg->debt_decay_period_ns       = NEURO_DFL_DEBT_DECAY_PERIOD_NS;
    cfg->max_debt_ns                = NEURO_DFL_MAX_DEBT_NS;

    cfg->cache_hot_ns[0]            = NEURO_DFL_CACHE_HOT_T0;
    cfg->cache_hot_ns[1]            = NEURO_DFL_CACHE_HOT_T1;
    cfg->cache_hot_ns[2]            = NEURO_DFL_CACHE_HOT_T2;
    cfg->cache_hot_ns[3]            = NEURO_DFL_CACHE_HOT_T3;
    cfg->mig_cooldown_ns            = NEURO_DFL_MIG_COOLDOWN_NS;

    cfg->base_slice_ns[0]           = NEURO_DFL_BASE_SLICE_T0;
    cfg->base_slice_ns[1]           = NEURO_DFL_BASE_SLICE_T1;
    cfg->base_slice_ns[2]           = NEURO_DFL_BASE_SLICE_T2;
    cfg->base_slice_ns[3]           = NEURO_DFL_BASE_SLICE_T3;
    cfg->prefill_throttled_slice_ns = NEURO_DFL_PREFILL_THROT_SLICE_NS;

    cfg->starve_thresh_ns[0]        = NEURO_DFL_STARVE_THRESH_T0;
    cfg->starve_thresh_ns[1]        = NEURO_DFL_STARVE_THRESH_T1;
    cfg->starve_thresh_ns[2]        = NEURO_DFL_STARVE_THRESH_T2;
    cfg->starve_thresh_ns[3]        = NEURO_DFL_STARVE_THRESH_T3;

    cfg->aps_share_permille[0]      = NEURO_DFL_APS_SHARE_T0;
    cfg->aps_share_permille[1]      = NEURO_DFL_APS_SHARE_T1;
    cfg->aps_share_permille[2]      = NEURO_DFL_APS_SHARE_T2;
    cfg->aps_share_permille[3]      = NEURO_DFL_APS_SHARE_T3;

    cfg->domain_budget_ns[0]        = ((neuro_u64)cpus * cfg->aps_window_ns * (neuro_u64)cfg->aps_share_permille[0]) / 1000ULL;
    cfg->domain_budget_ns[1]        = ((neuro_u64)cpus * cfg->aps_window_ns * (neuro_u64)cfg->aps_share_permille[1]) / 1000ULL;
    cfg->domain_budget_ns[2]        = ((neuro_u64)cpus * cfg->aps_window_ns * (neuro_u64)cfg->aps_share_permille[2]) / 1000ULL;
    cfg->domain_budget_ns[3]        = ((neuro_u64)cpus * cfg->aps_window_ns * (neuro_u64)cfg->aps_share_permille[3]) / 1000ULL;

    cfg->task_quota_ns[0]           = NEURO_DFL_TASK_QUOTA_T0;
    cfg->task_quota_ns[1]           = NEURO_DFL_TASK_QUOTA_T1;
    cfg->task_quota_ns[2]           = NEURO_DFL_TASK_QUOTA_T2;
    cfg->task_quota_ns[3]           = NEURO_DFL_TASK_QUOTA_T3;

    cfg->base_prio[0]               = NEURO_DFL_BASE_PRIO_T0;
    cfg->base_prio[1]               = NEURO_DFL_BASE_PRIO_T1;
    cfg->base_prio[2]               = NEURO_DFL_BASE_PRIO_T2;
    cfg->base_prio[3]               = NEURO_DFL_BASE_PRIO_T3;

    cfg->prio_floor[0]              = NEURO_DFL_PRIO_FLOOR_T0;
    cfg->prio_floor[1]              = NEURO_DFL_PRIO_FLOOR_T1;
    cfg->prio_floor[2]              = NEURO_DFL_PRIO_FLOOR_T2;
    cfg->prio_floor[3]              = NEURO_DFL_PRIO_FLOOR_T3;

    cfg->prio_ceil[0]               = NEURO_DFL_PRIO_CEIL_T0;
    cfg->prio_ceil[1]               = NEURO_DFL_PRIO_CEIL_T1;
    cfg->prio_ceil[2]               = NEURO_DFL_PRIO_CEIL_T2;
    cfg->prio_ceil[3]               = NEURO_DFL_PRIO_CEIL_T3;

    cfg->rescue_prio                = NEURO_DFL_RESCUE_PRIO;
    cfg->pip_max_depth              = NEURO_PIP_MAX_DEPTH;
    cfg->mig_imbalance_thresh       = NEURO_DFL_MIG_IMBALANCE_THRESH;
    cfg->steal_max_probes           = NEURO_STEAL_MAX_PROBES;

    cfg->age_rate_q10[0]            = NEURO_DFL_AGE_RATE_Q10_T0;
    cfg->age_rate_q10[1]            = NEURO_DFL_AGE_RATE_Q10_T1;
    cfg->age_rate_q10[2]            = NEURO_DFL_AGE_RATE_Q10_T2;
    cfg->age_rate_q10[3]            = NEURO_DFL_AGE_RATE_Q10_T3;

    cfg->max_age_boost[0]           = NEURO_DFL_MAX_AGE_BOOST_T0;
    cfg->max_age_boost[1]           = NEURO_DFL_MAX_AGE_BOOST_T1;
    cfg->max_age_boost[2]           = NEURO_DFL_MAX_AGE_BOOST_T2;
    cfg->max_age_boost[3]           = NEURO_DFL_MAX_AGE_BOOST_T3;

    cfg->debt_pen_q10[0]            = NEURO_DFL_DEBT_PEN_Q10_T0;
    cfg->debt_pen_q10[1]            = NEURO_DFL_DEBT_PEN_Q10_T1;
    cfg->debt_pen_q10[2]            = NEURO_DFL_DEBT_PEN_Q10_T2;
    cfg->debt_pen_q10[3]            = NEURO_DFL_DEBT_PEN_Q10_T3;

    cfg->max_debt_pen[0]            = NEURO_DFL_MAX_DEBT_PEN_T0;
    cfg->max_debt_pen[1]            = NEURO_DFL_MAX_DEBT_PEN_T1;
    cfg->max_debt_pen[2]            = NEURO_DFL_MAX_DEBT_PEN_T2;
    cfg->max_debt_pen[3]            = NEURO_DFL_MAX_DEBT_PEN_T3;

    cfg->bw_capacity                = NEURO_DFL_BW_CAPACITY;
    cfg->bw_base_refill_per_ms      = NEURO_DFL_BW_BASE_REFILL_PER_MS;
    cfg->bw_min_refill_per_ms       = NEURO_DFL_BW_MIN_REFILL_PER_MS;
    cfg->bw_throttle_low_wm         = NEURO_DFL_BW_THROT_LOW_WM;
    cfg->bw_unthrottle_high_wm      = NEURO_DFL_BW_UNTHROT_HIGH_WM;
    cfg->bw_default_prefill_cost_per_ms = NEURO_DFL_BW_PREFILL_COST_PER_MS;
    cfg->bw_max_throttled_conc      = NEURO_DFL_BW_MAX_THROT_CONC;
    cfg->bw_pressure_lvl1           = NEURO_DFL_BW_PRESSURE_LVL1;
    cfg->bw_pressure_lvl2           = NEURO_DFL_BW_PRESSURE_LVL2;
    cfg->bw_pressure_lvl3           = NEURO_DFL_BW_PRESSURE_LVL3;
    cfg->reserved                   = 0U;
    cfg->watchdog_timeout_ns        = NEURO_DFL_WATCHDOG_TIMEOUT_NS;
}

/* 单调无损 vtime_key 编码：Higher-is-Better 优先级 + 同级严格 FIFO (RFC-001 §6.2) */
NEURO_INLINE neuro_u64 neuro_encode_vtime_key(neuro_u16 eff_prio, neuro_u64 enqueue_ts_ns)
{
    neuro_u64 clamped_prio = (eff_prio > NEURO_PRIO_MAX) ? (neuro_u64)NEURO_PRIO_MAX : (neuro_u64)eff_prio;
    neuro_u64 inv_prio     = (neuro_u64)NEURO_PRIO_MAX - clamped_prio;
    neuro_u64 ts_tick      = (enqueue_ts_ns >> 10) & ((1ULL << 48) - 1ULL);
    return (inv_prio << 48) | ts_tick;
}

/* 零浮点 64 位整数定点化有效优先级与防饥饿老化计算 (RFC-001 §3.1.1) */
NEURO_INLINE neuro_u16 neuro_calc_eff_prio_ex(
    struct neuro_task_ctx *t,
    const struct neuro_sched_cfg *cfg,
    neuro_u64 now_ns,
    neuro_u8 apply_debt_decay)
{
    neuro_u32 d = (neuro_u32)(t->tier & 3U);
    neuro_u64 wait_ns = (now_ns > t->ready_since_ns) ? (now_ns - t->ready_since_ns) : 0ULL;
    neuro_u64 w_ms    = wait_ns >> 20;
    neuro_u32 age_boost = 0U;
    neuro_u32 debt_pen  = 0U;
    neuro_u32 raw;
    neuro_u32 eff_base;
    neuro_u32 eff_aged;
    neuro_u32 pip_p;
    neuro_u32 final_p;

    if (w_ms > 65535ULL)
        w_ms = 65535ULL;

    /* 1. 老化增益 (仅启用 AGING_RESCUE 时生效) */
    if (cfg->flags & NEURO_CFG_F_ENABLE_AGING_RESCUE) {
        neuro_u64 raw_boost = (w_ms * (neuro_u64)cfg->age_rate_q10[d]) >> 10;
        if (raw_boost > (neuro_u64)cfg->max_age_boost[d])
            raw_boost = (neuro_u64)cfg->max_age_boost[d];
        age_boost = (neuro_u32)raw_boost;
    }

    /* 2. 债务自然指数半衰 (纯右移 >> 24，零除法) */
    if (apply_debt_decay && t->debt_ns > 0ULL) {
        neuro_u64 idle_ns = (now_ns > t->last_run_at_ns) ? (now_ns - t->last_run_at_ns) : 0ULL;
        if (idle_ns >= cfg->debt_decay_period_ns) {
            neuro_u64 decay_steps = idle_ns >> 24;
            if (decay_steps > 16ULL)
                decay_steps = 16ULL;
            t->debt_ns >>= decay_steps;
            if (t->debt_ns == 0ULL)
                t->flags &= ~(NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT);
        }
    }

    /* 3. 流氓任务债务惩罚 */
    if ((cfg->flags & NEURO_CFG_F_ENABLE_APS) && t->debt_ns > 0ULL) {
        neuro_u64 d_ms = t->debt_ns >> 20;
        neuro_u64 raw_pen;
        if (d_ms > 65535ULL)
            d_ms = 65535ULL;
        raw_pen = (d_ms * (neuro_u64)cfg->debt_pen_q10[d]) >> 10;
        if (raw_pen > (neuro_u64)cfg->max_debt_pen[d])
            raw_pen = (neuro_u64)cfg->max_debt_pen[d];
        debt_pen = (neuro_u32)raw_pen;
    }

    /* 4. 饱和加减合成基础有效优先级 */
    raw = (neuro_u32)t->base_prio + age_boost;
    if (raw > debt_pen)
        eff_base = raw - debt_pen;
    else
        eff_base = 0U;

    if (eff_base < (neuro_u32)cfg->prio_floor[d])
        eff_base = (neuro_u32)cfg->prio_floor[d];
    if (eff_base > (neuro_u32)cfg->prio_ceil[d])
        eff_base = (neuro_u32)cfg->prio_ceil[d];

    /* 5. 防饥饿逃逸判定 (仅 Tier-1/2/3 且 debt_ns == 0 且启用 AGING_RESCUE) */
    eff_aged = eff_base;
    if ((cfg->flags & NEURO_CFG_F_ENABLE_AGING_RESCUE) &&
        d >= NEURO_TIER_AI_DECODE &&
        wait_ns >= cfg->starve_thresh_ns[d] &&
        t->debt_ns == 0ULL) {
        t->flags |= NEURO_TF_STARVATION_RESCUE;
        if ((neuro_u32)cfg->rescue_prio > eff_aged)
            eff_aged = (neuro_u32)cfg->rescue_prio;
    } else {
        t->flags &= ~NEURO_TF_STARVATION_RESCUE;
    }

    /* 6. 叠加 Bounded-Chain PIP 继承优先级 */
    pip_p = (cfg->flags & NEURO_CFG_F_ENABLE_PIP) ? (neuro_u32)t->pip_prio : 0U;
    final_p = (eff_aged > pip_p) ? eff_aged : pip_p;
    if (final_p > NEURO_PRIO_MAX)
        final_p = NEURO_PRIO_MAX;

    t->eff_prio = (neuro_u16)final_p;
    return t->eff_prio;
}

NEURO_INLINE neuro_u16 neuro_calc_eff_prio(
    struct neuro_task_ctx *t,
    const struct neuro_sched_cfg *cfg,
    neuro_u64 now_ns)
{
    return neuro_calc_eff_prio_ex(t, cfg, now_ns, 1U);
}

/* 带宽令牌桶：压力标量与分段右移动态补充速率 (RFC-001 §5.2) */
NEURO_INLINE neuro_u32 neuro_bw_pressure_load(const struct neuro_bw_bucket *b)
{
    return (b->active_rt_cnt << 1) + b->active_decode_cnt;
}

NEURO_INLINE neuro_u64 neuro_bw_calc_refill_rate(
    const struct neuro_bw_bucket *b,
    const struct neuro_sched_cfg *cfg,
    neuro_u32 p_load)
{
    neuro_u64 r;
    if (p_load < cfg->bw_pressure_lvl1) {
        return b->base_refill_per_ms;
    } else if (p_load < cfg->bw_pressure_lvl2) {
        return b->base_refill_per_ms >> 1;
    } else if (p_load < cfg->bw_pressure_lvl3) {
        return b->base_refill_per_ms >> 2;
    } else {
        r = b->base_refill_per_ms >> 4;
        return (r < b->min_refill_per_ms) ? b->min_refill_per_ms : r;
    }
}

/* 带宽令牌桶：惰性令牌补充 (RFC-001 §5.2) */
NEURO_INLINE void neuro_bw_refill_lazy(
    struct neuro_bw_bucket *b,
    const struct neuro_sched_cfg *cfg,
    neuro_u64 now_ns)
{
    neuro_u32 p_load = neuro_bw_pressure_load(b);
    neuro_u64 r_eff  = neuro_bw_calc_refill_rate(b, cfg, p_load);
    neuro_u64 dt_ns;
    neuro_u64 add_tok;

    b->eff_refill_per_ms = r_eff;

    if (now_ns <= b->last_refill_ns)
        return;

    dt_ns = now_ns - b->last_refill_ns;
    if (dt_ns > 1000000000ULL)
        dt_ns = 1000000000ULL;

    add_tok = (dt_ns * r_eff) >> 20;
    if (add_tok > 0ULL) {
        neuro_u64 next_tok = b->tokens + add_tok;
        if (next_tok > b->capacity)
            next_tok = b->capacity;
        b->tokens = next_tok;
        b->last_refill_ns = now_ns;
    }
}

/* 带宽令牌桶：运行片段令牌饱和扣减 (RFC-001 §5.2) */
NEURO_INLINE neuro_u64 neuro_bw_consume_tokens(
    struct neuro_bw_bucket *b,
    neuro_u64 delta_ns,
    neuro_u32 bw_weight_per_ms)
{
    neuro_u64 clamped_dt = (delta_ns > 100000000ULL) ? 100000000ULL : delta_ns;
    neuro_u64 cost       = (clamped_dt * (neuro_u64)bw_weight_per_ms) >> 20;

    if (cost > 0ULL) {
        if (b->tokens > cost)
            b->tokens -= cost;
        else
            b->tokens = 0ULL;
        b->tokens_consumed_total += cost;
    }
    return cost;
}

/*
 * 带宽令牌桶状态机步进 (RFC-001 §5.3)
 * 返回值：
 *    1 : 从 NEURO_BW_THROTTLED 解除至 NEURO_BW_NORMAL (需主动唤醒积压 Prefill)
 *   -1 : 从 NEURO_BW_NORMAL 进入 NEURO_BW_THROTTLED
 *    0 : 状态保持不变
 */
NEURO_INLINE neuro_s32 neuro_bw_step_state(
    struct neuro_bw_bucket *b,
    const struct neuro_sched_cfg *cfg,
    neuro_u64 now_ns)
{
    neuro_u32 p_load;

    if (!(cfg->flags & NEURO_CFG_F_ENABLE_BW_TB)) {
        if (b->bw_state == NEURO_BW_THROTTLED) {
            b->bw_state = NEURO_BW_NORMAL;
            return 1;
        }
        return 0;
    }

    neuro_bw_refill_lazy(b, cfg, now_ns);
    p_load = neuro_bw_pressure_load(b);

    if (b->bw_state == NEURO_BW_NORMAL) {
        if (b->tokens <= b->throttle_low_wm && p_load > 0U) {
            b->bw_state = NEURO_BW_THROTTLED;
            b->last_throttle_ts_ns = now_ns;
            b->throttle_enter_cnt++;
            return -1;
        }
    } else {
        if (b->tokens >= b->unthrottle_high_wm || p_load == 0U) {
            b->bw_state = NEURO_BW_NORMAL;
            if (now_ns > b->last_throttle_ts_ns)
                b->throttle_duration_ns += (now_ns - b->last_throttle_ts_ns);
            return 1;
        }
    }
    return 0;
}

/* 初始化每 LLC 带宽令牌桶默认值 */
NEURO_INLINE void neuro_bw_bucket_init(
    struct neuro_bw_bucket *b,
    const struct neuro_sched_cfg *cfg,
    neuro_u32 llc_id,
    neuro_u64 now_ns)
{
    b->llc_id               = llc_id;
    b->bw_state             = NEURO_BW_NORMAL;
    b->tokens               = cfg->bw_capacity;
    b->capacity             = cfg->bw_capacity;
    b->base_refill_per_ms   = cfg->bw_base_refill_per_ms;
    b->min_refill_per_ms    = cfg->bw_min_refill_per_ms;
    b->throttle_low_wm      = cfg->bw_throttle_low_wm;
    b->unthrottle_high_wm   = cfg->bw_unthrottle_high_wm;
    b->last_refill_ns       = now_ns;
    b->active_rt_cnt        = 0U;
    b->active_decode_cnt    = 0U;
    b->active_prefill_cnt   = 0U;
    b->max_throttled_conc   = cfg->bw_max_throttled_conc;
    b->throttle_enter_cnt   = 0ULL;
    b->throttle_duration_ns = 0ULL;
    b->tokens_consumed_total = 0ULL;
    b->last_throttle_ts_ns  = 0ULL;
    b->eff_refill_per_ms    = cfg->bw_base_refill_per_ms;
    b->reserved             = 0ULL;
}

#ifdef __cplusplus
}
#endif

#endif /* NEUROSCHED_ABI_H */
