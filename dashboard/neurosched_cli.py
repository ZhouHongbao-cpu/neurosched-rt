#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
NeuroSched-RT 现场答辩高颜值终端交互演示 CLI
=============================================
用途：
  在国赛答辩现场或本地终端 3 秒实时运行 `sim_core/cpp_engine/build/neurosched_sim.exe`，
  直观对比 EEVDF / FIFO / Static-Prio 与 NeuroSched-RT 的真实 P50/P95/P99/P99.9 尾延迟、
  SLA 违约率、PIP 优先级继承拦截次数、带宽令牌桶节流统计、跨核防乒乓迁移与零饥饿护栏。

特点：
  - 零外部第三方库依赖（仅 Python 标准库）
  - 自动开启 Windows PowerShell VT100 彩色渲染
  - 100% 现场真实运行 C++20 仿真核，支持任意更换随机种子验真！
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Tuple


PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SIM_EXE = PROJECT_ROOT / "sim_core" / "cpp_engine" / "build" / "neurosched_sim.exe"


def enable_windows_ansi() -> None:
    if os.name == "nt":
        try:
            import ctypes
            kernel32 = ctypes.windll.kernel32
            handle = kernel32.GetStdHandle(-11)  # STD_OUTPUT_HANDLE
            mode = ctypes.c_uint32()
            if kernel32.GetConsoleMode(handle, ctypes.byref(mode)):
                kernel32.SetConsoleMode(handle, mode.value | 0x0004)
        except Exception:
            pass


class C:
    RST = "\033[0m"
    BOLD = "\033[1m"
    DIM = "\033[2m"
    CYAN = "\033[96m"
    BLUE = "\033[94m"
    GREEN = "\033[92m"
    YELLOW = "\033[93m"
    RED = "\033[91m"
    MAGENTA = "\033[95m"
    WHITE = "\033[97m"


SCENARIO_META: Dict[str, Tuple[str, str]] = {
    "ai_rt_mixed": ("AI + 实时控制核心混部", "RT_CRITICAL + Decode + Prefill + 共享 KV-Cache/GPU 锁"),
    "burst_spike": ("极端突发流量尖峰", "海量 Prefill 突刺并发冲击 Decode/RT 尾延迟"),
    "chat_stream": ("高并发 LLM 对话流", "Continuous Batching Prefill/Decode 动态混部"),
    "batch": ("纯批处理吞吐对照", "验证 Work-Conserving 弹性借用零吞吐损耗"),
    "adversarial_starvation": ("红队恶意饥饿毒杀", "高优洪峰压制低优，验证 APS + 老化零饥饿上界"),
    "adversarial_pingpong": ("红队高频核间乒乓风暴", "高频唤醒迁移冲击，验证冷却期防乒乓降迁"),
    "stress_10k": ("万级并发极限压测", "10,000+ 任务验证零死锁、零饿死与稳定调度"),
}

POLICY_LABEL: Dict[str, Tuple[str, str]] = {
    "fifo": ("Linux FIFO (含RT限流)", C.YELLOW),
    "eevdf": ("Linux 6.6+ EEVDF", C.RED),
    "static_prio": ("传统静态优先级", C.MAGENTA),
    "neurosched_rt": ("NeuroSched-RT (0x7F)", C.CYAN),
}


def run_sim(
    sim_exe: Path,
    scenario: str,
    policy: str,
    seed: int,
    cpus: int,
    llcs: int,
    flags: int,
    duration_ms: int,
) -> Dict[str, Any]:
    with tempfile.NamedTemporaryFile(suffix=".json", delete=False) as tf:
        tmp_path = Path(tf.name)
    try:
        cmd = [
            str(sim_exe),
            "--scenario", scenario,
            "--policy", policy,
            "--seed", str(seed),
            "--cpus", str(cpus),
            "--llcs", str(llcs),
            "--flags", f"0x{flags:02x}",
            "--duration-ms", str(duration_ms),
            "--out-json", str(tmp_path),
            "--quiet",
        ]
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=90)
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        if proc.returncode != 0:
            raise RuntimeError(f"执行失败 (code={proc.returncode}): {proc.stderr or proc.stdout}")
        data = json.loads(tmp_path.read_text(encoding="utf-8"))
        data["_cli_wall_ms"] = round(elapsed_ms, 1)
        return data
    finally:
        if tmp_path.exists():
            try:
                tmp_path.unlink()
            except OSError:
                pass


def bar(val: float, max_val: float, width: int = 28, color: str = C.CYAN) -> str:
    if max_val <= 1e-9:
        filled = 0
    else:
        filled = max(1 if val > 0 else 0, min(width, int(round((val / max_val) * width))))
    return f"{color}{'█' * filled}{C.DIM}{'░' * (width - filled)}{C.RST}"


def print_banner(sim_exe: Path, cpus: int, llcs: int, duration_ms: int, seed: int) -> None:
    print(f"\n{C.CYAN}{C.BOLD}╔══════════════════════════════════════════════════════════════════════════════╗{C.RST}")
    print(f"{C.CYAN}{C.BOLD}║   ⚡ NeuroSched-RT 实时确定性调度框架 · 现场 3 秒对比演示终端 CLI             ║{C.RST}")
    print(f"{C.CYAN}{C.BOLD}╚══════════════════════════════════════════════════════════════════════════════╝{C.RST}")
    print(f"{C.DIM}  数据口径：高精度周期级多核仿真引擎（sim_core/cpp_engine）本机现场实时计算{C.RST}")
    dur_str = "默认" if duration_ms == 0 else f"{duration_ms} ms"
    print(f"  引擎路径: {C.WHITE}{sim_exe.name}{C.RST} | 拓扑: {C.CYAN}{cpus} CPUs / {llcs} LLCs{C.RST} | 时长: {C.CYAN}{dur_str}{C.RST} | Seed: {C.GREEN}{seed}{C.RST}")


def get_tier(tiers: Dict[str, Any], name_upper: str) -> Dict[str, Any]:
    return tiers.get(name_upper.lower()) or tiers.get(name_upper) or {}


def render_comparison(scenario: str, results: Dict[str, Dict[str, Any]], total_wall_s: float) -> None:
    title, desc = SCENARIO_META.get(scenario, (scenario, ""))
    print(f"\n{C.BOLD}{C.WHITE}▶ 场景 [{scenario}]：{title}{C.RST} {C.DIM}({desc}){C.RST}")
    print(f"{C.DIM}{'─' * 88}{C.RST}")
    print(
        f"  {'调度策略':<22} {'RT P99':>9} {'RT P99.9':>10} {'Dec P99':>9} "
        f"{'Dec P99.9':>10} {'SLA违约':>8} {'最大等待':>9} {'吞吐/s':>9}"
    )
    print(f"{C.DIM}{'─' * 88}{C.RST}")

    order = [p for p in ("fifo", "eevdf", "static_prio", "neurosched_rt") if p in results]
    dec_p99_vals = []
    rt_p99_vals = []

    for pol in order:
        r = results[pol]
        ov = r.get("overall", {})
        tiers = r.get("tiers", {})
        rt = get_tier(tiers, "RT_CRITICAL").get("response_ms", {})
        dec = get_tier(tiers, "AI_DECODE").get("response_ms", {})
        rt99 = float(rt.get("p99", 0.0))
        rt999 = float(rt.get("p999", 0.0))
        dec99 = float(dec.get("p99", 0.0))
        dec999 = float(dec.get("p999", 0.0))
        sla = float(ov.get("overall_sla_violation_rate_pct", 0.0))
        max_w = float(ov.get("max_wait_ms", 0.0))
        tps = float(ov.get("throughput_tasks_per_sec", 0.0))

        dec_p99_vals.append(dec99)
        rt_p99_vals.append(rt99)
        label, color = POLICY_LABEL.get(pol, (pol, C.WHITE))
        mark = "★ " if pol == "neurosched_rt" else "  "
        print(
            f"{color}{C.BOLD if pol=='neurosched_rt' else ''}{mark}{label:<20}{C.RST} "
            f"{rt99:7.2f}ms {rt999:8.2f}ms {dec99:7.2f}ms {dec999:8.2f}ms "
            f"{sla:7.2f}% {max_w:7.2f}ms {tps:8.1f}"
        )

    print(f"{C.DIM}{'─' * 88}{C.RST}")

    # 可视化 ASCII 条形对比（选择当前场景更有区分度的主指标）
    max_dec = max(dec_p99_vals) if dec_p99_vals else 0.0
    max_rt = max(rt_p99_vals) if rt_p99_vals else 0.0

    if max_dec > 0.01:
        print(f"\n  {C.BOLD}📊 Tier-1 AI_DECODE 响应延迟 P99 (TPOT) 直观对比（越短越强）：{C.RST}")
        for pol in order:
            v = float(get_tier(results[pol].get("tiers", {}), "AI_DECODE").get("response_ms", {}).get("p99", 0.0))
            label, color = POLICY_LABEL.get(pol, (pol, C.WHITE))
            print(f"    {label:<22} {bar(v, max_dec, 34, color)} {color}{v:7.2f} ms{C.RST}")

    if max_rt > 0.01:
        print(f"\n  {C.BOLD}⚡ Tier-0 RT_CRITICAL 响应延迟 P99 直观对比（越短越强）：{C.RST}")
        for pol in order:
            v = float(get_tier(results[pol].get("tiers", {}), "RT_CRITICAL").get("response_ms", {}).get("p99", 0.0))
            label, color = POLICY_LABEL.get(pol, (pol, C.WHITE))
            print(f"    {label:<22} {bar(v, max_rt, 34, color)} {color}{v:7.2f} ms{C.RST}")

    # 输出 NeuroSched-RT 微内核治理遥测战报
    if "neurosched_rt" in results and "eevdf" in results:
        nr = results["neurosched_rt"]
        ev = results["eevdf"]
        nr_ov = nr.get("overall", {})
        ev_ov = ev.get("overall", {})

        nr_dec99 = float(get_tier(nr.get("tiers", {}), "AI_DECODE").get("response_ms", {}).get("p99", 0.0))
        ev_dec99 = float(get_tier(ev.get("tiers", {}), "AI_DECODE").get("response_ms", {}).get("p99", 0.0))
        nr_rt99 = float(get_tier(nr.get("tiers", {}), "RT_CRITICAL").get("response_ms", {}).get("p99", 0.0))
        ev_rt99 = float(get_tier(ev.get("tiers", {}), "RT_CRITICAL").get("response_ms", {}).get("p99", 0.0))

        print(f"\n  {C.GREEN}{C.BOLD}✅ NeuroSched-RT 核心收益与微内核治理遥测（vs Linux 6.6+ EEVDF）：{C.RST}")
        if ev_dec99 > 0.01 and nr_dec99 > 0.0:
            dec_drop = (ev_dec99 - nr_dec99) / ev_dec99 * 100.0
            verb = "降低" if dec_drop >= 0 else "增加"
            print(f"    • Decode TPOT P99  : {C.RED}{ev_dec99:.2f} ms{C.RST} → {C.GREEN}{C.BOLD}{nr_dec99:.2f} ms{C.RST} ({C.CYAN}{verb} {abs(dec_drop):.1f}%{C.RST})")
        if ev_rt99 > 0.01 and nr_rt99 > 0.0:
            rt_drop = (ev_rt99 - nr_rt99) / ev_rt99 * 100.0
            verb = "降低" if rt_drop >= 0 else "增加"
            print(f"    • RT_CRITICAL P99  : {C.RED}{ev_rt99:.2f} ms{C.RST} → {C.GREEN}{C.BOLD}{nr_rt99:.2f} ms{C.RST} ({C.CYAN}{verb} {abs(rt_drop):.1f}%{C.RST})")
        print(
            f"    • 微内核引擎命中   : PIP 提权={C.MAGENTA}{nr_ov.get('pip_boosts', 0)}{C.RST} 次 "
            f"(最大链深 {nr_ov.get('pip_max_chain_depth', 0)}) | "
            f"带宽节流={C.YELLOW}{nr_ov.get('bw_throttle_enters', 0)}{C.RST} 次 | "
            f"饥饿救济={C.CYAN}{nr_ov.get('starvation_rescues', 0)}{C.RST} 次 | "
            f"防乒乓拦截={C.GREEN}{nr_ov.get('mig_blocked_cooldown', 0)}{C.RST} 次"
        )
        print(
            f"    • 安全护栏与开销   : 死锁={C.GREEN}{nr_ov.get('deadlocks_detected', 0)}{C.RST} | "
            f"未完成饿死={C.GREEN}{nr_ov.get('unfinished_starved_tasks', 0)}{C.RST} | "
            f"调度均值开销={C.CYAN}{nr_ov.get('sched_overhead_avg_ns', 0):.0f} ns/op{C.RST} | "
            f"本次现场实跑耗时={C.WHITE}{total_wall_s:.2f} s{C.RST}"
        )


def run_ablation_demo(sim_exe: Path, scenario: str, seed: int, cpus: int, llcs: int, duration_ms: int) -> None:
    configs = [
        ("Full NeuroSched-RT", 0x7F, C.GREEN),
        ("w/o PIP (0x7D)", 0x7D, C.MAGENTA),
        ("w/o BW Token Bucket (0x7B)", 0x7B, C.YELLOW),
        ("w/o QNX APS (0x7E)", 0x7E, C.RED),
        ("w/o Aging/Rescue (0x6F)", 0x6F, C.BLUE),
        ("w/o SMT Isolation (0x5F)", 0x5F, C.RED),
        ("w/o CPUPerf (0x3F)", 0x3F, C.CYAN),
    ]
    print(f"\n{C.BOLD}{C.CYAN}▶ 实时消融演示 [{scenario}]（7 位开关 neuro_sched_cfg.flags 逐一剥离）：{C.RST}")
    t0 = time.perf_counter()
    rows = []
    for name, flags, color in configs:
        r = run_sim(sim_exe, scenario, "neurosched_rt", seed, cpus, llcs, flags, duration_ms)
        rows.append((name, flags, color, r))
    wall = time.perf_counter() - t0

    print(f"{C.DIM}{'─' * 88}{C.RST}")
    print(f"  {'消融配置':<28} {'Flags':>6} {'RT P99':>9} {'Dec P99':>9} {'Dec P99.9':>10} {'SLA违约':>8} {'迁移数':>8}")
    print(f"{C.DIM}{'─' * 88}{C.RST}")
    for name, flags, color, r in rows:
        ov = r.get("overall", {})
        tiers = r.get("tiers", {})
        rt99 = float(get_tier(tiers, "RT_CRITICAL").get("response_ms", {}).get("p99", 0.0))
        dec99 = float(get_tier(tiers, "AI_DECODE").get("response_ms", {}).get("p99", 0.0))
        dec999 = float(get_tier(tiers, "AI_DECODE").get("response_ms", {}).get("p999", 0.0))
        sla = float(ov.get("overall_sla_violation_rate_pct", 0.0))
        mig = int(ov.get("total_migrations", 0))
        print(f"  {color}{name:<28}{C.RST} 0x{flags:02X}  {rt99:7.2f}ms {dec99:7.2f}ms {dec999:8.2f}ms {sla:7.2f}% {mig:8d}")
    print(f"{C.DIM}{'─' * 88}{C.RST}  耗时 {wall:.2f} s")


def execute_compare(sim_exe: Path, scenario: str, seed: int, cpus: int, llcs: int, duration_ms: int, quick: bool) -> None:
    policies = ["eevdf", "neurosched_rt"] if quick else ["fifo", "eevdf", "static_prio", "neurosched_rt"]
    t0 = time.perf_counter()
    results: Dict[str, Dict[str, Any]] = {}
    for pol in policies:
        results[pol] = run_sim(sim_exe, scenario, pol, seed, cpus, llcs, 0x7F, duration_ms)
    render_comparison(scenario, results, time.perf_counter() - t0)


def interactive_loop(sim_exe: Path, seed: int, cpus: int, llcs: int, duration_ms: int) -> int:
    print_banner(sim_exe, cpus, llcs, duration_ms, seed)
    while True:
        print(f"\n{C.BOLD}{C.WHITE}请选择现场演示模式：{C.RST}")
        print(f"  {C.CYAN}[1]{C.RST} 核心混部对决：ai_rt_mixed (RT + Decode + Prefill + 共享锁)")
        print(f"  {C.CYAN}[2]{C.RST} 突发流量尖峰：burst_spike (海量 Prefill 洪峰冲击 Decode)")
        print(f"  {C.CYAN}[3]{C.RST} 高并发对话流：chat_stream (Continuous Batching 混部)")
        print(f"  {C.CYAN}[4]{C.RST} 红队零饥饿验证：adversarial_starvation")
        print(f"  {C.CYAN}[5]{C.RST} 红队防乒乓验证：adversarial_pingpong")
        print(f"  {C.CYAN}[6]{C.RST} 7 位开关现场消融实验：ai_rt_mixed Ablation")
        print(f"  {C.CYAN}[s]{C.RST} 更换随机种子（当前 seed={seed}，现场验真非预录数据）")
        print(f"  {C.CYAN}[q]{C.RST} 退出")

        try:
            choice = input(f"\n{C.CYAN}neurosched-cli>{C.RST} ").strip().lower()
        except (EOFError, KeyboardInterrupt):
            print("\n已退出。")
            return 0

        if choice == "q":
            return 0
        elif choice == "1":
            execute_compare(sim_exe, "ai_rt_mixed", seed, cpus, llcs, duration_ms, quick=False)
        elif choice == "2":
            execute_compare(sim_exe, "burst_spike", seed, cpus, llcs, duration_ms, quick=False)
        elif choice == "3":
            execute_compare(sim_exe, "chat_stream", seed, cpus, llcs, duration_ms, quick=False)
        elif choice == "4":
            execute_compare(sim_exe, "adversarial_starvation", seed, cpus, llcs, duration_ms, quick=False)
        elif choice == "5":
            execute_compare(sim_exe, "adversarial_pingpong", seed, cpus, llcs, duration_ms, quick=False)
        elif choice == "6":
            run_ablation_demo(sim_exe, "ai_rt_mixed", seed, cpus, llcs, duration_ms)
        elif choice == "s":
            try:
                seed = int(input("请输入新的正整数随机种子 (如 2026): ").strip())
                print(f"{C.GREEN}✓ 已切换随机种子为 {seed}{C.RST}")
            except ValueError:
                print(f"{C.RED}输入无效，保持原种子 {seed}{C.RST}")
        else:
            print(f"{C.YELLOW}无效选项，请输入 1~6 / s / q{C.RST}")


def main() -> int:
    enable_windows_ansi()
    parser = argparse.ArgumentParser(description="NeuroSched-RT 现场答辩 3 秒实时对比演示 CLI")
    parser.add_argument("--sim-exe", type=Path, default=DEFAULT_SIM_EXE)
    parser.add_argument("--scenario", type=str, default=None, help="直接运行指定场景对比（非交互模式）")
    parser.add_argument("--ablation", action="store_true", help="直接运行指定场景的 7 位消融对比")
    parser.add_argument("--quick", action="store_true", help="仅对比 EEVDF vs NeuroSched-RT（极致提速）")
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--cpus", type=int, default=8)
    parser.add_argument("--llcs", type=int, default=2)
    parser.add_argument("--duration-ms", type=int, default=0, help="仿真时长 ms (0=使用场景标准默认时长)")
    args = parser.parse_args()

    sim_exe = args.sim_exe.resolve()
    if not sim_exe.exists():
        print(f"{C.RED}[ERROR] 未找到仿真引擎: {sim_exe}{C.RST}", file=sys.stderr)
        print("请先运行 `sim_core/cpp_engine/build.ps1` 编译生成 neurosched_sim.exe。", file=sys.stderr)
        return 1

    if args.scenario:
        print_banner(sim_exe, args.cpus, args.llcs, args.duration_ms, args.seed)
        if args.ablation:
            run_ablation_demo(sim_exe, args.scenario, args.seed, args.cpus, args.llcs, args.duration_ms)
        else:
            execute_compare(sim_exe, args.scenario, args.seed, args.cpus, args.llcs, args.duration_ms, args.quick)
        return 0

    return interactive_loop(sim_exe, args.seed, args.cpus, args.llcs, args.duration_ms)


if __name__ == "__main__":
    raise SystemExit(main())
