#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
NeuroSched-RT 交互式演示看板数据打包注入脚本
============================================
职责：
  1. 严格读取 `benchmarks/results/` 下由真实运行 `neurosched_sim.exe` 生成的
     `summary_all.json`、`ablation_summary.json` 以及多核调度轨迹 CSV；
  2. 将全部真实数据与精选高活动窗口甘特图 + 带宽令牌桶水位轨迹打包写入
     `dashboard/data.js`（挂载至 `window.NEUROSCHED_BENCH_DATA`），供
     `dashboard/index.html` 在本地 `file://` 协议下零跨域、零外网依赖直接加载！

铁律声明：
  本脚本绝不生成或伪造任何假数据；若 `benchmarks/results/summary_all.json`
  尚不存在，将直接报错退出并提示先执行全量压测。
"""

from __future__ import annotations

import argparse
import csv
import json
import sys
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_RESULTS_DIR = PROJECT_ROOT / "benchmarks" / "results"
DEFAULT_OUTPUT_JS = Path(__file__).resolve().parent / "data.js"


def _f(val: Any, default: float = 0.0) -> float:
    try:
        return float(val)
    except (TypeError, ValueError):
        return default


def _i(val: Any, default: int = 0) -> int:
    try:
        return int(float(val))
    except (TypeError, ValueError):
        return default


def load_trace_window(
    csv_path: Path,
    window_ms: float = 24.0,
    max_events: int = 1200,
) -> Optional[Dict[str, Any]]:
    """
    从真实轨迹 CSV 中截取一段信息密度最高（包含最多 RT/Decode/Prefill/节流事件）
    的连续时间窗口，供 Web 看板甘特图与带宽令牌桶实时回放使用。
    所有事件 100% 源自 CSV 原始记录，仅做窗口切片与紧凑字段压缩。
    """
    if not csv_path.exists():
        return None

    rows: List[Dict[str, Any]] = []
    with csv_path.open("r", encoding="utf-8", errors="replace") as f:
        reader = csv.DictReader(f)
        for r in reader:
            start_ns = _i(r.get("start_ns", 0))
            end_ns = _i(r.get("end_ns", start_ns))
            if end_ns < start_ns:
                end_ns = start_ns
            rows.append({
                "s": start_ns / 1e6,  # ms
                "e": end_ns / 1e6,    # ms
                "c": _i(r.get("cpu", 0)),
                "l": _i(r.get("llc", 0)),
                "id": _i(r.get("task_id", 0)),
                "t": _i(r.get("tier", 3)),
                "ev": str(r.get("event_type", "EXEC")),
                "p": _i(r.get("eff_prio", 0)),
                "bs": _i(r.get("bw_state", 0)),
                "bt": _i(r.get("bw_tokens", 0)),
                "ap": _i(r.get("active_prefill", 0)),
            })

    if not rows:
        return None

    rows.sort(key=lambda x: (x["s"], x["c"]))
    min_t = rows[0]["s"]
    max_t = max(r["e"] for r in rows)

    # 寻找信息最丰富的时间窗口（优先覆盖 RT/Decode/PIP/节流/抢占同时活跃区间）
    if max_t - min_t <= window_ms:
        win_start, win_end = min_t, max_t
    else:
        step = max(2.0, window_ms / 4.0)
        best_score = -1.0
        best_start = min_t
        # 优先在前 60% 或全段扫描（避免启动冷场）
        probe_t = min_t + min(100.0, (max_t - min_t) * 0.15)
        end_probe = max_t - window_ms
        # 利用双指针快速滑窗计分
        n = len(rows)
        left = 0
        right = 0
        while probe_t <= end_probe:
            w_hi = probe_t + window_ms
            while left < n and rows[left]["e"] < probe_t:
                left += 1
            if right < left:
                right = left
            while right < n and rows[right]["s"] <= w_hi:
                right += 1

            score = 0.0
            tiers_seen = set()
            has_throt = False
            for idx in range(left, right):
                item = rows[idx]
                tiers_seen.add(item["t"])
                if item["t"] == 0:
                    score += 3.0
                elif item["t"] == 1:
                    score += 2.2
                elif item["t"] == 2:
                    score += 1.0
                else:
                    score += 0.6
                if item["bs"] == 1:
                    has_throt = True
                    score += 2.5
                if "PIP" in item["ev"] or "PREEMPT" in item["ev"] or "THROT" in item["ev"]:
                    score += 4.0
            score += len(tiers_seen) * 40.0
            if has_throt:
                score += 60.0
            if score > best_score:
                best_score = score
                best_start = probe_t
            probe_t += step
        win_start = best_start
        win_end = min(max_t, win_start + window_ms)

    # 截断并归一化到相对窗口起点 [0, win_dur]
    events: List[Dict[str, Any]] = []
    bw_series: List[List[Any]] = []  # [t_rel_ms, llc, bw_tokens, bw_state, active_prefill]
    cpus_seen = set()
    llcs_seen = set()

    for r in rows:
        if r["e"] < win_start or r["s"] > win_end:
            continue
        s_rel = max(0.0, round(r["s"] - win_start, 4))
        e_rel = min(round(win_end - win_start, 4), round(r["e"] - win_start, 4))
        cpus_seen.add(r["c"])
        llcs_seen.add(r["l"])
        events.append({
            "s": s_rel,
            "e": max(e_rel, round(s_rel + 0.01, 4)),
            "c": r["c"],
            "l": r["l"],
            "id": r["id"],
            "t": r["t"],
            "ev": r["ev"],
            "p": r["p"],
            "bs": r["bs"],
            "bt": r["bt"],
            "ap": r["ap"],
        })
        if len(events) >= max_events:
            break

    if not events:
        return None

    # 自动选取节流最活跃（或令牌变化最显著）的 LLC 域提取水位采样序列，与 fig3 保持一致
    bw_pts = sorted(events, key=lambda x: x["s"])
    llc_throt_score: Dict[int, int] = {}
    for ev in bw_pts:
        l_id = ev["l"]
        llc_throt_score[l_id] = llc_throt_score.get(l_id, 0) + (5 if ev["bs"] == 1 else 0) + (1 if ev["t"] == 2 else 0)
    active_llc = max(llc_throt_score.items(), key=lambda kv: (kv[1], -kv[0]))[0] if llc_throt_score else 0

    last_t = -1.0
    for ev in bw_pts:
        if ev["l"] != active_llc and active_llc in llcs_seen:
            continue
        if ev["s"] - last_t >= 0.03 or not bw_series or ev["bs"] != bw_series[-1][2]:
            bw_series.append([round(ev["s"], 4), ev["bt"], ev["bs"], ev["ap"]])
            last_t = ev["s"]

    return {
        "source_file": csv_path.name,
        "window_abs_start_ms": round(win_start, 3),
        "window_abs_end_ms": round(win_end, 3),
        "duration_ms": round(win_end - win_start, 3),
        "nr_cpus": (max(cpus_seen) + 1) if cpus_seen else 8,
        "nr_llcs": (max(llcs_seen) + 1) if llcs_seen else 2,
        "total_events_in_file": len(rows),
        "events": events,
        "bw_series_llc_id": active_llc,
        "bw_series_llc0": bw_series,
    }


def compact_agg(agg: Dict[str, Any]) -> Dict[str, Any]:
    """提取前端所需的全部聚合统计均值/标准差/极值，压缩冗余 raw 体积。"""
    if not agg:
        return {}
    out_global: Dict[str, Any] = {}
    for k, v in agg.get("global", {}).items():
        if isinstance(v, dict):
            out_global[k] = {
                "mean": round(_f(v.get("mean")), 4),
                "std": round(_f(v.get("std")), 4),
                "min": round(_f(v.get("min")), 4),
                "max": round(_f(v.get("max")), 4),
            }
        else:
            out_global[k] = v

    out_tiers: Dict[str, Any] = {}
    for t_name, t_blk in agg.get("tiers", {}).items():
        out_tiers[t_name] = {}
        for k, v in t_blk.items():
            if isinstance(v, dict):
                out_tiers[t_name][k] = {
                    "mean": round(_f(v.get("mean")), 4),
                    "std": round(_f(v.get("std")), 4),
                    "min": round(_f(v.get("min")), 4),
                    "max": round(_f(v.get("max")), 4),
                }
            else:
                out_tiers[t_name][k] = v

    return {
        "n_seeds": agg.get("n_seeds", 0),
        "seeds": agg.get("seeds", []),
        "global": out_global,
        "tiers": out_tiers,
    }


def build_payload(results_dir: Path) -> Dict[str, Any]:
    summary_path = results_dir / "summary_all.json"
    if not summary_path.exists():
        raise FileNotFoundError(
            f"未找到真实压测总汇总文件: {summary_path}\n"
            f"请先运行 `python benchmarks/run_benchmarks.py` 生成真实仿真数据后再打包看板！"
        )

    with summary_path.open("r", encoding="utf-8") as f:
        summary_all = json.load(f)

    env = summary_all.get("environment", {})
    rep_seed = env.get("representative_seed", 42)

    scenarios_out: Dict[str, Dict[str, Any]] = {}
    for sc, pol_map in summary_all.get("scenarios", {}).items():
        scenarios_out[sc] = {}
        for pol, entry in pol_map.items():
            scenarios_out[sc][pol] = compact_agg(entry.get("aggregated", {}))

    ablation_out: Dict[str, List[Dict[str, Any]]] = {}
    for sc, cfg_map in summary_all.get("ablation", {}).items():
        ablation_out[sc] = []
        for aid, entry in cfg_map.items():
            ablation_out[sc].append({
                "id": aid,
                "config": entry.get("config", {"id": aid}),
                "aggregated": compact_agg(entry.get("aggregated", {})),
            })

    guardrails_out: Dict[str, Dict[str, Any]] = {}
    for sc, pol_map in summary_all.get("guardrails", {}).items():
        guardrails_out[sc] = {}
        for pol, entry in pol_map.items():
            guardrails_out[sc][pol] = compact_agg(entry.get("aggregated", {}))

    # 读取真实甘特图轨迹 CSV（ai_rt_mixed 与 burst_spike，eevdf vs neurosched_rt）
    traces_dir = results_dir / "traces"
    traces_out: Dict[str, Dict[str, Any]] = {}
    for sc in ("ai_rt_mixed", "burst_spike"):
        sc_traces: Dict[str, Any] = {}
        for pol in ("eevdf", "neurosched_rt"):
            candidate = traces_dir / f"trace_{sc}_{pol}_seed{rep_seed}.csv"
            if not candidate.exists():
                matches = sorted(traces_dir.glob(f"trace_{sc}_{pol}_seed*.csv"))
                if matches:
                    candidate = matches[0]
            tr = load_trace_window(candidate, window_ms=24.0, max_events=1200)
            if tr is not None:
                sc_traces[pol] = tr
        if sc_traces:
            traces_out[sc] = sc_traces

    # 校验是否存在关联的 300DPI 图表文件名列表
    figures_dir = results_dir.parent / "figures"
    figures_list = sorted([p.name for p in figures_dir.glob("*.png")]) if figures_dir.exists() else []

    return {
        "schema_version": "1.0",
        "bundled_at": datetime.now().isoformat(timespec="seconds"),
        "environment": env,
        "rfc_constants": {
            "bw_capacity": 65536,
            "bw_throttle_low_wm": 8192,
            "bw_unthrottle_high_wm": 24576,
            "aps_window_ms": 50,
            "aps_shares_permille": [250, 400, 250, 100],
            "rescue_prio": 880,
            "pip_max_depth": 8,
        },
        "scenarios": scenarios_out,
        "ablation": ablation_out,
        "guardrails": guardrails_out,
        "traces": traces_out,
        "figures": figures_list,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="将真实压测数据注入 dashboard/data.js")
    parser.add_argument("--results-dir", type=Path, default=DEFAULT_RESULTS_DIR)
    parser.add_argument("--out-js", type=Path, default=DEFAULT_OUTPUT_JS)
    args = parser.parse_args()

    try:
        payload = build_payload(args.results_dir.resolve())
    except FileNotFoundError as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        return 1

    args.out_js.parent.mkdir(parents=True, exist_ok=True)
    header = (
        "/* Auto-generated by dashboard/build_dashboard_data.py from real sim_core/cpp_engine benchmark outputs.\n"
        " * Data Provenance: Local cycle-accurate multi-core simulator (NOT Linux bare-metal kernel trace).\n"
        " */\n"
    )
    js_body = header + "window.NEUROSCHED_BENCH_DATA = " + json.dumps(payload, ensure_ascii=False, separators=(",", ":")) + ";\n"
    args.out_js.write_text(js_body, encoding="utf-8")

    size_kb = args.out_js.stat().st_size / 1024.0
    n_sc = len(payload["scenarios"])
    n_ab = sum(len(v) for v in payload["ablation"].values())
    n_tr = sum(len(v) for v in payload["traces"].values())
    print(
        f"[build_dashboard_data] 已成功写入 {args.out_js} ({size_kb:.1f} KB) | "
        f"主场景={n_sc} | 消融条目={n_ab} | 轨迹切片={n_tr}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
