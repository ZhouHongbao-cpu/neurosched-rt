#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
NeuroSched-RT 自动化性能基准压测与消融实验总控脚本
====================================================
数据来源声明：
  本脚本仅调用本机真实编译的 C++20 高精度周期级多核调度仿真引擎
  `sim_core/cpp_engine/build/neurosched_sim.exe`，所有输出的 JSON/CSV
  指标与轨迹数据均 100% 源自仿真引擎的真实运行结果，严禁任何硬编码或伪造数据。

核心覆盖实验矩阵：
  1. 4 大工业级混部场景 × 4 种调度策略 × 多随机种子（默认 3 组种子：42, 1337, 2025）
     - 场景: batch, chat_stream, ai_rt_mixed, burst_spike
     - 策略: fifo, eevdf, static_prio, neurosched_rt
  2. 系统化单因子/组合消融实验（Ablation Study，覆盖 ai_rt_mixed 与 burst_spike）
     - 利用 RFC-001 第 7 节冻结的 7 位特性开关 neuro_sched_cfg.flags (0x00 ~ 0x7F)
  3. 对抗性护栏专项实测（adversarial_starvation, adversarial_pingpong, stress_10k）
  4. 微秒级多核调度甘特图轨迹导出（ai_rt_mixed: eevdf vs neurosched_rt）
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import platform
import statistics
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


# ==============================================================================
# 冻结契约常量（严格对齐 docs/RFC_001_NeuroSched.md v1.0-frozen）
# ==============================================================================
PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SIM_EXE = PROJECT_ROOT / "sim_core" / "cpp_engine" / "build" / "neurosched_sim.exe"
DEFAULT_RESULTS_DIR = Path(__file__).resolve().parent / "results"

# 4 大主场景
MAIN_SCENARIOS: List[str] = [
    "batch",
    "chat_stream",
    "ai_rt_mixed",
    "burst_spike",
]

# 红队对抗与万级压力场景（用于零饥饿、防乒乓及稳定性护栏验证）
GUARDRAIL_SCENARIOS: List[str] = [
    "adversarial_starvation",
    "adversarial_pingpong",
    "stress_10k",
]

# 4 种调度策略
POLICIES: List[str] = [
    "fifo",
    "eevdf",
    "static_prio",
    "neurosched_rt",
]

# 4 级异构任务域（RFC-001 Section 1.2）
TIERS: List[Tuple[int, str, str]] = [
    (0, "RT_CRITICAL", "Tier-0 RT实时"),
    (1, "AI_DECODE", "Tier-1 AI解码"),
    (2, "AI_PREFILL", "Tier-2 AI预填充"),
    (3, "BEST_EFFORT", "Tier-3 离线批处理"),
]

# RFC-001 Section 7.1: 7 位消融开关位掩码
NEURO_CFG_F_ENABLE_APS = 1 << 0            # 0x01
NEURO_CFG_F_ENABLE_PIP = 1 << 1            # 0x02
NEURO_CFG_F_ENABLE_BW_TB = 1 << 2          # 0x04
NEURO_CFG_F_ENABLE_ANTI_PINGPONG = 1 << 3  # 0x08
NEURO_CFG_F_ENABLE_AGING_RESCUE = 1 << 4   # 0x10
NEURO_CFG_F_ENABLE_SMT_ISOLATION = 1 << 5  # 0x20
NEURO_CFG_F_ENABLE_CPUPERF = 1 << 6        # 0x40
NEURO_CFG_F_ALL = 0x7F

# 系统化消融实验配置矩阵（单因子剥离 + 组合基线）
ABLATION_CONFIGS: List[Dict[str, Any]] = [
    {
        "id": "full",
        "label_en": "Full NeuroSched-RT",
        "label_zh": "完整 NeuroSched-RT",
        "flags": NEURO_CFG_F_ALL,
        "disabled": "无（全特性开启）",
    },
    {
        "id": "no_pip",
        "label_en": "w/o PIP",
        "label_zh": "关闭 PIP 优先级继承",
        "flags": NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_PIP,
        "disabled": "NEURO_CFG_F_ENABLE_PIP (bit 1)",
    },
    {
        "id": "no_bw_tb",
        "label_en": "w/o BW Token Bucket",
        "label_zh": "关闭带宽令牌桶",
        "flags": NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_BW_TB,
        "disabled": "NEURO_CFG_F_ENABLE_BW_TB (bit 2)",
    },
    {
        "id": "no_aps",
        "label_en": "w/o QNX APS",
        "label_zh": "关闭 APS 预算隔离",
        "flags": NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_APS,
        "disabled": "NEURO_CFG_F_ENABLE_APS (bit 0)",
    },
    {
        "id": "no_aging",
        "label_en": "w/o Aging/Rescue",
        "label_zh": "关闭防饥饿老化",
        "flags": NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_AGING_RESCUE,
        "disabled": "NEURO_CFG_F_ENABLE_AGING_RESCUE (bit 4)",
    },
    {
        "id": "no_anti_pp_smt",
        "label_en": "w/o Anti-PP & SMT",
        "label_zh": "关闭防乒乓与SMT隔离",
        "flags": NEURO_CFG_F_ALL & ~(NEURO_CFG_F_ENABLE_ANTI_PINGPONG | NEURO_CFG_F_ENABLE_SMT_ISOLATION),
        "disabled": "ANTI_PINGPONG (bit 3) + SMT_ISOLATION (bit 5)",
    },
    {
        "id": "no_anti_pingpong",
        "label_en": "w/o Anti-PingPong",
        "label_zh": "仅关闭防乒乓冷却",
        "flags": NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_ANTI_PINGPONG,
        "disabled": "NEURO_CFG_F_ENABLE_ANTI_PINGPONG (bit 3)",
    },
    {
        "id": "no_smt",
        "label_en": "w/o SMT Isolation",
        "label_zh": "仅关闭SMT物理核隔离",
        "flags": NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_SMT_ISOLATION,
        "disabled": "NEURO_CFG_F_ENABLE_SMT_ISOLATION (bit 5)",
    },
    {
        "id": "no_cpuperf",
        "label_en": "w/o CPUPerf Boost",
        "label_zh": "仅关闭阶段定向拉频",
        "flags": NEURO_CFG_F_ALL & ~NEURO_CFG_F_ENABLE_CPUPERF,
        "disabled": "NEURO_CFG_F_ENABLE_CPUPERF (bit 6)",
    },
]

ABLATION_SCENARIOS: List[str] = ["ai_rt_mixed", "burst_spike"]


# ==============================================================================
# Schema 适配与统计归一化层（兼容仿真引擎可能采用的分层或扁平 JSON 键名）
# ==============================================================================
def _pick(d: Dict[str, Any], candidates: List[str], default: Any = 0.0) -> Any:
    """按优先级从字典中提取首个存在的键，确保对精确 Schema 变更具备鲁棒性。"""
    for key in candidates:
        if key in d and d[key] is not None:
            return d[key]
    return default


def _to_float(val: Any, default: float = 0.0) -> float:
    try:
        if val is None or (isinstance(val, float) and math.isnan(val)):
            return default
        return float(val)
    except (TypeError, ValueError):
        return default


def _to_int(val: Any, default: int = 0) -> int:
    try:
        if val is None:
            return default
        return int(val)
    except (TypeError, ValueError):
        return default


def _extract_tier_block(raw: Dict[str, Any], tier_idx: int, tier_name: str) -> Dict[str, Any]:
    """
    从仿真引擎 JSON 中提取单个 Tier 的指标块，并统一转换为标准毫秒/微秒字段：
    所有延迟对外统一提供 `*_ms`（毫秒）与 `*_us`（微秒）口径（原始若为 ns 自动换算）。
    """
    tiers_container = _pick(raw, ["tiers", "per_tier", "tier_metrics", "tier_stats"], {})
    block: Dict[str, Any] = {}

    if isinstance(tiers_container, list):
        for item in tiers_container:
            if not isinstance(item, dict):
                continue
            t_id = item.get("tier", item.get("tier_id", item.get("id")))
            t_nm = str(item.get("name", item.get("tier_name", ""))).upper()
            if t_id == tier_idx or t_nm == tier_name or t_nm == f"TIER_{tier_idx}":
                block = item
                break
        if not block and tier_idx < len(tiers_container) and isinstance(tiers_container[tier_idx], dict):
            block = tiers_container[tier_idx]
    elif isinstance(tiers_container, dict):
        for k in [tier_name, tier_name.lower(), str(tier_idx), f"tier_{tier_idx}", f"TIER_{tier_idx}"]:
            if k in tiers_container and isinstance(tiers_container[k], dict):
                block = tiers_container[k]
                break

    def get_ms(base: str, aliases: Optional[List[str]] = None) -> float:
        names = [base] + (aliases or [])
        # 优先精确 *_ms
        for n in names:
            if f"{n}_ms" in block and block[f"{n}_ms"] is not None:
                return _to_float(block[f"{n}_ms"])
        # 其次 *_us -> / 1000
        for n in names:
            if f"{n}_us" in block and block[f"{n}_us"] is not None:
                return _to_float(block[f"{n}_us"]) / 1000.0
        # 其次 *_ns -> / 1e6
        for n in names:
            if f"{n}_ns" in block and block[f"{n}_ns"] is not None:
                return _to_float(block[f"{n}_ns"]) / 1e6
        # 嵌套字典如 response_latency_ms: {p50, p95, p99, p999}
        return 0.0

    # 兼容嵌套结构 block["response_ms"]["p99"]、block["queue_wait_ms"]["p99"] 或扁平字段
    resp_sub = _pick(block, ["response_ms", "response_latency_ms", "resp_ms", "latency_ms"], {})
    resp_sub_us = _pick(block, ["response_us", "response_latency_us", "resp_us"], {})
    resp_sub_ns = _pick(block, ["response_ns", "response_latency_ns", "resp_ns"], {})
    wait_sub = _pick(block, ["queue_wait_ms", "queue_ms", "wait_ms", "queue_latency_ms", "wait_latency_ms"], {})
    wait_sub_us = _pick(block, ["queue_wait_us", "queue_us", "wait_us", "queue_latency_us"], {})
    wait_sub_ns = _pick(block, ["queue_wait_ns", "queue_ns", "wait_ns", "queue_latency_ns"], {})
    lock_sub = _pick(block, ["lock_wait_ms", "lock_ms"], {})

    def pick_pct(flat_prefixes: List[str], sub_ms: Any, sub_us: Any, sub_ns: Any, pct_keys: List[str]) -> float:
        for pfx in flat_prefixes:
            for pk in pct_keys:
                v = get_ms(f"{pfx}_{pk}")
                if v > 0.0:
                    return v
        if isinstance(sub_ms, dict):
            for pk in pct_keys:
                if pk in sub_ms and sub_ms[pk] is not None:
                    return _to_float(sub_ms[pk])
        if isinstance(sub_us, dict):
            for pk in pct_keys:
                if pk in sub_us and sub_us[pk] is not None:
                    return _to_float(sub_us[pk]) / 1000.0
        if isinstance(sub_ns, dict):
            for pk in pct_keys:
                if pk in sub_ns and sub_ns[pk] is not None:
                    return _to_float(sub_ns[pk]) / 1e6
        return 0.0

    resp_p50_ms = pick_pct(["resp", "response", "latency"], resp_sub, resp_sub_us, resp_sub_ns, ["p50", "P50"])
    resp_p95_ms = pick_pct(["resp", "response", "latency"], resp_sub, resp_sub_us, resp_sub_ns, ["p95", "P95"])
    resp_p99_ms = pick_pct(["resp", "response", "latency"], resp_sub, resp_sub_us, resp_sub_ns, ["p99", "P99"])
    resp_p999_ms = pick_pct(["resp", "response", "latency"], resp_sub, resp_sub_us, resp_sub_ns, ["p999", "p99_9", "p99.9", "P999", "P99.9"])
    resp_mean_ms = pick_pct(["resp", "response", "latency"], resp_sub, resp_sub_us, resp_sub_ns, ["mean", "avg"])
    resp_max_ms = pick_pct(["resp", "response", "latency"], resp_sub, resp_sub_us, resp_sub_ns, ["max"])

    wait_p50_ms = pick_pct(["wait", "queue", "sched_delay"], wait_sub, wait_sub_us, wait_sub_ns, ["p50", "P50"])
    wait_p95_ms = pick_pct(["wait", "queue", "sched_delay"], wait_sub, wait_sub_us, wait_sub_ns, ["p95", "P95"])
    wait_p99_ms = pick_pct(["wait", "queue", "sched_delay"], wait_sub, wait_sub_us, wait_sub_ns, ["p99", "P99"])
    wait_p999_ms = pick_pct(["wait", "queue", "sched_delay"], wait_sub, wait_sub_us, wait_sub_ns, ["p999", "p99_9", "p99.9", "P999"])
    wait_max_ms = pick_pct(["wait", "queue", "sched_delay"], wait_sub, wait_sub_us, wait_sub_ns, ["max"])
    if wait_max_ms == 0.0:
        wait_max_ms = get_ms("max_wait", ["max_queue_delay", "max_starve", "starve_max"])

    completed = _to_int(_pick(block, ["count_completed", "completed", "completed_tasks", "count", "num_completed", "tasks_completed"], 0))
    total_tasks = _to_int(_pick(block, ["count_generated", "total", "total_tasks", "submitted", "tasks_total"], completed))
    sla_violated = _to_int(_pick(block, ["sla_violations", "sla_violated", "missed_deadlines", "sla_miss_cnt"], 0))
    sla_threshold_ms = _to_float(_pick(block, ["sla_threshold_ms"], 0.0))

    # 精确区分百分比字段 (0~100) 与比率字段 (0~1)
    if "sla_violation_rate_pct" in block and block["sla_violation_rate_pct"] is not None:
        sla_viol_pct = _to_float(block["sla_violation_rate_pct"])
        sla_viol_rate = sla_viol_pct / 100.0
    else:
        sla_viol_rate = _to_float(_pick(block, ["sla_violation_rate", "sla_miss_rate", "deadline_miss_rate"], -1.0))
        if sla_viol_rate < 0.0:
            sla_viol_rate = (sla_violated / total_tasks) if total_tasks > 0 else 0.0
        elif sla_viol_rate > 1.0 + 1e-6:
            sla_viol_rate = sla_viol_rate / 100.0
        sla_viol_pct = sla_viol_rate * 100.0

    starved = _to_int(_pick(block, ["unfinished", "starved", "starved_tasks", "unfinished_starved"], 0))
    lock_wait_p99_ms = _to_float(lock_sub.get("p99", 0.0)) if isinstance(lock_sub, dict) else 0.0
    lock_wait_max_ms = _to_float(lock_sub.get("max", 0.0)) if isinstance(lock_sub, dict) else 0.0

    return {
        "tier": tier_idx,
        "tier_name": tier_name,
        "total_tasks": total_tasks,
        "completed_tasks": completed,
        "starved_tasks": starved,
        "sla_threshold_ms": sla_threshold_ms,
        "sla_violations": sla_violated,
        "sla_violation_rate": sla_viol_rate,
        "sla_violation_pct": sla_viol_pct,
        "resp_mean_ms": resp_mean_ms,
        "resp_p50_ms": resp_p50_ms,
        "resp_p95_ms": resp_p95_ms,
        "resp_p99_ms": resp_p99_ms,
        "resp_p999_ms": resp_p999_ms,
        "resp_max_ms": resp_max_ms,
        "wait_p50_ms": wait_p50_ms,
        "wait_p95_ms": wait_p95_ms,
        "wait_p99_ms": wait_p99_ms,
        "wait_p999_ms": wait_p999_ms,
        "wait_max_ms": wait_max_ms,
        "lock_wait_p99_ms": lock_wait_p99_ms,
        "lock_wait_max_ms": lock_wait_max_ms,
    }


def normalize_sim_result(raw: Dict[str, Any], meta: Dict[str, Any]) -> Dict[str, Any]:
    """将仿真器原始 JSON 归一化为统一结构，保留 raw 字段以备 100% 溯源审计。"""
    global_blk = _pick(raw, ["summary", "global", "overall", "metrics"], raw)
    if not isinstance(global_blk, dict):
        global_blk = raw

    tiers_norm: Dict[str, Dict[str, Any]] = {}
    for t_idx, t_name, _ in TIERS:
        tiers_norm[t_name] = _extract_tier_block(raw, t_idx, t_name)

    def g_float(keys: List[str], default: float = 0.0) -> float:
        v = _pick(global_blk, keys, None)
        if v is None:
            v = _pick(raw, keys, default)
        return _to_float(v, default)

    def g_int(keys: List[str], default: int = 0) -> int:
        v = _pick(global_blk, keys, None)
        if v is None:
            v = _pick(raw, keys, default)
        return _to_int(v, default)

    # 归一化全局指标（精确对齐 neurosched_sim_cpp20 overall & meta 字段）
    raw_meta = raw.get("meta", {}) if isinstance(raw.get("meta"), dict) else {}
    total_completed = g_int(["total_tasks_completed", "completed_tasks", "total_completed", "tasks_completed"],
                            sum(t["completed_tasks"] for t in tiers_norm.values()))
    total_tasks = g_int(["total_tasks_generated", "total_tasks", "submitted_tasks", "tasks_submitted"],
                        sum(t["total_tasks"] for t in tiers_norm.values()))
    sim_end_ns = _to_float(raw_meta.get("simulated_end_ns", 0.0))
    duration_ms = _to_float(raw_meta.get("duration_ms", 0.0))
    if duration_ms <= 0.0 and sim_end_ns > 0.0:
        duration_ms = sim_end_ns / 1e6
    if duration_ms <= 0.0:
        duration_ms = float(meta.get("duration_ms", 2000) or 2000)

    throughput_tps = g_float(["throughput_tasks_per_sec", "throughput_tps", "tasks_per_sec"],
                             (total_completed / (duration_ms / 1000.0)) if duration_ms > 0 else 0.0)
    decode_tokens_per_sec = g_float(["decode_tokens_per_sec"], 0.0)
    prefill_tokens_per_sec = g_float(["prefill_tokens_per_sec"], 0.0)
    tokens_per_sec = g_float(["throughput_tokens_per_sec", "tokens_per_sec"],
                             decode_tokens_per_sec + prefill_tokens_per_sec)

    if "overall_sla_violation_rate_pct" in global_blk and global_blk["overall_sla_violation_rate_pct"] is not None:
        overall_sla_pct = _to_float(global_blk["overall_sla_violation_rate_pct"])
        overall_sla_rate = overall_sla_pct / 100.0
    else:
        overall_sla_rate = g_float(["overall_sla_violation_rate", "sla_violation_rate", "total_sla_violation_rate"], -1.0)
        if overall_sla_rate < 0.0:
            tot_v = sum(t["sla_violations"] for t in tiers_norm.values())
            overall_sla_rate = (tot_v / total_tasks) if total_tasks > 0 else 0.0
        elif overall_sla_rate > 1.0 + 1e-6:
            overall_sla_rate /= 100.0
        overall_sla_pct = overall_sla_rate * 100.0

    # 关键微内核机理指标
    migrations = g_int(["total_migrations", "migrations", "cross_cpu_migrations", "mig_count"], 0)
    ctx_switches = g_int(["ctx_switches", "total_ctx_switches", "context_switches"], 0)
    mig_per_task = g_float(["migration_rate_per_task"],
                           (migrations / total_completed) if total_completed > 0 else 0.0)
    # 跨核迁移占上下文切换比例（[0, 1] 比率，便于百分比展示）
    mig_rate = (migrations / ctx_switches) if ctx_switches > 0 else 0.0

    mig_blocked_cooldown = g_int(["mig_blocked_cooldown", "mig_blocked_cooldown_cnt", "migrations_blocked_cooldown"], 0)
    pip_boost_cnt = g_int(["pip_boosts", "pip_boost_cnt", "pip_triggers"], 0)
    pip_max_depth = g_int(["pip_max_chain_depth", "pip_max_depth_seen", "max_pip_depth", "pip_max_depth"], 0)
    bw_throttle_cnt = g_int(["bw_throttle_enters", "bw_throttle_enter_cnt", "bw_throttle_cnt", "bw_throttles"], 0)
    bw_throttle_ms = g_float(["bw_throttle_duration_ms"], g_float(["bw_throttle_duration_ns"], 0.0) / 1e6)
    rescue_cnt = g_int(["starvation_rescues", "starvation_rescue_cnt", "rescue_cnt", "aging_rescue_cnt"], 0)
    aps_bankrupt_cnt = g_int(["aps_bankruptcies", "aps_bankrupt_cnt", "bankrupt_cnt", "aps_penalized_cnt"], 0)
    smt_isolated_picks = g_int(["smt_isolated_picks"], 0)
    preempt_kicks = g_int(["preempt_kicks"], 0)
    rt_throttle_events = g_int(["rt_throttle_events"], 0)
    deadlocks = g_int(["deadlocks_detected", "deadlocks", "deadlock_count"], 0)
    starved_unfinished = g_int(["unfinished_starved_tasks", "starved_tasks", "starved_unfinished"],
                               sum(t["starved_tasks"] for t in tiers_norm.values()))

    overhead_avg_ns = g_float(["sched_overhead_avg_ns", "overhead_avg_ns", "sched_decision_avg_ns", "avg_sched_overhead_ns"], 0.0)
    overhead_p99_ns = g_float(["sched_overhead_p99_ns", "overhead_p99_ns", "sched_decision_p99_ns", "p99_sched_overhead_ns"], 0.0)
    cpu_util_pct = g_float(["cpu_utilization_pct", "cpu_util_pct", "avg_cpu_util"], 0.0)
    if 0.0 < cpu_util_pct <= 1.0:
        cpu_util_pct *= 100.0

    max_wait_all_ms = g_float(["max_wait_ms", "global_max_wait_ms"],
                              g_float(["max_wait_ns", "global_max_wait_ns"], 0.0) / 1e6)
    if max_wait_all_ms == 0.0:
        max_wait_all_ms = max((t["wait_max_ms"] for t in tiers_norm.values()), default=0.0)

    return {
        "meta": meta,
        "global": {
            "total_tasks": total_tasks,
            "completed_tasks": total_completed,
            "duration_ms": duration_ms,
            "throughput_tasks_per_sec": throughput_tps,
            "decode_tokens_per_sec": decode_tokens_per_sec,
            "prefill_tokens_per_sec": prefill_tokens_per_sec,
            "throughput_tokens_per_sec": tokens_per_sec,
            "overall_sla_violation_rate": overall_sla_rate,
            "overall_sla_violation_pct": overall_sla_pct,
            "cpu_utilization_pct": cpu_util_pct,
            "total_ctx_switches": ctx_switches,
            "total_migrations": migrations,
            "migration_rate": mig_rate,
            "migration_rate_per_task": mig_per_task,
            "mig_blocked_cooldown_cnt": mig_blocked_cooldown,
            "pip_boost_cnt": pip_boost_cnt,
            "pip_max_depth_seen": pip_max_depth,
            "bw_throttle_enter_cnt": bw_throttle_cnt,
            "bw_throttle_duration_ms": bw_throttle_ms,
            "starvation_rescue_cnt": rescue_cnt,
            "aps_bankrupt_cnt": aps_bankrupt_cnt,
            "smt_isolated_picks": smt_isolated_picks,
            "preempt_kicks": preempt_kicks,
            "rt_throttle_events": rt_throttle_events,
            "deadlocks": deadlocks,
            "starved_unfinished": starved_unfinished,
            "max_wait_all_ms": max_wait_all_ms,
            "sched_overhead_avg_ns": overhead_avg_ns,
            "sched_overhead_p99_ns": overhead_p99_ns,
        },
        "tiers": tiers_norm,
        "raw": raw,
    }


def aggregate_runs(runs: List[Dict[str, Any]]) -> Dict[str, Any]:
    """跨多个随机种子聚合均值、标准差、最小值、最大值。"""
    if not runs:
        return {}

    def stat_dict(vals: List[float]) -> Dict[str, float]:
        mean_v = statistics.fmean(vals) if vals else 0.0
        std_v = statistics.stdev(vals) if len(vals) > 1 else 0.0
        return {
            "mean": round(mean_v, 6),
            "std": round(std_v, 6),
            "min": round(min(vals), 6) if vals else 0.0,
            "max": round(max(vals), 6) if vals else 0.0,
        }

    global_keys = list(runs[0]["global"].keys())
    global_agg = {
        k: stat_dict([_to_float(r["global"][k]) for r in runs])
        for k in global_keys
    }

    tiers_agg: Dict[str, Dict[str, Any]] = {}
    for _, t_name, _ in TIERS:
        t_keys = [k for k in runs[0]["tiers"][t_name].keys() if k not in ("tier", "tier_name")]
        tiers_agg[t_name] = {
            k: stat_dict([_to_float(r["tiers"][t_name][k]) for r in runs])
            for k in t_keys
        }

    return {
        "n_seeds": len(runs),
        "seeds": [r["meta"]["seed"] for r in runs],
        "global": global_agg,
        "tiers": tiers_agg,
    }


# ==============================================================================
# 仿真引擎调用封装
# ==============================================================================
def run_single_simulation(
    sim_exe: Path,
    scenario: str,
    policy: str,
    seed: int,
    cpus: int,
    llcs: int,
    flags: int,
    duration_ms: int,
    out_json: Path,
    out_tasks_csv: Optional[Path] = None,
    out_trace_csv: Optional[Path] = None,
    timeout_sec: int = 120,
) -> Dict[str, Any]:
    """执行单次真实 neurosched_sim.exe 运行，读取并归一化其真实 JSON 输出。"""
    out_json.parent.mkdir(parents=True, exist_ok=True)
    cmd: List[str] = [
        str(sim_exe),
        "--scenario", scenario,
        "--policy", policy,
        "--seed", str(seed),
        "--cpus", str(cpus),
        "--llcs", str(llcs),
        "--flags", f"0x{flags:02x}",
        "--duration-ms", str(duration_ms),
        "--out-json", str(out_json),
        "--quiet",
    ]
    if out_tasks_csv is not None:
        out_tasks_csv.parent.mkdir(parents=True, exist_ok=True)
        cmd.extend(["--out-tasks-csv", str(out_tasks_csv)])
    if out_trace_csv is not None:
        out_trace_csv.parent.mkdir(parents=True, exist_ok=True)
        cmd.extend(["--out-trace-csv", str(out_trace_csv), "--trace-window-ms", "150:450"])

    t0 = time.perf_counter()
    proc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout_sec,
    )
    wall_ms = (time.perf_counter() - t0) * 1000.0

    if proc.returncode != 0:
        raise RuntimeError(
            f"仿真引擎执行失败 (exit={proc.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )

    if not out_json.exists():
        raise FileNotFoundError(
            f"仿真引擎未写出目标 JSON 文件: {out_json}\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )

    with out_json.open("r", encoding="utf-8") as f:
        raw = json.load(f)

    meta = {
        "scenario": scenario,
        "policy": policy,
        "seed": seed,
        "cpus": cpus,
        "llcs": llcs,
        "flags": flags,
        "flags_hex": f"0x{flags:02x}",
        "duration_ms": duration_ms,
        "wall_time_ms": round(wall_ms, 2),
        "out_json": str(out_json),
        "out_tasks_csv": str(out_tasks_csv) if out_tasks_csv else None,
        "out_trace_csv": str(out_trace_csv) if out_trace_csv else None,
        "command": " ".join(cmd),
    }
    return normalize_sim_result(raw, meta)


# ==============================================================================
# CSV 导出工具
# ==============================================================================
def write_scenarios_csv(path: Path, scenario_results: Dict[str, Dict[str, Any]]) -> None:
    """将 4 场景 × 4 策略的统计聚合指标写入扁平 CSV 表。"""
    fieldnames = [
        "scenario", "policy", "n_seeds",
        "throughput_tasks_per_sec_mean", "throughput_tasks_per_sec_std",
        "throughput_tokens_per_sec_mean", "overall_sla_violation_pct_mean",
        "cpu_utilization_pct_mean",
        "total_migrations_mean", "migration_rate_mean", "mig_blocked_cooldown_cnt_mean",
        "pip_boost_cnt_mean", "pip_max_depth_seen_max",
        "bw_throttle_enter_cnt_mean", "bw_throttle_duration_ms_mean",
        "starvation_rescue_cnt_mean", "aps_bankrupt_cnt_mean",
        "deadlocks_max", "starved_unfinished_max",
        "max_wait_all_ms_mean", "max_wait_all_ms_max",
        "sched_overhead_avg_ns_mean", "sched_overhead_p99_ns_mean",
    ]
    for _, t_name, _ in TIERS:
        pfx = t_name.lower()
        fieldnames.extend([
            f"{pfx}_completed_mean",
            f"{pfx}_sla_viol_pct_mean",
            f"{pfx}_resp_p50_ms_mean",
            f"{pfx}_resp_p95_ms_mean",
            f"{pfx}_resp_p99_ms_mean",
            f"{pfx}_resp_p99_ms_std",
            f"{pfx}_resp_p999_ms_mean",
            f"{pfx}_resp_p999_ms_std",
            f"{pfx}_wait_p99_ms_mean",
            f"{pfx}_wait_max_ms_mean",
            f"{pfx}_wait_max_ms_max",
        ])

    with path.open("w", newline="", encoding="utf-8-sig") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames)
        writer.writeheader()
        for sc, pol_map in scenario_results.items():
            for pol, entry in pol_map.items():
                agg = entry["aggregated"]
                g = agg["global"]
                row: Dict[str, Any] = {
                    "scenario": sc,
                    "policy": pol,
                    "n_seeds": agg["n_seeds"],
                    "throughput_tasks_per_sec_mean": g["throughput_tasks_per_sec"]["mean"],
                    "throughput_tasks_per_sec_std": g["throughput_tasks_per_sec"]["std"],
                    "throughput_tokens_per_sec_mean": g["throughput_tokens_per_sec"]["mean"],
                    "overall_sla_violation_pct_mean": g["overall_sla_violation_pct"]["mean"],
                    "cpu_utilization_pct_mean": g["cpu_utilization_pct"]["mean"],
                    "total_migrations_mean": g["total_migrations"]["mean"],
                    "migration_rate_mean": g["migration_rate"]["mean"],
                    "mig_blocked_cooldown_cnt_mean": g["mig_blocked_cooldown_cnt"]["mean"],
                    "pip_boost_cnt_mean": g["pip_boost_cnt"]["mean"],
                    "pip_max_depth_seen_max": g["pip_max_depth_seen"]["max"],
                    "bw_throttle_enter_cnt_mean": g["bw_throttle_enter_cnt"]["mean"],
                    "bw_throttle_duration_ms_mean": g["bw_throttle_duration_ms"]["mean"],
                    "starvation_rescue_cnt_mean": g["starvation_rescue_cnt"]["mean"],
                    "aps_bankrupt_cnt_mean": g["aps_bankrupt_cnt"]["mean"],
                    "deadlocks_max": g["deadlocks"]["max"],
                    "starved_unfinished_max": g["starved_unfinished"]["max"],
                    "max_wait_all_ms_mean": g["max_wait_all_ms"]["mean"],
                    "max_wait_all_ms_max": g["max_wait_all_ms"]["max"],
                    "sched_overhead_avg_ns_mean": g["sched_overhead_avg_ns"]["mean"],
                    "sched_overhead_p99_ns_mean": g["sched_overhead_p99_ns"]["mean"],
                }
                for _, t_name, _ in TIERS:
                    pfx = t_name.lower()
                    td = agg["tiers"][t_name]
                    row[f"{pfx}_completed_mean"] = td["completed_tasks"]["mean"]
                    row[f"{pfx}_sla_viol_pct_mean"] = td["sla_violation_pct"]["mean"]
                    row[f"{pfx}_resp_p50_ms_mean"] = td["resp_p50_ms"]["mean"]
                    row[f"{pfx}_resp_p95_ms_mean"] = td["resp_p95_ms"]["mean"]
                    row[f"{pfx}_resp_p99_ms_mean"] = td["resp_p99_ms"]["mean"]
                    row[f"{pfx}_resp_p99_ms_std"] = td["resp_p99_ms"]["std"]
                    row[f"{pfx}_resp_p999_ms_mean"] = td["resp_p999_ms"]["mean"]
                    row[f"{pfx}_resp_p999_ms_std"] = td["resp_p999_ms"]["std"]
                    row[f"{pfx}_wait_p99_ms_mean"] = td["wait_p99_ms"]["mean"]
                    row[f"{pfx}_wait_max_ms_mean"] = td["wait_max_ms"]["mean"]
                    row[f"{pfx}_wait_max_ms_max"] = td["wait_max_ms"]["max"]
                writer.writerow(row)


def write_ablation_csv(path: Path, ablation_results: Dict[str, Dict[str, Any]]) -> None:
    """将消融实验汇总结果写入扁平 CSV 表（含相对 Full NeuroSched-RT 的退化幅度）。"""
    fieldnames = [
        "scenario", "ablation_id", "label_en", "label_zh", "flags_hex", "disabled",
        "rt_p99_ms", "rt_p999_ms", "rt_p99_degrade_pct", "rt_p999_degrade_pct",
        "decode_p99_ms", "decode_p999_ms", "decode_p99_degrade_pct", "decode_p999_degrade_pct",
        "prefill_p99_ms", "be_wait_max_ms",
        "overall_sla_viol_pct", "rt_sla_viol_pct", "decode_sla_viol_pct",
        "throughput_tasks_per_sec", "total_migrations", "migration_rate",
        "pip_boost_cnt", "bw_throttle_enter_cnt", "starvation_rescue_cnt",
        "sched_overhead_avg_ns",
    ]

    with path.open("w", newline="", encoding="utf-8-sig") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames)
        writer.writeheader()
        for sc, cfg_map in ablation_results.items():
            base = cfg_map["full"]["aggregated"]
            base_rt_p99 = max(base["tiers"]["RT_CRITICAL"]["resp_p99_ms"]["mean"], 1e-9)
            base_rt_p999 = max(base["tiers"]["RT_CRITICAL"]["resp_p999_ms"]["mean"], 1e-9)
            base_dec_p99 = max(base["tiers"]["AI_DECODE"]["resp_p99_ms"]["mean"], 1e-9)
            base_dec_p999 = max(base["tiers"]["AI_DECODE"]["resp_p999_ms"]["mean"], 1e-9)

            for ab_cfg in ABLATION_CONFIGS:
                aid = ab_cfg["id"]
                if aid not in cfg_map:
                    continue
                agg = cfg_map[aid]["aggregated"]
                g = agg["global"]
                rt = agg["tiers"]["RT_CRITICAL"]
                dec = agg["tiers"]["AI_DECODE"]
                pf = agg["tiers"]["AI_PREFILL"]
                be = agg["tiers"]["BEST_EFFORT"]

                rt_p99 = rt["resp_p99_ms"]["mean"]
                rt_p999 = rt["resp_p999_ms"]["mean"]
                dec_p99 = dec["resp_p99_ms"]["mean"]
                dec_p999 = dec["resp_p999_ms"]["mean"]

                writer.writerow({
                    "scenario": sc,
                    "ablation_id": aid,
                    "label_en": ab_cfg["label_en"],
                    "label_zh": ab_cfg["label_zh"],
                    "flags_hex": f"0x{ab_cfg['flags']:02x}",
                    "disabled": ab_cfg["disabled"],
                    "rt_p99_ms": round(rt_p99, 4),
                    "rt_p999_ms": round(rt_p999, 4),
                    "rt_p99_degrade_pct": round((rt_p99 - base_rt_p99) / base_rt_p99 * 100.0, 2),
                    "rt_p999_degrade_pct": round((rt_p999 - base_rt_p999) / base_rt_p999 * 100.0, 2),
                    "decode_p99_ms": round(dec_p99, 4),
                    "decode_p999_ms": round(dec_p999, 4),
                    "decode_p99_degrade_pct": round((dec_p99 - base_dec_p99) / base_dec_p99 * 100.0, 2),
                    "decode_p999_degrade_pct": round((dec_p999 - base_dec_p999) / base_dec_p999 * 100.0, 2),
                    "prefill_p99_ms": round(pf["resp_p99_ms"]["mean"], 4),
                    "be_wait_max_ms": round(be["wait_max_ms"]["max"], 4),
                    "overall_sla_viol_pct": round(g["overall_sla_violation_pct"]["mean"], 4),
                    "rt_sla_viol_pct": round(rt["sla_violation_pct"]["mean"], 4),
                    "decode_sla_viol_pct": round(dec["sla_violation_pct"]["mean"], 4),
                    "throughput_tasks_per_sec": round(g["throughput_tasks_per_sec"]["mean"], 2),
                    "total_migrations": round(g["total_migrations"]["mean"], 2),
                    "migration_rate": round(g["migration_rate"]["mean"], 6),
                    "pip_boost_cnt": round(g["pip_boost_cnt"]["mean"], 2),
                    "bw_throttle_enter_cnt": round(g["bw_throttle_enter_cnt"]["mean"], 2),
                    "starvation_rescue_cnt": round(g["starvation_rescue_cnt"]["mean"], 2),
                    "sched_overhead_avg_ns": round(g["sched_overhead_avg_ns"]["mean"], 2),
                })


# ==============================================================================
# 主流程
# ==============================================================================
def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="NeuroSched-RT 全量自动化真实压测与消融实验总控脚本"
    )
    parser.add_argument(
        "--sim-exe",
        type=Path,
        default=DEFAULT_SIM_EXE,
        help="neurosched_sim.exe 路径",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=DEFAULT_RESULTS_DIR,
        help="结果输出目录（默认 benchmarks/results）",
    )
    parser.add_argument(
        "--seeds",
        type=int,
        nargs="+",
        default=[42, 1337, 2025],
        help="随机种子列表（至少 3 组以确保统计稳健性）",
    )
    parser.add_argument(
        "--cpus",
        type=int,
        default=8,
        help="仿真逻辑 CPU 核数（默认 8 核，4 物理核 × 2 SMT）",
    )
    parser.add_argument(
        "--llcs",
        type=int,
        default=2,
        help="仿真 LLC/NUMA 域数量（默认 2 个 LLC 域）",
    )
    parser.add_argument(
        "--duration-ms",
        type=int,
        default=0,
        help="覆盖各场景默认仿真时长（毫秒，默认 0 表示使用各场景标准默认时长：2000ms / pingpong 1500ms / stress_10k 3000ms）",
    )
    parser.add_argument(
        "--skip-guardrails",
        action="store_true",
        help="跳过红队对抗与 10k 极限压测场景",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="仅打印将要执行的真实命令矩阵而不实际运行",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    sim_exe: Path = args.sim_exe.resolve()
    out_dir: Path = args.out_dir.resolve()
    raw_dir = out_dir / "raw_runs"
    tasks_dir = out_dir / "tasks"
    traces_dir = out_dir / "traces"

    print("=" * 78)
    print("NeuroSched-RT 自动化性能基准压测与消融实验总控")
    print("数据声明：100% 源自高精度周期级仿真引擎（sim_core/cpp_engine）本机实测输出")
    print("=" * 78)
    print(f"仿真引擎路径 : {sim_exe}")
    print(f"输出目录     : {out_dir}")
    print(f"拓扑配置     : {args.cpus} CPUs / {args.llcs} LLC Domains / {args.duration_ms} ms")
    print(f"随机种子组   : {args.seeds}")

    if args.dry_run:
        n_main = len(MAIN_SCENARIOS) * len(POLICIES) * len(args.seeds)
        n_abl = len(ABLATION_SCENARIOS) * len(ABLATION_CONFIGS) * len(args.seeds)
        n_guard = 0 if args.skip_guardrails else len(GUARDRAIL_SCENARIOS) * len(POLICIES) * len(args.seeds)
        print(f"[DRY-RUN] 主矩阵={n_main} 次 | 消融矩阵={n_abl} 次 | 对抗护栏={n_guard} 次 | 合计={n_main + n_abl + n_guard} 次")
        return 0

    if not sim_exe.exists():
        print(f"[ERROR] 未找到仿真引擎可执行文件: {sim_exe}", file=sys.stderr)
        print("请先编译 sim_core/cpp_engine 生成 neurosched_sim.exe 后重试。", file=sys.stderr)
        return 1

    out_dir.mkdir(parents=True, exist_ok=True)
    raw_dir.mkdir(parents=True, exist_ok=True)
    tasks_dir.mkdir(parents=True, exist_ok=True)
    traces_dir.mkdir(parents=True, exist_ok=True)

    rep_seed = args.seeds[0]
    t_all_start = time.perf_counter()

    # --------------------------------------------------------------------------
    # 阶段一：4 大核心场景 × 4 种调度策略 × 多随机种子
    # --------------------------------------------------------------------------
    print("\n[阶段 1/3] 执行 4 大工业级混部场景 × 4 种调度策略全量压测...")
    scenario_results: Dict[str, Dict[str, Any]] = {}

    for sc in MAIN_SCENARIOS:
        scenario_results[sc] = {}
        for pol in POLICIES:
            runs: List[Dict[str, Any]] = []
            for seed in args.seeds:
                out_json = raw_dir / f"main_{sc}_{pol}_seed{seed}.json"
                # 代表性种子导出逐任务明细 CSV（供 CDF / 分布图使用）
                out_tasks = (tasks_dir / f"tasks_{sc}_{pol}_seed{seed}.csv") if seed == rep_seed else None
                # 导出 ai_rt_mixed 与 burst_spike 下 eevdf vs neurosched_rt 的时间轴甘特图轨迹 CSV
                need_trace = (
                    seed == rep_seed
                    and sc in ("ai_rt_mixed", "burst_spike")
                    and pol in ("eevdf", "neurosched_rt")
                )
                out_trace = (traces_dir / f"trace_{sc}_{pol}_seed{seed}.csv") if need_trace else None

                res = run_single_simulation(
                    sim_exe=sim_exe,
                    scenario=sc,
                    policy=pol,
                    seed=seed,
                    cpus=args.cpus,
                    llcs=args.llcs,
                    flags=NEURO_CFG_F_ALL,
                    duration_ms=args.duration_ms,
                    out_json=out_json,
                    out_tasks_csv=out_tasks,
                    out_trace_csv=out_trace,
                )
                runs.append(res)

            agg = aggregate_runs(runs)
            scenario_results[sc][pol] = {
                "aggregated": agg,
                "runs": [
                    {
                        "meta": r["meta"],
                        "global": r["global"],
                        "tiers": r["tiers"],
                    }
                    for r in runs
                ],
            }
            rt_p99 = agg["tiers"]["RT_CRITICAL"]["resp_p99_ms"]["mean"]
            dec_p99 = agg["tiers"]["AI_DECODE"]["resp_p99_ms"]["mean"]
            sla_pct = agg["global"]["overall_sla_violation_pct"]["mean"]
            tps = agg["global"]["throughput_tasks_per_sec"]["mean"]
            print(
                f"  ✓ {sc:14s} | {pol:14s} | RT P99={rt_p99:7.3f}ms | "
                f"Dec P99={dec_p99:7.3f}ms | SLA违约={sla_pct:6.2f}% | 吞吐={tps:8.1f}/s"
            )

    # --------------------------------------------------------------------------
    # 阶段二：核心混部与突发场景系统化消融实验（Ablation Study）
    # --------------------------------------------------------------------------
    print("\n[阶段 2/3] 执行 7 位特性开关系统化消融实验（ai_rt_mixed & burst_spike）...")
    ablation_results: Dict[str, Dict[str, Any]] = {}

    for sc in ABLATION_SCENARIOS:
        ablation_results[sc] = {}
        for ab in ABLATION_CONFIGS:
            aid = ab["id"]
            flags = ab["flags"]
            runs = []
            for seed in args.seeds:
                out_json = raw_dir / f"ablation_{sc}_{aid}_0x{flags:02x}_seed{seed}.json"
                out_tasks = (
                    tasks_dir / f"tasks_ablation_{sc}_{aid}_seed{seed}.csv"
                    if seed == rep_seed else None
                )
                res = run_single_simulation(
                    sim_exe=sim_exe,
                    scenario=sc,
                    policy="neurosched_rt",
                    seed=seed,
                    cpus=args.cpus,
                    llcs=args.llcs,
                    flags=flags,
                    duration_ms=args.duration_ms,
                    out_json=out_json,
                    out_tasks_csv=out_tasks,
                    out_trace_csv=None,
                )
                runs.append(res)

            agg = aggregate_runs(runs)
            ablation_results[sc][aid] = {
                "config": ab,
                "aggregated": agg,
                "runs": [
                    {"meta": r["meta"], "global": r["global"], "tiers": r["tiers"]}
                    for r in runs
                ],
            }
            rt_p99 = agg["tiers"]["RT_CRITICAL"]["resp_p99_ms"]["mean"]
            dec_p99 = agg["tiers"]["AI_DECODE"]["resp_p99_ms"]["mean"]
            be_max = agg["tiers"]["BEST_EFFORT"]["wait_max_ms"]["max"]
            print(
                f"  ✓ {sc:12s} | {aid:16s} (0x{flags:02x}) | "
                f"RT P99={rt_p99:7.3f}ms | Dec P99={dec_p99:7.3f}ms | BE MaxWait={be_max:7.2f}ms"
            )

    # --------------------------------------------------------------------------
    # 阶段三：红队对抗与万级压力护栏验证（零饥饿 / 防乒乓 / 10k 压力）
    # --------------------------------------------------------------------------
    guardrail_results: Dict[str, Dict[str, Any]] = {}
    if not args.skip_guardrails:
        print("\n[阶段 3/3] 执行对抗性护栏与万级并发压力验证...")
        for sc in GUARDRAIL_SCENARIOS:
            guardrail_results[sc] = {}
            sc_seeds = [rep_seed] if sc == "stress_10k" else args.seeds
            for pol in POLICIES:
                runs = []
                for seed in sc_seeds:
                    out_json = raw_dir / f"guard_{sc}_{pol}_seed{seed}.json"
                    out_tasks = (
                        tasks_dir / f"tasks_{sc}_{pol}_seed{seed}.csv"
                        if (seed == rep_seed and sc != "stress_10k") else None
                    )
                    res = run_single_simulation(
                        sim_exe=sim_exe,
                        scenario=sc,
                        policy=pol,
                        seed=seed,
                        cpus=args.cpus,
                        llcs=args.llcs,
                        flags=NEURO_CFG_F_ALL,
                        duration_ms=args.duration_ms,
                        out_json=out_json,
                        out_tasks_csv=out_tasks,
                        out_trace_csv=None,
                    )
                    runs.append(res)

                agg = aggregate_runs(runs)
                guardrail_results[sc][pol] = {
                    "aggregated": agg,
                    "runs": [
                        {"meta": r["meta"], "global": r["global"], "tiers": r["tiers"]}
                        for r in runs
                    ],
                }
                g = agg["global"]
                be_max = agg["tiers"]["BEST_EFFORT"]["wait_max_ms"]["max"]
                print(
                    f"  ✓ {sc:22s} | {pol:14s} | Mig={g['total_migrations']['mean']:7.1f} | "
                    f"BE MaxWait={be_max:7.2f}ms | Starved={g['starved_unfinished']['max']:.0f} | "
                    f"Deadlock={g['deadlocks']['max']:.0f}"
                )

    total_wall_s = time.perf_counter() - t_all_start

    # 精确统计本次实际执行的仿真运行总次数（杜绝人工估算偏差）
    n_runs_main = sum(
        len(pol_entry["runs"])
        for pol_map in scenario_results.values()
        for pol_entry in pol_map.values()
    )
    n_runs_ablation = sum(
        len(ab_entry["runs"])
        for ab_map in ablation_results.values()
        for ab_entry in ab_map.values()
    )
    n_runs_guard = sum(
        len(pol_entry["runs"])
        for pol_map in guardrail_results.values()
        for pol_entry in pol_map.values()
    )
    total_sim_runs = n_runs_main + n_runs_ablation + n_runs_guard

    # --------------------------------------------------------------------------
    # 汇总持久化输出（JSON + CSV）
    # --------------------------------------------------------------------------
    env_info = {
        "generated_at": datetime.now().isoformat(timespec="seconds"),
        "data_provenance": "高精度周期级仿真引擎（sim_core/cpp_engine）本机实测输出（非 Linux 真机采样）",
        "sim_exe": str(sim_exe),
        "platform": platform.platform(),
        "processor": platform.processor(),
        "python_version": platform.python_version(),
        "cpus": args.cpus,
        "llcs": args.llcs,
        "duration_ms": args.duration_ms,
        "seeds": args.seeds,
        "representative_seed": rep_seed,
        "total_sim_runs": total_sim_runs,
        "runs_breakdown": {
            "main_scenarios": n_runs_main,
            "ablation": n_runs_ablation,
            "guardrails": n_runs_guard,
        },
        "total_wall_seconds": round(total_wall_s, 2),
    }

    summary_all = {
        "environment": env_info,
        "scenarios": scenario_results,
        "ablation": ablation_results,
        "guardrails": guardrail_results,
    }

    summary_json_path = out_dir / "summary_all.json"
    with summary_json_path.open("w", encoding="utf-8") as f:
        json.dump(summary_all, f, ensure_ascii=False, indent=2)

    ablation_json_path = out_dir / "ablation_summary.json"
    with ablation_json_path.open("w", encoding="utf-8") as f:
        json.dump({"environment": env_info, "ablation": ablation_results}, f, ensure_ascii=False, indent=2)

    scenarios_csv_path = out_dir / "scenarios_summary.csv"
    write_scenarios_csv(scenarios_csv_path, scenario_results)

    ablation_csv_path = out_dir / "ablation_summary.csv"
    write_ablation_csv(ablation_csv_path, ablation_results)

    print("\n" + "=" * 78)
    print(f"全量真实压测完成！总耗时 {total_wall_s:.2f} 秒")
    print(f"  • 总汇总 JSON : {summary_json_path}")
    print(f"  • 场景汇总 CSV: {scenarios_csv_path}")
    print(f"  • 消融汇总 JSON: {ablation_json_path}")
    print(f"  • 消融汇总 CSV: {ablation_csv_path}")
    print(f"  • 逐任务 CSV  : {tasks_dir}")
    print(f"  • 甘特轨迹 CSV: {traces_dir}")
    print("=" * 78)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
