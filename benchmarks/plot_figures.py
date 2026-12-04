#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
NeuroSched-RT 科研级（OSDI/SOSP 水准）300 DPI 可视化绘图脚本
============================================================
数据来源声明：
  本脚本仅读取 `benchmarks/results/` 下由 `run_benchmarks.py` 调用真实仿真引擎
  `sim_core/cpp_engine/build/neurosched_sim.exe` 产生的真实 JSON / CSV 实测数据，
  绝不包含任何硬编码或模拟伪造数据。

产出 6 张 300 DPI 高清科研图表至 `benchmarks/figures/`：
  1. fig1_4scenarios_tail_latency.png     : 4 大场景 × 4 调度器 P50/P95/P99/P99.9 尾延迟分组柱状对比
  2. fig2_latency_cdf_comparison.png      : ai_rt_mixed 与 burst_spike 下 RT/Decode 响应延迟 CDF + 尾部局部放大
  3. fig3_gantt_timeline_preemption.png   : 真实轨迹渲染的多核调度甘特图（EEVDF vs NeuroSched-RT）
  4. fig4_ablation_study.png              : 7 位特性开关系统化消融实验贡献拆解图
  5. fig5_throughput_vs_sla_pareto.png    : 吞吐量 vs SLA 违约率 Pareto 权衡 + 调度决策开销（ns/op）
  6. fig6_migration_and_starvation_guard.png : 跨核防乒乓迁移率 + 低优任务最大等待上界（零饥饿护栏）
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.font_manager as fm
import matplotlib.patches as mpatches
from matplotlib.ticker import FuncFormatter
from mpl_toolkits.axes_grid1.inset_locator import inset_axes
import numpy as np
import pandas as pd


# ==============================================================================
# 路径与学术视觉风格配置
# ==============================================================================
BENCH_DIR = Path(__file__).resolve().parent
DEFAULT_RESULTS_DIR = BENCH_DIR / "results"
DEFAULT_FIGURES_DIR = BENCH_DIR / "figures"

POLICY_ORDER = ["fifo", "eevdf", "static_prio", "neurosched_rt"]
POLICY_LABELS = {
    "fifo": "FIFO (RT Throttling)",
    "eevdf": "Linux EEVDF",
    "static_prio": "Static-Prio",
    "neurosched_rt": "NeuroSched-RT (Ours)",
}
POLICY_SHORT = {
    "fifo": "FIFO",
    "eevdf": "EEVDF",
    "static_prio": "Static-Prio",
    "neurosched_rt": "NeuroSched-RT",
}
# 色盲友好、顶会期刊高区分度配色
POLICY_COLORS = {
    "fifo": "#64748B",          # 沉稳板岩灰
    "eevdf": "#2563EB",         # 经典内核蓝
    "static_prio": "#D97706",   # 警示琥珀橙
    "neurosched_rt": "#DC2626", # 醒目冠军朱红（突出 Ours）
}
POLICY_HATCHES = {
    "fifo": "",
    "eevdf": "",
    "static_prio": "",
    "neurosched_rt": "",
}
POLICY_LINESTYLES = {
    "fifo": (0, (4, 2)),
    "eevdf": "-",
    "static_prio": "-.",
    "neurosched_rt": "-",
}
POLICY_MARKERS = {
    "fifo": "s",
    "eevdf": "o",
    "static_prio": "^",
    "neurosched_rt": "*",
}

# Tier 配色（甘特图专用，高对比不混色）
TIER_COLORS = {
    0: "#DC2626",  # Tier-0 RT_CRITICAL (朱红)
    1: "#0284C7",  # Tier-1 AI_DECODE (科技蓝)
    2: "#D97706",  # Tier-2 AI_PREFILL (琥珀橙)
    3: "#94A3B8",  # Tier-3 BEST_EFFORT (浅灰)
}
TIER_NAMES = {
    0: "Tier-0 RT_CRITICAL",
    1: "Tier-1 AI_DECODE",
    2: "Tier-2 AI_PREFILL",
    3: "Tier-3 BEST_EFFORT",
}

PROVENANCE_FOOTER = (
    "数据来源：高精度周期级多核调度仿真引擎（sim_core/cpp_engine/build/neurosched_sim.exe）本机实测输出（非 Linux 真机采样）"
)


def setup_academic_style() -> str:
    """配置顶会出版级排版样式并自动择优选择支持 Regular+Bold 双字重的中文字体。"""
    preferred_fonts = [
        "Microsoft YaHei",
        "SimHei",
        "DengXian",
        "PingFang SC",
        "Noto Sans SC",
    ]
    available = {f.name for f in fm.fontManager.ttflist}
    chosen_cn = next((f for f in preferred_fonts if f in available), "SimHei")

    plt.rcParams.update({
        "font.family": "sans-serif",
        "font.sans-serif": [chosen_cn, "DejaVu Sans", "Arial"],
        "axes.unicode_minus": False,
        "figure.dpi": 300,
        "savefig.dpi": 300,
        "figure.facecolor": "#FFFFFF",
        "axes.facecolor": "#FFFFFF",
        "axes.edgecolor": "#334155",
        "axes.linewidth": 0.9,
        "axes.grid": True,
        "grid.color": "#CBD5E1",
        "grid.linestyle": "--",
        "grid.linewidth": 0.6,
        "grid.alpha": 0.75,
        "axes.axisbelow": True,
        "axes.titlesize": 11.5,
        "axes.titleweight": "bold",
        "axes.labelsize": 10.0,
        "xtick.labelsize": 9.0,
        "ytick.labelsize": 9.0,
        "legend.fontsize": 8.8,
        "legend.frameon": True,
        "legend.facecolor": "#FFFFFF",
        "legend.edgecolor": "#CBD5E1",
        "legend.framealpha": 0.92,
    })
    return chosen_cn


def _add_footer(fig: plt.Figure, env: Dict[str, Any], extra: str = "") -> None:
    """统一添加底部实验口径与来源声明注脚。"""
    n_seeds = len(env.get("seeds", []))
    cpus = env.get("cpus", "?")
    llcs = env.get("llcs", "?")
    dur = env.get("duration_ms", 0)
    dur_str = "标准时长(2000ms)" if not dur else f"{dur} ms"
    spec = f"实验配置：{cpus} CPUs / {llcs} LLCs / {dur_str} × {n_seeds} 随机种子"
    if extra:
        spec = f"{spec} | {extra}"
    text = f"{PROVENANCE_FOOTER}    [{spec}]"
    fig.text(
        0.5, 0.008, text,
        ha="center", va="bottom",
        fontsize=7.8, color="#475569", style="italic",
    )


def _fmt_ms(v: float) -> str:
    """紧凑格式化毫秒数值，避免柱顶数字过宽重叠。"""
    if v >= 100:
        return f"{v:.0f}"
    if v >= 10:
        return f"{v:.1f}"
    if v >= 1:
        return f"{v:.2f}"
    return f"{v:.2f}"


# ==============================================================================
# CSV 鲁棒加载辅助函数
# ==============================================================================
def _find_col(df: pd.DataFrame, candidates: List[str]) -> Optional[str]:
    lower_map = {c.lower(): c for c in df.columns}
    for cand in candidates:
        if cand.lower() in lower_map:
            return lower_map[cand.lower()]
    return None


def load_tasks_df(csv_path: Path) -> Optional[pd.DataFrame]:
    """加载逐任务明细 CSV 并标准化列：tier(int), resp_ms(float), wait_ms(float)。"""
    if not csv_path.exists():
        return None
    df = pd.read_csv(csv_path)
    if df.empty:
        return None

    tier_col = _find_col(df, ["tier", "tier_id", "domain"])
    if tier_col is None:
        return None

    out = pd.DataFrame()
    # 兼容字符串 Tier 名或数字 0/1/2/3
    tier_series = df[tier_col]
    if tier_series.dtype == object:
        name_to_id = {
            "RT_CRITICAL": 0, "TIER_0": 0, "0": 0,
            "AI_DECODE": 1, "TIER_1": 1, "1": 1,
            "AI_PREFILL": 2, "TIER_2": 2, "2": 2,
            "BEST_EFFORT": 3, "TIER_3": 3, "3": 3,
        }
        out["tier"] = tier_series.astype(str).str.upper().map(name_to_id).fillna(3).astype(int)
    else:
        out["tier"] = tier_series.astype(int)

    # 提取响应时间并统一换算为 ms
    resp_ms_col = _find_col(df, ["response_ms", "resp_ms", "response_time_ms", "latency_ms", "turnaround_ms"])
    resp_us_col = _find_col(df, ["response_us", "resp_us", "response_time_us", "latency_us"])
    resp_ns_col = _find_col(df, ["response_ns", "resp_ns", "response_time_ns", "latency_ns", "turnaround_ns"])

    if resp_ms_col:
        out["resp_ms"] = pd.to_numeric(df[resp_ms_col], errors="coerce")
    elif resp_us_col:
        out["resp_ms"] = pd.to_numeric(df[resp_us_col], errors="coerce") / 1000.0
    elif resp_ns_col:
        out["resp_ms"] = pd.to_numeric(df[resp_ns_col], errors="coerce") / 1e6
    else:
        return None

    wait_ms_col = _find_col(df, ["wait_ms", "queue_ms", "wait_time_ms", "queue_delay_ms"])
    wait_us_col = _find_col(df, ["wait_us", "queue_us", "wait_time_us"])
    wait_ns_col = _find_col(df, ["wait_ns", "queue_ns", "wait_time_ns", "queue_delay_ns"])
    if wait_ms_col:
        out["wait_ms"] = pd.to_numeric(df[wait_ms_col], errors="coerce")
    elif wait_us_col:
        out["wait_ms"] = pd.to_numeric(df[wait_us_col], errors="coerce") / 1000.0
    elif wait_ns_col:
        out["wait_ms"] = pd.to_numeric(df[wait_ns_col], errors="coerce") / 1e6
    else:
        out["wait_ms"] = np.nan

    # 过滤未完成/无效样本
    comp_col = _find_col(df, ["completed", "is_completed", "finished"])
    if comp_col is not None:
        out = out[df[comp_col].astype(int) != 0]

    out = out.dropna(subset=["resp_ms"])
    return out


def load_trace_df(csv_path: Path) -> Optional[pd.DataFrame]:
    """
    加载调度甘特图轨迹 CSV 并标准化列：
      cpu (int), start_ms (float), end_ms (float), tier (int), pid (int),
      event (str), throttled (bool), pip_boosted (bool), bw_tokens (float)
    """
    if not csv_path.exists():
        return None
    df = pd.read_csv(csv_path)
    if df.empty:
        return None

    cpu_col = _find_col(df, ["cpu", "cpu_id", "core", "core_id"])
    tier_col = _find_col(df, ["tier", "tier_id", "domain"])
    start_ms_col = _find_col(df, ["start_ms", "start_time_ms", "ts_start_ms"])
    start_us_col = _find_col(df, ["start_us", "start_time_us", "ts_start_us"])
    start_ns_col = _find_col(df, ["start_ns", "start_time_ns", "ts_start_ns", "ts_ns", "time_ns"])

    end_ms_col = _find_col(df, ["end_ms", "end_time_ms", "ts_end_ms"])
    end_us_col = _find_col(df, ["end_us", "end_time_us", "ts_end_us"])
    end_ns_col = _find_col(df, ["end_ns", "end_time_ns", "ts_end_ns"])

    dur_ms_col = _find_col(df, ["duration_ms", "dur_ms"])
    dur_us_col = _find_col(df, ["duration_us", "dur_us"])
    dur_ns_col = _find_col(df, ["duration_ns", "dur_ns"])

    if cpu_col is None or tier_col is None:
        return None

    out = pd.DataFrame()
    out["cpu"] = pd.to_numeric(df[cpu_col], errors="coerce").fillna(0).astype(int)

    tier_series = df[tier_col]
    if tier_series.dtype == object:
        name_to_id = {
            "RT_CRITICAL": 0, "TIER_0": 0, "0": 0,
            "AI_DECODE": 1, "TIER_1": 1, "1": 1,
            "AI_PREFILL": 2, "TIER_2": 2, "2": 2,
            "BEST_EFFORT": 3, "TIER_3": 3, "3": 3,
        }
        out["tier"] = tier_series.astype(str).str.upper().map(name_to_id).fillna(3).astype(int)
    else:
        out["tier"] = pd.to_numeric(tier_series, errors="coerce").fillna(3).astype(int)

    if start_ms_col:
        out["start_ms"] = pd.to_numeric(df[start_ms_col], errors="coerce")
    elif start_us_col:
        out["start_ms"] = pd.to_numeric(df[start_us_col], errors="coerce") / 1000.0
    elif start_ns_col:
        out["start_ms"] = pd.to_numeric(df[start_ns_col], errors="coerce") / 1e6
    else:
        return None

    if end_ms_col:
        out["end_ms"] = pd.to_numeric(df[end_ms_col], errors="coerce")
    elif end_us_col:
        out["end_ms"] = pd.to_numeric(df[end_us_col], errors="coerce") / 1000.0
    elif end_ns_col:
        out["end_ms"] = pd.to_numeric(df[end_ns_col], errors="coerce") / 1e6
    elif dur_ms_col:
        out["end_ms"] = out["start_ms"] + pd.to_numeric(df[dur_ms_col], errors="coerce")
    elif dur_us_col:
        out["end_ms"] = out["start_ms"] + pd.to_numeric(df[dur_us_col], errors="coerce") / 1000.0
    elif dur_ns_col:
        out["end_ms"] = out["start_ms"] + pd.to_numeric(df[dur_ns_col], errors="coerce") / 1e6
    else:
        return None

    pid_col = _find_col(df, ["pid", "task_id", "tid"])
    out["pid"] = pd.to_numeric(df[pid_col], errors="coerce").fillna(0).astype(int) if pid_col else 0

    ev_col = _find_col(df, ["event", "event_type", "reason", "state", "note"])
    out["event"] = df[ev_col].astype(str) if ev_col else ""

    throt_col = _find_col(df, ["bw_state", "bw_throttled", "throttled", "is_throttled"])
    if throt_col:
        out["throttled"] = pd.to_numeric(df[throt_col], errors="coerce").fillna(0).astype(int) != 0
    else:
        out["throttled"] = out["event"].str.upper().str.contains("THROT", na=False)

    pip_col = _find_col(df, ["pip_boosted", "is_pip", "pip"])
    if pip_col:
        out["pip_boosted"] = pd.to_numeric(df[pip_col], errors="coerce").fillna(0).astype(int) != 0
    else:
        out["pip_boosted"] = out["event"].str.upper().str.contains("PIP", na=False)

    bw_col = _find_col(df, ["bw_tokens", "tokens", "bucket_tokens"])
    out["bw_tokens"] = pd.to_numeric(df[bw_col], errors="coerce") if bw_col else np.nan

    llc_col = _find_col(df, ["llc", "llc_id"])
    out["llc"] = pd.to_numeric(df[llc_col], errors="coerce").fillna(0).astype(int) if llc_col else 0

    apf_col = _find_col(df, ["active_prefill", "active_prefill_cnt"])
    out["active_prefill"] = pd.to_numeric(df[apf_col], errors="coerce").fillna(0).astype(int) if apf_col else 0

    out = out.dropna(subset=["start_ms", "end_ms"])
    out = out[out["end_ms"] > out["start_ms"]]
    return out


# ==============================================================================
# 图 1：4 大场景下 4 种调度器 P50/P95/P99/P99.9 尾延迟分组柱状对比
# ==============================================================================
def plot_fig1_tail_latency(summary: Dict[str, Any], out_path: Path) -> None:
    scenarios_cfg = [
        ("batch", "BEST_EFFORT", "场景 A：纯批处理负载 (batch)\n主指标：Tier-3 批处理响应延迟"),
        ("chat_stream", "AI_DECODE", "场景 B：高并发对话流 (chat_stream)\n主指标：Tier-1 AI_DECODE (TPOT)"),
        ("ai_rt_mixed", "RT_CRITICAL", "场景 C：AI + 实时控制混部 (ai_rt_mixed)\n主指标：Tier-0 RT_CRITICAL 响应延迟"),
        ("burst_spike", "AI_DECODE", "场景 D：极端突发流量尖峰 (burst_spike)\n主指标：Tier-1 AI_DECODE 突发尾延迟"),
    ]
    # 若 batch 场景中 BEST_EFFORT 任务数为 0，则回退到 AI_PREFILL 或任务数最多的域
    sc_data = summary["scenarios"]
    resolved_cfg = []
    for sc, default_tier, title in scenarios_cfg:
        if sc not in sc_data:
            continue
        neuro_tiers = sc_data[sc]["neurosched_rt"]["aggregated"]["tiers"]
        chosen_tier = default_tier
        if neuro_tiers[chosen_tier]["completed_tasks"]["mean"] <= 0:
            best_t = max(neuro_tiers.items(), key=lambda kv: kv[1]["completed_tasks"]["mean"])[0]
            chosen_tier = best_t
            title = title.replace(default_tier, best_t)
        resolved_cfg.append((sc, chosen_tier, title))

    fig, axes = plt.subplots(2, 2, figsize=(13.5, 8.8))
    axes_flat = axes.flatten()
    percentiles = [("resp_p50_ms", "P50"), ("resp_p95_ms", "P95"), ("resp_p99_ms", "P99"), ("resp_p999_ms", "P99.9")]
    x = np.arange(len(percentiles))
    width = 0.19

    for idx, (sc, tier_name, title) in enumerate(resolved_cfg):
        ax = axes_flat[idx]
        all_vals = []

        for p_i, pol in enumerate(POLICY_ORDER):
            td = sc_data[sc][pol]["aggregated"]["tiers"][tier_name]
            means = [max(td[k]["mean"], 1e-4) for k, _ in percentiles]
            stds = [td[k]["std"] for k, _ in percentiles]
            all_vals.extend(means)

            offset = (p_i - 1.5) * width
            bars = ax.bar(
                x + offset, means, width,
                yerr=stds, capsize=2.5, error_kw={"elinewidth": 0.9, "ecolor": "#334155"},
                label=POLICY_LABELS[pol],
                color=POLICY_COLORS[pol],
                edgecolor="#1E293B", linewidth=0.55, alpha=0.92,
            )

            # 仅在 P99 与 P99.9 柱顶（误差棒顶端之上）精简标注具体毫秒值，彻底防重叠
            for b_idx in (2, 3):
                bar = bars[b_idx]
                h = bar.get_height()
                err = stds[b_idx] if b_idx < len(stds) else 0.0
                top_y = h + err
                ax.annotate(
                    _fmt_ms(h),
                    xy=(bar.get_x() + bar.get_width() / 2.0, top_y),
                    xytext=(0, 3.5),
                    textcoords="offset points",
                    ha="center", va="bottom",
                    fontsize=7.2,
                    fontweight="bold" if pol == "neurosched_rt" else "normal",
                    color=POLICY_COLORS[pol] if pol == "neurosched_rt" else "#1E293B",
                )

        # 动态判定是否使用对数纵轴：若最大/最小比值 > 15，采用对数坐标展示更清晰
        max_v = max(all_vals) if all_vals else 1.0
        min_v = min(v for v in all_vals if v > 0) if any(v > 0 for v in all_vals) else 0.1
        if max_v / max(min_v, 1e-3) > 15.0:
            ax.set_yscale("log")
            ax.set_ylim(max(min_v * 0.5, 0.05), max_v * 3.2)
            ax.yaxis.set_major_formatter(FuncFormatter(lambda y, _: f"{y:g}"))
        else:
            ax.set_ylim(0, max_v * 1.28)

        # 右上角对比摘要徽章：NeuroSched-RT 相比 EEVDF 的 P99.9 降幅
        eevdf_p999 = sc_data[sc]["eevdf"]["aggregated"]["tiers"][tier_name]["resp_p999_ms"]["mean"]
        neuro_p999 = sc_data[sc]["neurosched_rt"]["aggregated"]["tiers"][tier_name]["resp_p999_ms"]["mean"]
        if eevdf_p999 > 0:
            delta_pct = (eevdf_p999 - neuro_p999) / eevdf_p999 * 100.0
            badge = (
                f"vs EEVDF P99.9: -{delta_pct:.1f}%"
                if delta_pct >= 0 else f"vs EEVDF P99.9: +{abs(delta_pct):.1f}%"
            )
            badge_bg = "#FEF2F2" if delta_pct >= 0 else "#F8FAFC"
            badge_ec = "#DC2626" if delta_pct >= 0 else "#64748B"
            ax.text(
                0.03, 0.94, badge,
                transform=ax.transAxes, ha="left", va="top",
                fontsize=8.3, fontweight="bold", color=badge_ec,
                bbox=dict(boxstyle="round,pad=0.3", facecolor=badge_bg, edgecolor=badge_ec, lw=0.8),
            )

        ax.set_title(title, pad=8)
        ax.set_xticks(x)
        ax.set_xticklabels([lbl for _, lbl in percentiles])
        ax.set_ylabel("响应延迟 Response Latency (ms)")
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)

    handles, labels = axes_flat[0].get_legend_handles_labels()
    fig.legend(
        handles, labels,
        loc="upper center", bbox_to_anchor=(0.5, 0.955),
        ncol=4, frameon=True, fontsize=9.2,
    )
    fig.suptitle(
        "图 1：四大工业级混部场景下不同调度器的尾延迟对比（P50 / P95 / P99 / P99.9）",
        fontsize=13.5, fontweight="bold", y=0.99,
    )
    _add_footer(fig, summary["environment"], extra="柱高为多随机种子均值，误差棒为 ±1 标准差")
    fig.tight_layout(rect=[0.0, 0.03, 1.0, 0.915])
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=300)
    plt.close(fig)


# ==============================================================================
# 图 2：核心混部与突发场景下 RT_CRITICAL 与 AI_DECODE 响应延迟 CDF + 尾部局部放大
# ==============================================================================
def plot_fig2_cdf(summary: Dict[str, Any], results_dir: Path, out_path: Path) -> None:
    rep_seed = summary["environment"]["representative_seed"]
    tasks_dir = results_dir / "tasks"

    panels = [
        ("ai_rt_mixed", 0, "RT_CRITICAL", "ai_rt_mixed — Tier-0 RT_CRITICAL 延迟 CDF"),
        ("ai_rt_mixed", 1, "AI_DECODE", "ai_rt_mixed — Tier-1 AI_DECODE (TPOT) 延迟 CDF"),
        ("burst_spike", 0, "RT_CRITICAL", "burst_spike — Tier-0 RT_CRITICAL 突发延迟 CDF"),
        ("burst_spike", 1, "AI_DECODE", "burst_spike — Tier-1 AI_DECODE 突发延迟 CDF"),
    ]

    fig, axes = plt.subplots(2, 2, figsize=(13.5, 9.0))
    axes_flat = axes.flatten()

    for idx, (sc, tier_id, tier_name, title) in enumerate(panels):
        ax = axes_flat[idx]
        curves: Dict[str, Tuple[np.ndarray, np.ndarray]] = {}
        n_samples_neuro = 0

        for pol in POLICY_ORDER:
            csv_path = tasks_dir / f"tasks_{sc}_{pol}_seed{rep_seed}.csv"
            df = load_tasks_df(csv_path)
            if df is None:
                continue
            vals = df.loc[df["tier"] == tier_id, "resp_ms"].to_numpy(dtype=float)
            vals = np.sort(vals[np.isfinite(vals)])
            if len(vals) == 0:
                continue
            if pol == "neurosched_rt":
                n_samples_neuro = len(vals)
            cdf = np.arange(1, len(vals) + 1) / float(len(vals))
            curves[pol] = (vals, cdf)

            lw = 2.4 if pol == "neurosched_rt" else 1.65
            zord = 5 if pol == "neurosched_rt" else 3
            ax.plot(
                vals, cdf * 100.0,
                label=POLICY_LABELS[pol],
                color=POLICY_COLORS[pol],
                linestyle=POLICY_LINESTYLES[pol],
                linewidth=lw, zorder=zord,
            )

        # 99% 与 99.9% 水平虚线参考线
        ax.axhline(99.0, color="#64748B", linestyle=":", linewidth=1.0, zorder=1)
        ax.axhline(99.9, color="#991B1B", linestyle="--", linewidth=0.95, zorder=1)

        if curves:
            all_p995 = [np.percentile(v, 99.8) for v, _ in curves.values()]
            xmax = max(all_p995) * 1.06
            xmin = min(v[0] for v, _ in curves.values()) * 0.9
            ax.set_xlim(max(0.0, xmin), max(xmax, 1.0))

            ax.text(
                ax.get_xlim()[1] * 0.99, 97.6, "P99 (99.0%)",
                ha="right", va="top", fontsize=7.6, color="#475569",
            )
            ax.text(
                ax.get_xlim()[1] * 0.99, 99.9, "P99.9",
                ha="right", va="bottom", fontsize=7.6, color="#991B1B", fontweight="bold",
            )

            # 右下角局部放大插图：聚焦尾部 [90%, 100%] CDF 区分度
            axins = inset_axes(ax, width="45%", height="42%", loc="lower right", borderpad=1.6)
            for pol, (vals, cdf) in curves.items():
                lw = 2.0 if pol == "neurosched_rt" else 1.3
                axins.plot(
                    vals, cdf * 100.0,
                    color=POLICY_COLORS[pol],
                    linestyle=POLICY_LINESTYLES[pol],
                    linewidth=lw,
                )
            axins.axhline(99.0, color="#64748B", linestyle=":", linewidth=0.8)
            axins.axhline(99.9, color="#991B1B", linestyle="--", linewidth=0.8)
            axins.set_ylim(90.0, 100.2)
            # 局部放大 X 轴覆盖全部曲线尾部
            p90_min = min(np.percentile(v, 88.0) for v, _ in curves.values())
            p999_max = max(np.percentile(v, 99.9) for v, _ in curves.values()) * 1.05
            axins.set_xlim(max(0.0, p90_min * 0.9), max(p999_max, p90_min + 0.5))
            axins.set_title("尾部放大 (90%–100%)", fontsize=7.6, pad=2, color="#1E293B")
            axins.tick_params(labelsize=7.0)
            axins.grid(True, alpha=0.5, linestyle="--")

        ax.set_ylim(0, 102.5)
        ax.set_title(f"{title}  (N={n_samples_neuro})", pad=8)
        ax.set_xlabel("端到端响应延迟 Response Latency (ms)")
        ax.set_ylabel("累积分布百分比 CDF (%)")
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)

    handles, labels = axes_flat[0].get_legend_handles_labels()
    fig.legend(
        handles, labels,
        loc="upper center", bbox_to_anchor=(0.5, 0.955),
        ncol=4, frameon=True, fontsize=9.2,
    )
    fig.suptitle(
        "图 2：核心混部与极端突发场景下 RT_CRITICAL 与 AI_DECODE 响应延迟累积分布（CDF）",
        fontsize=13.5, fontweight="bold", y=0.99,
    )
    _add_footer(fig, summary["environment"], extra=f"单次全量任务明细分布（Seed={rep_seed}），右下角为尾部 90%–100% 局部放大")
    fig.subplots_adjust(left=0.06, right=0.98, top=0.885, bottom=0.085, wspace=0.16, hspace=0.28)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=300)
    plt.close(fig)


# ==============================================================================
# 图 3：真实轨迹渲染的多核调度甘特图（EEVDF vs NeuroSched-RT）
# ==============================================================================
def _select_best_gantt_window(
    df_eevdf: pd.DataFrame, df_neuro: pd.DataFrame, win_ms: float = 25.0
) -> Tuple[float, float]:
    """在真实轨迹中自动寻找 RT + Decode + Prefill 混部抢占与节流事件最丰富的窗口。"""
    t_min = max(df_eevdf["start_ms"].min(), df_neuro["start_ms"].min())
    t_max = min(df_eevdf["end_ms"].max(), df_neuro["end_ms"].max())
    if t_max - t_min <= win_ms:
        return t_min, t_max

    # 在前 60% 稳态区按 2ms 步长滑窗评分
    search_start = t_min + min(50.0, (t_max - t_min) * 0.15)
    search_end = max(search_start + win_ms, t_max - win_ms)
    best_t0 = search_start
    best_score = -1.0

    step = max(2.0, win_ms / 10.0)
    t = search_start
    while t + win_ms <= search_end:
        sub_n = df_neuro[(df_neuro["end_ms"] > t) & (df_neuro["start_ms"] < t + win_ms)]
        sub_e = df_eevdf[(df_eevdf["end_ms"] > t) & (df_eevdf["start_ms"] < t + win_ms)]
        if not sub_n.empty and not sub_e.empty:
            n_rt = (sub_n["tier"] == 0).sum()
            n_dec = (sub_n["tier"] == 1).sum()
            n_pf = (sub_n["tier"] == 2).sum()
            n_throt = sub_n["throttled"].sum()
            n_pip = sub_n["pip_boosted"].sum()
            # 偏好 4 类任务均有出现且有节流/PIP 事件的窗口
            diversity = int(n_rt > 0) + int(n_dec > 0) + int(n_pf > 0)
            score = diversity * 50.0 + min(n_rt, 12) * 3.0 + min(n_dec, 15) * 2.0 + n_throt * 5.0 + n_pip * 8.0
            if score > best_score:
                best_score = score
                best_t0 = t
        t += step

    return best_t0, best_t0 + win_ms


def plot_fig3_gantt(summary: Dict[str, Any], results_dir: Path, out_path: Path) -> None:
    rep_seed = summary["environment"]["representative_seed"]
    traces_dir = results_dir / "traces"
    eevdf_path = traces_dir / f"trace_ai_rt_mixed_eevdf_seed{rep_seed}.csv"
    neuro_path = traces_dir / f"trace_ai_rt_mixed_neurosched_rt_seed{rep_seed}.csv"

    df_eevdf = load_trace_df(eevdf_path)
    df_neuro = load_trace_df(neuro_path)

    if df_eevdf is None or df_neuro is None:
        print(f"[WARN] 未找到有效甘特图轨迹 CSV（{eevdf_path} / {neuro_path}），跳过图 3。")
        return

    # 仅使用实际 CPU 执行片段（RUN/PREEMPT）绘制甘特块，保留全部事件绘制带宽令牌曲线
    run_mask_e = df_eevdf["event"].str.upper().isin(["RUN", "PREEMPT", ""])
    run_mask_n = df_neuro["event"].str.upper().isin(["RUN", "PREEMPT", ""])
    df_e_run = df_eevdf[run_mask_e].copy() if run_mask_e.any() else df_eevdf.copy()
    df_n_run = df_neuro[run_mask_n].copy() if run_mask_n.any() else df_neuro.copy()

    t0, t1 = _select_best_gantt_window(df_e_run, df_n_run, win_ms=30.0)
    cpus = sorted(set(df_e_run["cpu"].unique()).union(set(df_n_run["cpu"].unique())))

    has_bw = df_neuro["bw_tokens"].notna().any()
    if has_bw:
        fig, (ax_top, ax_mid, ax_bw) = plt.subplots(
            3, 1, figsize=(13.8, 9.6), sharex=True,
            gridspec_kw={"height_ratios": [1.25, 1.25, 0.85]},
        )
    else:
        fig, (ax_top, ax_mid) = plt.subplots(2, 1, figsize=(13.8, 8.2), sharex=True)
        ax_bw = None

    panels = [
        (ax_top, df_e_run, "A. 基线调度器：Linux EEVDF（共享带宽无节流，Prefill 长片并发拥塞导致 RT/Decode 尾延迟膨胀）"),
        (ax_mid, df_n_run, "B. 本文框架：NeuroSched-RT（Tier-0 本地直通抢占 + 带宽令牌桶抑制 Prefill 并发 + PIP 消除反转）"),
    ]

    for ax, df, subtitle in panels:
        sub = df[(df["end_ms"] > t0) & (df["start_ms"] < t1)].copy()
        sub["s"] = sub["start_ms"].clip(lower=t0) - t0
        sub["d"] = sub["end_ms"].clip(upper=t1) - sub["start_ms"].clip(lower=t0)

        for _, row in sub.iterrows():
            tier = int(row["tier"])
            cpu = int(row["cpu"])
            color = TIER_COLORS.get(tier, "#94A3B8")
            is_throt = bool(row["throttled"]) and (tier == 2)
            is_pip = bool(row["pip_boosted"])

            hatch = "///" if is_throt else ("..." if is_pip else "")
            ec = "#111827" if (is_pip or tier == 0 or is_throt) else "#FFFFFF"
            lw = 0.85 if (is_pip or tier == 0) else 0.38

            ax.broken_barh(
                [(row["s"], row["d"])],
                (cpu - 0.36, 0.72),
                facecolors=color,
                edgecolors=ec,
                linewidth=lw,
                hatch=hatch,
                alpha=0.92,
            )

        n_rt_seg = int((sub["tier"] == 0).sum())
        n_dec_seg = int((sub["tier"] == 1).sum())
        n_pf_seg = int((sub["tier"] == 2).sum())
        n_throt_seg = int(((sub["tier"] == 2) & sub["throttled"]).sum())
        stat_str = f"窗内片段：RT={n_rt_seg} | Decode={n_dec_seg} | Prefill={n_pf_seg} (节流={n_throt_seg})"
        ax.text(
            0.995, 1.02, stat_str,
            transform=ax.transAxes, ha="right", va="bottom",
            fontsize=8.0, color="#334155",
        )

        ax.set_yticks(cpus)
        ax.set_yticklabels([f"CPU {c}" for c in cpus])
        ax.set_ylim(-0.6, max(cpus) + 0.6)
        ax.set_ylabel("逻辑处理器核")
        ax.set_title(subtitle, loc="left", fontsize=10.3, fontweight="bold", pad=11)
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)

    # 下部第三面板：自动选择窗内带宽令牌波动最剧烈（或节流最活跃）的 LLC 域绘制同步曲线
    if ax_bw is not None:
        bw_win = df_neuro[
            (df_neuro["end_ms"] >= t0)
            & (df_neuro["start_ms"] <= t1)
            & df_neuro["bw_tokens"].notna()
        ]
        target_llc = 0
        if not bw_win.empty:
            best_score = -1.0
            for lid, grp in bw_win.groupby("llc"):
                n_th = int(grp["throttled"].sum())
                min_tok = float(grp["bw_tokens"].min())
                score = n_th * 1000.0 + (65536.0 - min_tok) / 100.0
                if score > best_score:
                    best_score = score
                    target_llc = int(lid)
        bw_sub = bw_win[bw_win["llc"] == target_llc].sort_values("end_ms")
        if not bw_sub.empty:
            ts = (bw_sub["end_ms"].clip(lower=t0, upper=t1) - t0).to_numpy()
            toks = bw_sub["bw_tokens"].to_numpy() / 1024.0  # 换算为 K tokens (等价 MB)
            apf = bw_sub["active_prefill"].to_numpy()

            ax_bw.step(ts, toks, where="post", color="#0F766E", linewidth=1.8, label=f"LLC-{target_llc} 剩余带宽令牌 (K tokens)")
            ax_bw.fill_between(ts, 0, toks, step="post", color="#CCFBF1", alpha=0.45)

            # 节流迟滞水位线：8,192 (8K) 与 24,576 (24K)
            ax_bw.axhline(8.0, color="#DC2626", linestyle="--", linewidth=1.1, label="节流下水位 (8K tokens)")
            ax_bw.axhline(24.0, color="#2563EB", linestyle=":", linewidth=1.1, label="解除上水位 (24K tokens)")
            ax_bw.axhspan(0, 8.0, color="#FEE2E2", alpha=0.32)

            ax_bw.set_ylim(0, 68.0)
            ax_bw.set_ylabel("令牌水位 (K tokens)")
            ax_bw.set_title(
                f"C. NeuroSched-RT 同步遥测：LLC-{target_llc} 显存/Cache 带宽令牌桶水位与迟滞节流响应",
                loc="left", fontsize=10.3, fontweight="bold", pad=8,
            )
            ax_bw.spines["top"].set_visible(False)

            ax_bw2 = ax_bw.twinx()
            ax_bw2.step(ts, apf, where="post", color="#D97706", linewidth=1.2, linestyle="-.", alpha=0.85, label=f"LLC-{target_llc} 并发 Prefill 核数")
            ax_bw2.set_ylim(0, max(int(apf.max()) + 1, 4))
            ax_bw2.set_ylabel("并发 Prefill 核数", color="#B45309")
            ax_bw2.tick_params(axis="y", colors="#B45309")
            ax_bw2.spines["top"].set_visible(False)

            h1, l1 = ax_bw.get_legend_handles_labels()
            h2, l2 = ax_bw2.get_legend_handles_labels()
            ax_bw.legend(h1 + h2, l1 + l2, loc="upper right", ncol=2, fontsize=7.6)

        ax_bw.set_xlim(0, t1 - t0)
        ax_bw.set_xlabel(f"相对窗口时间 Relative Window Time (ms)  [原始仿真绝对时间窗：{t0:.1f} ms – {t1:.1f} ms]")
    else:
        ax_mid.set_xlim(0, t1 - t0)
        ax_mid.set_xlabel(f"相对窗口时间 Relative Window Time (ms)  [原始仿真绝对时间窗：{t0:.1f} ms – {t1:.1f} ms]")

    legend_patches = [
        mpatches.Patch(facecolor=TIER_COLORS[0], edgecolor="#111827", label="Tier-0 RT_CRITICAL (实时控制)"),
        mpatches.Patch(facecolor=TIER_COLORS[1], edgecolor="#FFFFFF", label="Tier-1 AI_DECODE (逐 Token 生成)"),
        mpatches.Patch(facecolor=TIER_COLORS[2], edgecolor="#FFFFFF", label="Tier-2 AI_PREFILL (正常态)"),
        mpatches.Patch(facecolor=TIER_COLORS[2], edgecolor="#111827", hatch="///", label="Tier-2 AI_PREFILL (带宽节流态)"),
        mpatches.Patch(facecolor=TIER_COLORS[3], edgecolor="#FFFFFF", label="Tier-3 BEST_EFFORT (离线后台)"),
    ]
    fig.legend(
        handles=legend_patches,
        loc="upper center", bbox_to_anchor=(0.5, 0.948),
        ncol=5, frameon=True, fontsize=8.3,
    )
    fig.suptitle(
        "图 3：真实仿真轨迹多核调度甘特图与带宽令牌桶联动对照（ai_rt_mixed：EEVDF vs NeuroSched-RT）",
        fontsize=13.2, fontweight="bold", y=0.988,
    )
    _add_footer(fig, summary["environment"], extra=f"轨迹窗口长度 {t1 - t0:.1f} ms（Seed={rep_seed}），完全基于真实调度事件流渲染")
    fig.tight_layout(rect=[0.0, 0.03, 1.0, 0.905])
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=300)
    plt.close(fig)


# ==============================================================================
# 图 4：系统化消融实验对比图（Ablation Study）
# ==============================================================================
def plot_fig4_ablation(summary: Dict[str, Any], out_path: Path) -> None:
    ablation = summary["ablation"]
    target_order = [
        ("full", "完整 NeuroSched-RT\n(0x7F 全开)"),
        ("no_pip", "关闭 PIP 继承\n(w/o PIP, 0x7D)"),
        ("no_bw_tb", "关闭带宽令牌桶\n(w/o BW-TB, 0x7B)"),
        ("no_aps", "关闭 QNX APS\n(w/o APS, 0x7E)"),
        ("no_aging", "关闭防饥饿老化\n(w/o Aging, 0x6F)"),
        ("no_anti_pp_smt", "关闭防乒乓&SMT\n(w/o PP+SMT, 0x57)"),
        ("no_cpuperf", "关闭定向拉频\n(w/o CPUPerf, 0x3F)"),
    ]

    scenarios_panel = [
        ("ai_rt_mixed", "核心混部场景 (ai_rt_mixed)：各核心模块消融对尾延迟与 SLA 的定量影响"),
        ("burst_spike", "极端突发场景 (burst_spike)：各核心模块消融对尾延迟与 SLA 的定量影响"),
    ]

    fig, axes = plt.subplots(1, 2, figsize=(14.4, 7.6), sharey=True)
    y = np.arange(len(target_order))
    bar_h = 0.25

    for idx, (sc, title) in enumerate(scenarios_panel):
        ax = axes[idx]
        if sc not in ablation:
            continue
        cfg_map = ablation[sc]
        base = cfg_map["full"]["aggregated"]
        base_rt999 = max(base["tiers"]["RT_CRITICAL"]["resp_p999_ms"]["mean"], 1e-6)
        base_dec99 = max(base["tiers"]["AI_DECODE"]["resp_p99_ms"]["mean"], 1e-6)
        base_dec999 = max(base["tiers"]["AI_DECODE"]["resp_p999_ms"]["mean"], 1e-6)

        rt999_vals, dec99_vals, dec999_vals, sla_vals = [], [], [], []
        for aid, _ in target_order:
            agg = cfg_map[aid]["aggregated"]
            rt999_vals.append(agg["tiers"]["RT_CRITICAL"]["resp_p999_ms"]["mean"])
            dec99_vals.append(agg["tiers"]["AI_DECODE"]["resp_p99_ms"]["mean"])
            dec999_vals.append(agg["tiers"]["AI_DECODE"]["resp_p999_ms"]["mean"])
            sla_vals.append(agg["global"]["overall_sla_violation_pct"]["mean"])

        b1 = ax.barh(y - bar_h, rt999_vals, bar_h, label="RT_CRITICAL P99.9 (ms)", color="#DC2626", edgecolor="#1E293B", lw=0.5)
        b2 = ax.barh(y, dec99_vals, bar_h, label="AI_DECODE P99 (ms)", color="#0284C7", edgecolor="#1E293B", lw=0.5)
        b3 = ax.barh(y + bar_h, dec999_vals, bar_h, label="AI_DECODE P99.9 (ms)", color="#D97706", edgecolor="#1E293B", lw=0.5)

        xmax = max(max(rt999_vals), max(dec99_vals), max(dec999_vals), 1.0)
        ax.set_xlim(0, xmax * 1.42)

        for i in range(len(target_order)):
            # 在最突出条右侧清晰标注数值与相对 full 的变化率 + SLA 违约率
            for bar, val, base_v in (
                (b1[i], rt999_vals[i], base_rt999),
                (b2[i], dec99_vals[i], base_dec99),
                (b3[i], dec999_vals[i], base_dec999),
            ):
                ratio = (val - base_v) / base_v * 100.0
                if i == 0:
                    txt = f"{val:.2f} ms"
                else:
                    r_round = int(round(ratio))
                    sign = "+" if r_round > 0 else ""
                    txt = f"{val:.2f} ({sign}{r_round}%)"
                ax.text(
                    val + xmax * 0.015,
                    bar.get_y() + bar.get_height() / 2.0,
                    txt,
                    va="center", ha="left", fontsize=7.3,
                    fontweight="bold" if (i > 0 and ratio > 15.0) else "normal",
                    color="#991B1B" if (i > 0 and ratio > 25.0) else "#1E293B",
                )

            # 右边缘附 SLA 违约率小徽章
            ax.text(
                xmax * 1.40, y[i],
                f"SLA违约\n{sla_vals[i]:.2f}%",
                va="center", ha="right", fontsize=7.1,
                color="#475569",
                bbox=dict(boxstyle="round,pad=0.22", facecolor="#F8FAFC", edgecolor="#CBD5E1", lw=0.6),
            )

        if idx == 0:
            ax.invert_yaxis()
        ax.set_yticks(y)
        ax.set_yticklabels([lbl for _, lbl in target_order])
        ax.set_xlabel("响应尾延迟 Response Tail Latency (ms)")
        ax.set_title(title, fontsize=10.2, fontweight="bold", pad=10)
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)

    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(
        handles, labels,
        loc="upper center", bbox_to_anchor=(0.5, 0.945),
        ncol=3, frameon=True, fontsize=9.2,
    )
    fig.suptitle(
        "图 4：NeuroSched-RT 系统化消融实验（Ablation Study）——各核心机制对 P99/P99.9 与 SLA 的定量贡献",
        fontsize=13.0, fontweight="bold", y=0.988,
    )
    _add_footer(fig, summary["environment"], extra="括号内为相对完整 NeuroSched-RT (0x7F) 的尾延迟退化百分比")
    fig.tight_layout(rect=[0.0, 0.03, 1.0, 0.895])
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=300)
    plt.close(fig)


# ==============================================================================
# 图 5：系统吞吐量 vs SLA 违约率 Pareto 权衡 & 调度开销（Overhead ns/op）
# ==============================================================================
def plot_fig5_pareto_overhead(summary: Dict[str, Any], out_path: Path) -> None:
    sc_data = summary["scenarios"]
    fig, (ax_left, ax_right) = plt.subplots(1, 2, figsize=(14.2, 6.4), gridspec_kw={"width_ratios": [1.12, 1.0]})

    # --- 左图：SLA 合规有效吞吐 (Goodput) vs 综合 SLA 违约率 Pareto 权衡 ---
    # Goodput = throughput_tasks_per_sec * (1 - overall_sla_violation_rate)
    focus_scenarios = [
        ("ai_rt_mixed", "混部", 1.0),
        ("burst_spike", "突发", 0.88),
    ]
    all_gp, all_sla = [], []

    # 针对每个点的精细标签偏移表（彻底消除任何标签重叠）
    label_offsets = {
        ("burst_spike", "eevdf"): (12, -2),
        ("burst_spike", "static_prio"): (-12, 12),
        ("burst_spike", "fifo"): (-16, -12),
        ("burst_spike", "neurosched_rt"): (16, 18),
        ("ai_rt_mixed", "eevdf"): (14, 24),
        ("ai_rt_mixed", "static_prio"): (-62, 14),
        ("ai_rt_mixed", "fifo"): (-68, -6),
        ("ai_rt_mixed", "neurosched_rt"): (-16, -24),
    }

    for sc, sc_tag, alpha_val in focus_scenarios:
        if sc not in sc_data:
            continue
        pts = []
        for pol in POLICY_ORDER:
            g = sc_data[sc][pol]["aggregated"]["global"]
            tps = g["throughput_tasks_per_sec"]["mean"]
            sla_pct = g["overall_sla_violation_pct"]["mean"]
            goodput = tps * (1.0 - sla_pct / 100.0)
            pts.append((goodput, sla_pct, pol))
            all_gp.append(goodput)
            all_sla.append(sla_pct)

            size = 260 if pol == "neurosched_rt" else 130
            ax_left.scatter(
                goodput, sla_pct,
                s=size,
                color=POLICY_COLORS[pol],
                marker=POLICY_MARKERS[pol],
                alpha=alpha_val,
                edgecolors="#0F172A",
                linewidths=1.2 if pol == "neurosched_rt" else 0.9,
                zorder=6 if pol == "neurosched_rt" else 4,
            )

            dx, dy = label_offsets.get((sc, pol), (8, 6))
            ha = "left" if dx >= 0 else "right"
            ax_left.annotate(
                f"{POLICY_SHORT[pol]} ({sc_tag})\n{goodput:.0f}/s, 违约{sla_pct:.1f}%",
                xy=(goodput, sla_pct),
                xytext=(dx, dy),
                textcoords="offset points",
                fontsize=7.3,
                ha=ha, va="center",
                fontweight="bold" if pol == "neurosched_rt" else "normal",
                color=POLICY_COLORS[pol] if pol == "neurosched_rt" else "#1E293B",
                arrowprops=dict(arrowstyle="-", color="#94A3B8", lw=0.6) if abs(dx) > 25 or abs(dy) > 15 else None,
            )

        # 用虚线连接同场景轨迹（按 Goodput 排序），直观呈现 Pareto 前沿走势
        pts_sorted = sorted(pts, key=lambda item: item[0])
        ax_left.plot(
            [p[0] for p in pts_sorted],
            [p[1] for p in pts_sorted],
            linestyle=":" if sc == "ai_rt_mixed" else "--",
            color="#64748B", linewidth=1.0, alpha=0.6, zorder=2,
        )

    if all_gp and all_sla:
        gp_min, gp_max = min(all_gp), max(all_gp)
        gp_span = max(gp_max - gp_min, 100.0)
        ax_left.set_xlim(gp_min - gp_span * 0.14, gp_max + gp_span * 0.12)
        ax_left.set_ylim(-4.5, max(all_sla) * 1.16)

        # 使用 axes 相对坐标放 Pareto 方向说明（指向右下角空白且绝不穿过任何数据点文字）
        ax_left.annotate(
            "Pareto 支配方向\n(更高合规有效吞吐 + 更低违约率)",
            xy=(0.86, 0.25),
            xytext=(0.48, 0.72),
            xycoords="axes fraction",
            textcoords="axes fraction",
            arrowprops=dict(arrowstyle="->", color="#059669", lw=1.8, connectionstyle="arc3,rad=-0.15"),
            fontsize=8.3, fontweight="bold", color="#047857",
            bbox=dict(boxstyle="round,pad=0.35", facecolor="#ECFDF5", edgecolor="#10B981", lw=0.9),
            zorder=7,
        )

    ax_left.set_title("A. SLA 合规有效吞吐 (Goodput) vs 违约率 Pareto 权衡", fontsize=10.8, fontweight="bold", pad=10)
    ax_left.set_xlabel("SLA 合规有效吞吐量 Goodput = 吞吐 × (1 - 违约率) (tasks/s)")
    ax_left.set_ylabel("综合 SLA 违约率 Overall SLA Violation (%)")
    ax_left.spines["top"].set_visible(False)
    ax_left.spines["right"].set_visible(False)

    # --- 右图：4 场景下各调度器单次调度决策开销（对数纵轴清晰展现均值、P99 与 2000ns 上界） ---
    sc_names = [s for s in ["batch", "chat_stream", "ai_rt_mixed", "burst_spike"] if s in sc_data]
    x = np.arange(len(sc_names))
    width = 0.19

    for p_i, pol in enumerate(POLICY_ORDER):
        avg_vals = [max(sc_data[s][pol]["aggregated"]["global"]["sched_overhead_avg_ns"]["mean"], 1.0) for s in sc_names]
        p99_vals = [max(sc_data[s][pol]["aggregated"]["global"]["sched_overhead_p99_ns"]["mean"], 1.0) for s in sc_names]

        offset = (p_i - 1.5) * width
        bars = ax_right.bar(
            x + offset, avg_vals, width,
            label=POLICY_LABELS[pol],
            color=POLICY_COLORS[pol],
            edgecolor="#1E293B", linewidth=0.55, alpha=0.92,
        )
        ax_right.scatter(
            x + offset, p99_vals,
            marker="D", s=26, color="#0F172A", edgecolors="#FFFFFF", linewidths=0.4, zorder=6,
            label="单次决策 P99 开销" if p_i == 0 else None,
        )
        # 在柱子内部或上方标注均值，避免撞上 P99 菱形
        for bar, v in zip(bars, avg_vals):
            ax_right.annotate(
                f"{v:.0f}",
                xy=(bar.get_x() + bar.get_width() / 2.0, v),
                xytext=(0, -10),
                textcoords="offset points",
                ha="center", va="top", fontsize=6.7,
                color="#FFFFFF", fontweight="bold",
            )

    ax_right.set_yscale("log")
    ax_right.set_ylim(25.0, 3600.0)
    ax_right.set_yticks([50, 100, 200, 500, 1000, 2000])
    ax_right.yaxis.set_major_formatter(FuncFormatter(lambda y, _: f"{int(y)}"))

    ax_right.axhline(2000.0, color="#DC2626", linestyle="--", linewidth=1.3, zorder=3)
    ax_right.text(
        len(sc_names) - 0.50, 2150.0,
        "RFC 定理 3 热路径开销上界 (2,000 ns / 2 µs)",
        ha="right", va="bottom", fontsize=8.0, fontweight="bold", color="#B91C1C",
        bbox=dict(boxstyle="round,pad=0.2", facecolor="#FEF2F2", edgecolor="#FCA5A5", lw=0.7),
    )

    ax_right.set_xticks(x)
    ax_right.set_xticklabels(sc_names)
    ax_right.set_title("B. 调度热路径决策开销（柱=均值，菱形=P99，对数标尺）", fontsize=10.8, fontweight="bold", pad=10)
    ax_right.set_xlabel("工业级基准测试场景")
    ax_right.set_ylabel("调度决策耗时 Overhead (ns / op)")
    ax_right.spines["top"].set_visible(False)
    ax_right.spines["right"].set_visible(False)

    handles, labels = ax_right.get_legend_handles_labels()
    fig.legend(
        handles, labels,
        loc="upper center", bbox_to_anchor=(0.5, 0.942),
        ncol=5, frameon=True, fontsize=8.6,
    )
    fig.suptitle(
        "图 5：SLA 合规有效吞吐 vs 违约率 Pareto 权衡与调度决策微架构开销分析",
        fontsize=13.4, fontweight="bold", y=0.986,
    )
    _add_footer(fig, summary["environment"], extra="调度开销由仿真器高精度计时实测单次调度回调耗时（ns/op）")
    fig.subplots_adjust(left=0.06, right=0.98, top=0.84, bottom=0.125, wspace=0.20)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=300)
    plt.close(fig)


# ==============================================================================
# 图 6：跨核迁移率（防乒乓）与低优任务最大等待上界（零饥饿护栏）实测对比
# ==============================================================================
def plot_fig6_migration_starvation(summary: Dict[str, Any], out_path: Path) -> None:
    sc_data = summary["scenarios"]
    guard_data = summary.get("guardrails", {})

    # 合并主场景与红队对抗场景（若存在）
    mig_scenarios = []
    for sc, lbl in [
        ("ai_rt_mixed", "ai_rt_mixed\n(标准混部)"),
        ("burst_spike", "burst_spike\n(极端突发)"),
        ("adversarial_pingpong", "adversarial_pingpong\n(红队乒乓风暴)"),
    ]:
        src = sc_data if sc in sc_data else guard_data
        if sc in src:
            mig_scenarios.append((sc, lbl, src[sc]))

    starve_scenarios = []
    for sc, lbl in [
        ("ai_rt_mixed", "ai_rt_mixed\n(标准混部)"),
        ("burst_spike", "burst_spike\n(极端突发)"),
        ("adversarial_starvation", "adversarial_starvation\n(红队饥饿毒杀)"),
    ]:
        src = sc_data if sc in sc_data else guard_data
        if sc in src:
            starve_scenarios.append((sc, lbl, src[sc]))

    fig, (ax_l, ax_r) = plt.subplots(1, 2, figsize=(13.8, 6.2))
    width = 0.19

    # --- 左图：跨核迁移率 (%) ---
    x_l = np.arange(len(mig_scenarios))
    max_mig = 0.0
    for p_i, pol in enumerate(POLICY_ORDER):
        vals, errs = [], []
        for _, _, pol_map in mig_scenarios:
            mr = pol_map[pol]["aggregated"]["global"]["migration_rate"]
            vals.append(mr["mean"] * 100.0)
            errs.append(mr["std"] * 100.0)
        max_mig = max(max_mig, max(vals, default=0.0))
        offset = (p_i - 1.5) * width
        bars = ax_l.bar(
            x_l + offset, vals, width,
            yerr=errs, capsize=2.5, error_kw={"elinewidth": 0.9, "ecolor": "#334155"},
            label=POLICY_LABELS[pol],
            color=POLICY_COLORS[pol],
            edgecolor="#1E293B", linewidth=0.55, alpha=0.92,
        )
        for bar, v, err in zip(bars, vals, errs):
            ax_l.annotate(
                f"{v:.1f}%",
                xy=(bar.get_x() + bar.get_width() / 2.0, v + err),
                xytext=(0, 3),
                textcoords="offset points",
                ha="center", va="bottom", fontsize=7.3,
                fontweight="bold" if pol == "neurosched_rt" else "normal",
                color=POLICY_COLORS[pol] if pol == "neurosched_rt" else "#1E293B",
            )

    ax_l.set_ylim(0, max(max_mig * 1.25, 10.0))
    ax_l.set_xticks(x_l)
    ax_l.set_xticklabels([lbl for _, lbl, _ in mig_scenarios])
    ax_l.set_title("A. 跨核迁移率对比（验证冷却期 + 缓存粘滞防乒乓效果）", fontsize=10.6, fontweight="bold", pad=10)
    ax_l.set_ylabel("跨核迁移率 Cross-CPU Migration Rate (%)")
    ax_l.spines["top"].set_visible(False)
    ax_l.spines["right"].set_visible(False)

    # --- 右图：Tier-3 BEST_EFFORT 最大等待时长上界（ms）与 BE 饿死计数 ---
    x_r = np.arange(len(starve_scenarios))
    all_wait = []
    for p_i, pol in enumerate(POLICY_ORDER):
        vals = []
        be_starved_cnts = []
        for _, _, pol_map in starve_scenarios:
            be = pol_map[pol]["aggregated"]["tiers"]["BEST_EFFORT"]
            w_max = be["wait_max_ms"]["max"]
            be_unfin = int(round(be["starved_tasks"]["max"]))
            if w_max <= 0 and be_unfin > 0:
                w_max = 2000.0
            vals.append(max(w_max, 0.1))
            be_starved_cnts.append(be_unfin)
        all_wait.extend(vals)
        offset = (p_i - 1.5) * width
        bars = ax_r.bar(
            x_r + offset, vals, width,
            color=POLICY_COLORS[pol],
            edgecolor="#1E293B", linewidth=0.55, alpha=0.92,
        )
        for s_idx, (bar, v, scnt) in enumerate(zip(bars, vals, be_starved_cnts)):
            if scnt > 0:
                tag = f"{v:.0f}\n(饿死{scnt})"
            elif pol == "neurosched_rt" and s_idx == 2:
                tag = f"{v:.1f}ms\n(0饿死!)"
            else:
                tag = f"{v:.1f}"
            # 对红队高柱做轻微阶梯偏移，避免相邻标签相撞
            y_off = 3 if not (scnt > 0 and p_i == 1) else 16
            ax_r.annotate(
                tag,
                xy=(bar.get_x() + bar.get_width() / 2.0, v),
                xytext=(0, y_off),
                textcoords="offset points",
                ha="center", va="bottom", fontsize=6.8,
                fontweight="bold" if (pol == "neurosched_rt" or scnt > 0) else "normal",
                color="#B91C1C" if scnt > 0 else (POLICY_COLORS[pol] if pol == "neurosched_rt" else "#1E293B"),
            )

    max_w = max(all_wait, default=100.0)
    min_w = min(all_wait, default=1.0)
    if max_w / max(min_w, 1.0) > 15.0:
        ax_r.set_yscale("log")
        ax_r.set_ylim(max(min_w * 0.5, 2.0), max_w * 4.5)
        ax_r.yaxis.set_major_formatter(FuncFormatter(lambda y, _: f"{y:g}"))
    else:
        ax_r.set_ylim(0, max(max_w * 1.32, 110.0))

    # RFC 定理 4 零饥饿逃逸红线：starve_thresh_ns[Tier-3] = 80 ms（放左侧空白处加白底框防遮挡）
    ax_r.axhline(80.0, color="#059669", linestyle="--", linewidth=1.4, zorder=4)
    ax_r.text(
        0.02, 86.0,
        "RFC 定理 4 防饥饿红线 (80 ms)",
        transform=ax_r.get_yaxis_transform(),
        ha="left", va="bottom", fontsize=8.0, fontweight="bold", color="#047857",
        bbox=dict(boxstyle="round,pad=0.22", facecolor="#ECFDF5", edgecolor="#10B981", alpha=0.95, lw=0.8),
        zorder=6,
    )

    ax_r.set_xticks(x_r)
    ax_r.set_xticklabels([lbl for _, lbl, _ in starve_scenarios])
    ax_r.set_title("B. Tier-3 离线任务最大等待上界（零饥饿护栏实测验证）", fontsize=10.6, fontweight="bold", pad=10)
    ax_r.set_ylabel("Tier-3 最大排队等待时长 Max Wait (ms)")
    ax_r.spines["top"].set_visible(False)
    ax_r.spines["right"].set_visible(False)

    handles, labels = ax_l.get_legend_handles_labels()
    fig.legend(
        handles, labels,
        loc="upper center", bbox_to_anchor=(0.5, 0.945),
        ncol=4, frameon=True, fontsize=9.2,
    )
    fig.suptitle(
        "图 6：跨核防乒乓迁移控制与低优先级零饥饿确定性护栏实测验证",
        fontsize=13.5, fontweight="bold", y=0.988,
    )
    _add_footer(fig, summary["environment"], extra="左图为跨核迁移占比均值 ±1σ；右图为多随机种子最坏最大等待时长")
    fig.tight_layout(rect=[0.0, 0.03, 1.0, 0.895])
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=300)
    plt.close(fig)


# ==============================================================================
# 主入口
# ==============================================================================
def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="NeuroSched-RT 科研级 300 DPI 可视化绘图脚本")
    parser.add_argument("--results-dir", type=Path, default=DEFAULT_RESULTS_DIR)
    parser.add_argument("--figures-dir", type=Path, default=DEFAULT_FIGURES_DIR)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    results_dir: Path = args.results_dir.resolve()
    figures_dir: Path = args.figures_dir.resolve()
    summary_path = results_dir / "summary_all.json"

    if not summary_path.exists():
        print(f"[ERROR] 未找到真实压测汇总文件: {summary_path}")
        print("请先运行 benchmarks/run_benchmarks.py 生成真实仿真数据。")
        return 1

    cn_font = setup_academic_style()
    print(f"已启用科研出版样式，中文字体：{cn_font}，输出分辨率：300 DPI")

    with summary_path.open("r", encoding="utf-8") as f:
        summary = json.load(f)

    figures_dir.mkdir(parents=True, exist_ok=True)

    jobs = [
        ("fig1_4scenarios_tail_latency.png", lambda p: plot_fig1_tail_latency(summary, p)),
        ("fig2_latency_cdf_comparison.png", lambda p: plot_fig2_cdf(summary, results_dir, p)),
        ("fig3_gantt_timeline_preemption.png", lambda p: plot_fig3_gantt(summary, results_dir, p)),
        ("fig4_ablation_study.png", lambda p: plot_fig4_ablation(summary, p)),
        ("fig5_throughput_vs_sla_pareto.png", lambda p: plot_fig5_pareto_overhead(summary, p)),
        ("fig6_migration_and_starvation_guard.png", lambda p: plot_fig6_migration_starvation(summary, p)),
    ]

    for fname, fn in jobs:
        out_p = figures_dir / fname
        fn(out_p)
        if out_p.exists():
            kb = out_p.stat().st_size / 1024.0
            print(f"  ✓ 已生成 {out_p.name} ({kb:.1f} KB)")
        else:
            print(f"  ⚠ 未生成 {out_p.name}（请检查输入数据）")

    print(f"\n全部图表已输出至：{figures_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
