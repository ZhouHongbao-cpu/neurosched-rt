<div align="center">

# ⚡ NeuroSched-RT

**A Deterministic Low-Jitter Kernel Scheduling Framework for Co-Located Heterogeneous AI Inference & Real-Time Workloads**  
*Linux 6.12+ eBPF `sched_ext` (SCX) × QNX-Inspired APS & Bounded-Chain PIP × Memory/LLC Bandwidth Token Bucket × Dual-Track 1:1 Architecture*

[![License: Dual GPL-2.0 / Apache-2.0](https://img.shields.io/badge/License-GPL--2.0%20%2F%20Apache--2.0-00d4ff.svg)](LICENSE)
[![Linux Kernel: 6.12+ sched_ext](https://img.shields.io/badge/Linux-6.12%2B%20sched__ext-10b981.svg)](docs/LINUX_REAL_MACHINE_DEPLOYMENT.md)
[![RFC-001: v1.1-frozen](https://img.shields.io/badge/RFC--001-v1.1--frozen-a855f7.svg)](docs/RFC_001_NeuroSched.md)
[![ABI: 0x00010000](https://img.shields.io/badge/ABI-0x00010000%20Zero--Padding-f59e0b.svg)](docs/RFC_001_NeuroSched.md)
[![Red-Team Audit: 96/100 PASS](https://img.shields.io/badge/Red--Team%20Audit-96%2F100%20PASS-10b981.svg)](docs/REDTEAM_REVIEW_REPORT.md)
[![QA Bit-Level Verified: 40/40](https://img.shields.io/badge/QA%20Audit-40%2F40%20Bit--Level%20PASS-00d4ff.svg)](docs/QA_AUDIT_REPORT.md)
[![中文文档](https://img.shields.io/badge/Docs-%E7%AE%80%E4%BD%93%E4%B8%AD%E6%96%87-38bdf8.svg)](README.md)

**Author / Maintainer**: Hongbao Zhou (Beijing University of Posts and Telecommunications, GitHub: [`ZhouHongbao-cpu`](https://github.com/ZhouHongbao-cpu))

</div>

---

> ### 📌 Data Provenance & Transparency Notice
> NeuroSched-RT maintains strict engineering transparency between its two 1:1 algorithmically equivalent tracks:
> 1. **Quantitative Benchmark Results (`benchmarks/results/` & `benchmarks/figures/`)**: 100% measured locally by running our compiled cycle-accurate multi-core C++20 scheduling simulator (`sim_core/cpp_engine/build/neurosched_sim.exe`), which directly includes the exact same zero-padding ABI header (`kernel_scx/include/neuro_abi.h`) and bit-for-bit identical integer decision logic as the kernel scheduler across multiple PRNG seeds.
> 2. **Linux 6.12+ / openEuler Kernel Track (`kernel_scx/`)**: Production-structured, BPF-Verifier-audited eBPF `sched_ext` C implementation with CO-RE cross-version compatibility (`6.12 LTS` / `6.13` / `6.14+`), libbpf user-space control plane, host static audit tests, and a complete bare-metal deployment manual ([`docs/LINUX_REAL_MACHINE_DEPLOYMENT.md`](docs/LINUX_REAL_MACHINE_DEPLOYMENT.md)).

---

## 🎯 Motivation

Modern embodied robotics controllers, edge AI appliances, and multi-tenant inference nodes increasingly co-locate four fundamentally conflicting workload classes on the same multi-core host:

- **Tier-0 `RT_CRITICAL`**: Hard/soft real-time control loops & sensor pipelines demanding bounded sub-millisecond to millisecond WCRT.
- **Tier-1 `AI_DECODE`**: Autoregressive LLM token generation (short 0.3–3 ms host bursts, heavily memory/LLC-bandwidth bound), dictating **TPOT / ITL P99 and P99.9** tail latency.
- **Tier-2 `AI_PREFILL`**: Long-prompt parallel prefill (5–50 ms compute/bandwidth bursts) that aggressively thrashes shared L3 Cache and DDR/HBM memory controllers.
- **Tier-3 `BEST_EFFORT`**: Offline checkpointing, logging, and batch tasks requiring **zero-starvation** forward progress.

General-purpose schedulers (Linux 6.6+ EEVDF, native `SCHED_FIFO` with 50 ms global RT throttling, and existing heuristic `sched_ext` schedulers such as `scx_rusty`, `scx_lavd`, `scx_bpfland`, `scx_layered`) fail to guarantee bounded tail latency under co-location due to four root causes: **(1) virtual deadline drift & slice preemption blind spots**, **(2) unbounded priority inversion on non-PI shared locks (KV-Cache / GPU Queue / IPC Ring)**, **(3) microarchitectural LLC/memory bandwidth & SMT sibling interference**, and **(4) the semantic gap of millisecond-scale `Prefill <-> Decode` phase transitions within a single inference process**.

---

## 🏗️ System Architecture & Core Mechanism

<p align="center">
  <img src="docs/diagrams/neurosched_architecture.svg" alt="NeuroSched-RT Architecture Overview" width="100%"/>
</p>

### Four Core Technical Pillars

1. **Zero-Float Fixed-Point Aging & QNX-Inspired APS Soft Circuit Breaker**:
   - Pure 64-bit integer shifts (`>> 10`, `>> 20`, `>> 24`) with zero floating-point and zero hot-path divisions.
   - 50 ms sliding-window **Adaptive Partitioning (`[250, 400, 250, 100]‰`)** delivering work-conserving elasticity under light load and hard budget reclamation under congestion.
   - **Bankruptcy Soft Circuit Breaker + Liveness Floor**: penalizes rogue over-budget tasks via `debt_ns` and halved time slices while keeping them alive on `DSQ_BE_FALLBACK`—eliminating Linux's 50 ms global RT throttling sawtooth while strictly satisfying the 5 s `sched_ext` watchdog.
   - **Priority Separation Invariant**: `rescue_prio = 880` sits strictly between `AI_DECODE` ceiling (`849`) and `RT_CRITICAL` baseline (`900`).
2. **Bounded-Chain Priority Inheritance (`D_max = 8`) + Partition Inheritance**:
   - Protects shared KV-Cache, GPU submission queue, and IPC ring locks with `#pragma unroll` bounded propagation, stack-based $O(D_{\max}^2)$ cycle detection (`visited[8]`), and heap-free nested unlock restoration (`held_locks[8]`).
   - **Partition Inheritance (`NEURO_TF_PIP_BILLING`)**: bills boosted lock-holder execution to the high-tier waiter's APS partition to prevent implicit budget inversion.
3. **Per-LLC Memory/Cache Bandwidth-Aware Token Bucket + SMT & CPUFreq Coordination**:
   - Driven by live pressure $P_{\text{load}} = 2 N_{\text{rt}} + N_{\text{dec}}$ with shift-only refill step-downs (`R_base`, `>>1`, `>>2`, `>>4`) and a **25% hysteresis band** (`8,192 / 24,576` out of `65,536` capacity).
   - Caps concurrent throttled Prefill cores per LLC (`max_throttled_conc = 1`, `1.5 ms` slice), bounding memory inflation to $\alpha_{\text{neuro}} \le 1.25\times$, and immediately kicks idle CPUs upon $P_{\text{load}} == 0$ to preserve throughput.
   - Combines `scx_bpf_get_idle_smtmask()` full-physical-core isolation (with strict paired `scx_bpf_put_idle_cpumask()`) and instant `scx_bpf_cpuperf_set(cpu, SCX_CPUPERF_ONE)` frequency boosting.
4. **Dual-Mode Inference Phase Awareness & Anti-PingPong Load Balancing**:
   - `< 100 ns` zero-copy Explicit Phase Hints (`task_tier_map` / `cgroup_tier_map`) backed by an in-kernel fixed-point EWMA burst classifier.
   - Tiered `cache_hot_ns` stickiness, `mig_cooldown_ns = 5 ms` (with safe overrides for Tier-0 and starvation guard), hysteresis imbalance threshold (`>= 2`), and bounded work-stealing (`steal_max_probes = 4`, `>= 500 μs` interval).

---

## 📊 Key Benchmark Highlights (Cycle-Accurate Local Simulator)

> **Setup & Fair Baselines**: 8 logical CPUs / 2 LLC domains (with SMT sibling interference & 5 ms `schedutil` down-rate hysteresis), aggregated over 5 deterministic PRNG seeds `[42, 1337, 2025, 4096, 8192]` across **`214` exact sequential runs** (`80` main + `90` ablation + `44` guardrails; **0 deadlocks**, **0 unfinished tasks across all 4 main scenarios**). EEVDF faithfully models cross-CPU `vruntime/vlag` rebasing, wakeup preemption & CPU affinity; FIFO enforces the exact `950ms/1000ms` Linux RT throttling quota. All metrics are 100% locally measured by `sim_core/cpp_engine/build/neurosched_sim.exe`.

| Scenario | Key Metric | Linux 6.6+ EEVDF *(Faithful)* | Linux FIFO *(950ms RT Quota)* | Static-Prio | **NeuroSched-RT (`0x7F`)** | Gain vs. EEVDF |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| **`ai_rt_mixed`**<br>*(RT + LLM + Shared Locks)* | `RT_CRITICAL` P99 / P99.9 | `1.898 / 2.945 ms` | `1.566 / 1.909 ms` | `1.547 / 1.791 ms` | **`1.247 / 1.450 ms`** | **-34.3% / -50.8%** |
| | `AI_DECODE` (TPOT) P99 / P99.9 | `4.233 / 5.537 ms` | `3.929 / 4.620 ms` | `4.132 / 4.863 ms` | **`3.103 / 3.901 ms`** | **-26.7% / -29.6%** |
| | Overall SLA Miss / Throughput | `1.01%` / `1189.1/s` | `0.49%` / `1189.1/s` | `0.61%` / `1189.1/s` | **`0.03%` / `1189.2/s`** | **-97.5% SLA miss, zero throughput loss** |
| **`burst_spike`**<br>*(Extreme Prefill Surge)* | `RT_CRITICAL` P99 / P99.9 | `4.451 / 8.819 ms` | `1.461 / 2.662 ms` | `1.448 / 2.035 ms` | **`1.324 / 1.463 ms`** | **-70.3% / -83.4%** |
| | `AI_DECODE` (TPOT) P99 / P99.9 | `32.844 / 49.296 ms` | `40.882 / 69.785 ms` | `6.023 / 13.856 ms` | **`3.347 / 3.973 ms`** | **-89.8% / -91.9%** |
| | `BEST_EFFORT` MaxWait / SLA Miss | `168.45 ms` / `26.08%` | `202.95 ms` / `5.91%` | `227.36 ms` / `7.27%` | **`10.76 ms` / `3.89%`** | **Goodput +30.0% (`1060` vs `815/s`)** |
| **`chat_stream`**<br>*(Continuous Batching)* | `AI_DECODE` P99 / P99.9 / SLA Miss | `3.972 / 4.825 ms` (`0.79%`) | `4.069 / 5.005 ms` (`0.87%`) | `4.427 / 5.443 ms` (`1.51%`) | **`2.872 / 3.561 ms` (`0.04%`)** | **-27.7% / -26.2% (`934.1 tasks/s`)** |
| **`batch`**<br>*(Pure Batch Baseline)* | `Prefill` P99 / `BE` MaxWait / SLA | `23.953 ms` / `17.24 ms` (`0.00%`) | `17.680 ms` / `32.61 ms` (`0.00%`) | `56.494 ms` / `1973.5 ms` (`16.26%`) | **`21.657 ms` / `12.19 ms` (`0.00%`)** | **Outperforms EEVDF (`589.9/s`)** |
| **Guardrails & 10k Stress** | `adversarial_starvation` BE Starved | `133/168` (`1960 ms`) | `168/168` (`2235 ms`) | `168/168` (`2235 ms`) | **`0/168` (`12.18 ms`, `6.9%` mig)** | **100% zero-starvation + +60.3% completed** |
| | `adversarial_pingpong` Migration | `53.40%` | `87.62%` | `87.53%` | **`66.11%` (`7,622` cooldown blocks)** | **-21.4 pp vs FIFO / Static-Prio** |
| | `stress_10k` Completed / Deadlocks | `10,800` / `0` | `10,800` / `0` | `10,800` / `0` | **`10,800` / `0` (`5.97 ms` BE max)** | **0 deadlocks, 0 starved** |
| **9-Config Ablation Proof** | Isolating individual flags (`0x7F`) | — | — | — | w/o **PIP** (`burst`): Dec P99 **`+877.6%`** (`3.35→32.72ms`)<br>w/o **BW_TB** (`burst`): Dec P99 **`+21.7%`** (`3.35→4.07ms`)<br>w/o **SMT** (`ai_rt`): Dec P99 **`+18.9%`**, SLA miss **11.7×**<br>w/o **CPUPerf (`0x3F`)**: `burst` Dec P99 **`3.52ms`** still beats all baselines<br>Decision Overhead: **`65.1–119.1 ns/op`** (P99 `120–240 ns`) | **Every pillar indispensable; zero DVFS bias** |

<p align="center">
  <img src="benchmarks/figures/fig1_4scenarios_tail_latency.png" alt="4 Scenarios Tail Latency Comparison" width="49%"/>
  <img src="benchmarks/figures/fig4_ablation_study.png" alt="7-Bit Ablation Study" width="49%"/>
</p>

See [`benchmarks/BENCHMARK_REPORT.md`](benchmarks/BENCHMARK_REPORT.md) for all 6 publication-grade 300 DPI figures, multi-seed statistics, and exact reproduction commands.

---

## 🚀 Quick Start

```bash
# 1. Build C++20 simulator & run unit tests (Linux/WSL; use build.ps1 on Windows)
cd sim_core/cpp_engine && make test

# 2. Run 3-second live terminal benchmark comparison (pick any seed!)
python dashboard/neurosched_cli.py --scenario ai_rt_mixed --seed 2026
python dashboard/neurosched_cli.py --scenario ai_rt_mixed --ablation

# 3. Reproduce full benchmark suite, 300 DPI figures & offline interactive Web dashboard
python benchmarks/run_benchmarks.py
python benchmarks/plot_figures.py
python dashboard/build_dashboard_data.py
# Open dashboard/index.html directly in any browser (zero external CDN, file:// compatible)

# 4. Build & deploy on Linux 6.12+ / openEuler (requires CONFIG_SCHED_EXT=y & BTF)
cd kernel_scx/
make   # auto-dumps build/vmlinux.h, builds BPF skeleton & build/scx_neurosched
sudo ./build/scx_neurosched --partial --flags 0x7f --interval 1
```

---

## 📚 Documentation & Audit Index (10 Core Documents)

- **Frozen Architecture & WCRT Proofs (`v1.1-frozen`)**: [`docs/RFC_001_NeuroSched.md`](docs/RFC_001_NeuroSched.md)
- **OS Scheduler Deep Benchmark & Linux 6.12+ API Audit**: [`docs/TECH_BENCHMARK_AND_INNOVATION.md`](docs/TECH_BENCHMARK_AND_INNOVATION.md)
- **Technical Whitepaper**: [`docs/WHITEPAPER_NeuroSched_RT.md`](docs/WHITEPAPER_NeuroSched_RT.md)
- **Linux 6.12+ / openEuler Bare-Metal Deployment Manual**: [`docs/LINUX_REAL_MACHINE_DEPLOYMENT.md`](docs/LINUX_REAL_MACHINE_DEPLOYMENT.md)
- **20 Hardcore Kernel Defense Q&As**: [`docs/DEFENSE_QA_20.md`](docs/DEFENSE_QA_20.md)
- **QA Round-2 Audit Report** *(40/40 Bit-Level reproducible, 37,398-task 0-stall stress PASS, 39/39 Fuzz PASS)*: [`docs/QA_AUDIT_REPORT.md`](docs/QA_AUDIT_REPORT.md)
- **Red-Team Kernel Review Report** *(R1 48 → R2 **96/100 PASS**, all 12 P0 + 13 P1 resolved)*: [`docs/REDTEAM_REVIEW_REPORT.md`](docs/REDTEAM_REVIEW_REPORT.md)
- **Full 5-Seed Benchmark Report**: [`benchmarks/BENCHMARK_REPORT.md`](benchmarks/BENCHMARK_REPORT.md)
- **BPF Verifier 15-Rule Line-by-Line Audit**: [`kernel_scx/BPF_VERIFIER_AUDIT.md`](kernel_scx/BPF_VERIFIER_AUDIT.md)
- **19-Slide Defense Presentation**: [`docs/NeuroSched_RT_Defense.pptx`](docs/NeuroSched_RT_Defense.pptx) (generated by [`docs/slides/generate_defense_ppt.py`](docs/slides/generate_defense_ppt.py))

---

## ⚖️ Dual Licensing

- **Kernel eBPF (`kernel_scx/*.bpf.c`, `scx_compat.bpf.h`)**: `GPL-2.0-only`
- **Shared ABI Header (`kernel_scx/include/neuro_abi.h`)**: `GPL-2.0-only OR Apache-2.0`
- **User-Space Control Plane, Simulation Core, Benchmarks, Dashboard & Docs**: `Apache-2.0`

See [`LICENSE`](LICENSE) and [`CONTRIBUTING.md`](CONTRIBUTING.md) for full compliance details.
