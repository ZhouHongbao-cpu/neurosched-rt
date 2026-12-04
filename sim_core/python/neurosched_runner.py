"""NeuroSched-RT C++20 仿真引擎 Python 调用封装。

提供统一的 Python API 以调用 `sim_core/cpp_engine/build/neurosched_sim.exe`，
支持 4 种策略、7 大场景、7 位消融开关与 JSON/CSV 输出。
"""

from __future__ import annotations

import json
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, Optional, Tuple


DEFAULT_SIM_EXE = (
    Path(__file__).resolve().parent.parent
    / "cpp_engine"
    / "build"
    / "neurosched_sim.exe"
)

VALID_SCENARIOS = (
    "batch",
    "chat_stream",
    "ai_rt_mixed",
    "burst_spike",
    "adversarial_starvation",
    "adversarial_pingpong",
    "stress_10k",
)

VALID_POLICIES = ("fifo", "eevdf", "static_prio", "neurosched_rt")

# RFC-001 §7.1 7 位消融开关常量
FLAG_APS = 1 << 0
FLAG_PIP = 1 << 1
FLAG_BW_TB = 1 << 2
FLAG_ANTI_PINGPONG = 1 << 3
FLAG_AGING_RESCUE = 1 << 4
FLAG_SMT_ISOLATION = 1 << 5
FLAG_CPUPERF = 1 << 6
FLAG_ALL = 0x7F


@dataclass
class SimRunOptions:
    scenario: str = "ai_rt_mixed"
    policy: str = "neurosched_rt"
    seed: int = 42
    cpus: int = 8
    llcs: int = 2
    flags: int = FLAG_ALL
    duration_ms: int = 0
    fifo_no_throttle: bool = False
    out_json: Optional[Path] = None
    out_tasks_csv: Optional[Path] = None
    out_trace_csv: Optional[Path] = None
    trace_window_ms: Optional[Tuple[int, int]] = None
    quiet: bool = True


def run_simulation(
    opts: SimRunOptions,
    sim_exe: Path = DEFAULT_SIM_EXE,
    timeout_sec: Optional[float] = None,
) -> Dict[str, Any]:
    """执行一次真实 C++20 多核仿真并返回解析后的完整 JSON 字典。"""
    exe_path = Path(sim_exe)
    if not exe_path.exists():
        raise FileNotFoundError(
            f"未找到仿真器可执行文件: {exe_path}，请先运行 sim_core/cpp_engine/build.ps1 编译。"
        )
    if opts.scenario not in VALID_SCENARIOS:
        raise ValueError(f"非法场景: {opts.scenario}")
    if opts.policy not in VALID_POLICIES:
        raise ValueError(f"非法调度策略: {opts.policy}")

    cmd = [
        str(exe_path),
        "--scenario",
        opts.scenario,
        "--policy",
        opts.policy,
        "--seed",
        str(opts.seed),
        "--cpus",
        str(opts.cpus),
        "--llcs",
        str(opts.llcs),
        "--flags",
        f"0x{opts.flags & FLAG_ALL:02x}",
    ]
    if opts.duration_ms > 0:
        cmd.extend(["--duration-ms", str(opts.duration_ms)])
    if opts.fifo_no_throttle:
        cmd.append("--fifo-no-throttle")
    if opts.out_json is not None:
        Path(opts.out_json).parent.mkdir(parents=True, exist_ok=True)
        cmd.extend(["--out-json", str(opts.out_json)])
    if opts.out_tasks_csv is not None:
        Path(opts.out_tasks_csv).parent.mkdir(parents=True, exist_ok=True)
        cmd.extend(["--out-tasks-csv", str(opts.out_tasks_csv)])
    if opts.out_trace_csv is not None:
        Path(opts.out_trace_csv).parent.mkdir(parents=True, exist_ok=True)
        cmd.extend(["--out-trace-csv", str(opts.out_trace_csv)])
    if opts.trace_window_ms is not None:
        cmd.extend(["--trace-window-ms", f"{opts.trace_window_ms[0]}:{opts.trace_window_ms[1]}"])
    if opts.quiet:
        cmd.append("--quiet")

    proc = subprocess.run(
        cmd, capture_output=True, text=True, check=False, timeout=timeout_sec
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"neurosched_sim.exe 运行失败 (code={proc.returncode}): {proc.stderr.strip()}"
        )

    if opts.out_json is not None:
        return json.loads(Path(opts.out_json).read_text(encoding="utf-8"))
    return json.loads(proc.stdout)


if __name__ == "__main__":
    res = run_simulation(SimRunOptions(scenario="ai_rt_mixed", policy="neurosched_rt"))
    print(
        f"scenario={res['meta']['scenario']} policy={res['meta']['policy']} "
        f"rt_p99={res['tiers']['rt_critical']['response_ms']['p99']:.3f}ms "
        f"dec_p99={res['tiers']['ai_decode']['response_ms']['p99']:.3f}ms "
        f"sla_viol={res['overall']['overall_sla_violation_rate_pct']:.2f}%"
    )
