<div align="center">

# ⚡ NeuroSched-RT

**融合实时微内核思想的面向异构 AI 推理混部负载的确定性低抖动内核调度框架**  
*Linux 6.12+ eBPF `sched_ext` (SCX) × QNX APS / Bounded-Chain PIP × 显存/Cache 带宽令牌桶 × 双轨 1:1 架构*

[![License: Dual GPL-2.0 / Apache-2.0](https://img.shields.io/badge/License-GPL--2.0%20%2F%20Apache--2.0-00d4ff.svg)](LICENSE)
[![Linux Kernel: 6.12+ sched_ext](https://img.shields.io/badge/Linux-6.12%2B%20sched__ext-10b981.svg)](docs/LINUX_REAL_MACHINE_DEPLOYMENT.md)
[![RFC-001: v1.1-frozen](https://img.shields.io/badge/RFC--001-v1.1--frozen-a855f7.svg)](docs/RFC_001_NeuroSched.md)
[![ABI: 0x00010000](https://img.shields.io/badge/ABI-0x00010000%20Zero--Padding-f59e0b.svg)](docs/RFC_001_NeuroSched.md#7-双轨-11-工程实现契约abi超参数表回调映射与-bpf-verifier-清单)
[![Red-Team Verified: 96/100](https://img.shields.io/badge/Red--Team%20Audit-96%2F100%20PASS-10b981.svg)](docs/REDTEAM_REVIEW_REPORT.md)
[![QA Bit-Level Verified: 40/40](https://img.shields.io/badge/QA%20Audit-40%2F40%20Bit--Level%20PASS-00d4ff.svg)](docs/QA_AUDIT_REPORT.md)
[![English README](https://img.shields.io/badge/Docs-English%20README-38bdf8.svg)](README_EN.md)

**作者 / 维护者**：周宏宝（北京邮电大学人工智能学院研一，GitHub: [`ZhouHongbao-cpu`](https://github.com/ZhouHongbao-cpu)）  
**面向赛事**：中国研究生操作系统开源创新大赛

</div>

---

> ### 📌 实验数据来源与边界严正声明
> 本项目严格坚持**工程诚信与数据透明**，清晰区分以下双轨交付物，**绝不混标数据口径**：
> 1. **性能基准实测数据（`benchmarks/results/` & `benchmarks/figures/`）**：100% 源自本机真实编译运行的高精度多核周期级 C++20 调度仿真引擎（`sim_core/cpp_engine/build/neurosched_sim.exe`，与内核态共享同一份 `kernel_scx/include/neuro_abi.h` ABI 与 5 大纯整数核心决策算法），多随机种子统计稳健、支持现场一键复现。
> 2. **Linux 6.12+ / openEuler 真机内核轨（`kernel_scx/`）**：完整规范、逐行对齐 BPF Verifier **15 条红线**（`[V-01]`~`[V-15]`）、内置跨 Linux 6.12/6.13/6.14+ CO-RE 兼容层的真实 `sched_ext` eBPF 内核源码、Makefile、宿主机零警告静态审计套件与真机实操部署手册（[`docs/LINUX_REAL_MACHINE_DEPLOYMENT.md`](docs/LINUX_REAL_MACHINE_DEPLOYMENT.md)）。

---

## 🌟 项目简介与核心痛点

在具身智能机器人域控、边缘 AI 推理一体机及高密度云边算力节点上，单一多核平台普遍同时混部**硬/软实时控制环路（Tier-0 `RT_CRITICAL`）**、**访存与尾延迟极度敏感的 LLM 自回归解码（Tier-1 `AI_DECODE`）**、**高算力/高总线冲刷的 LLM 预填充（Tier-2 `AI_PREFILL`）**以及**后台离线批处理（Tier-3 `BEST_EFFORT`）**。

现有通用调度器面临四大结构性瓶颈（深度剖析见 [`docs/TECH_BENCHMARK_AND_INNOVATION.md`](docs/TECH_BENCHMARK_AND_INNOVATION.md)）：
1. **虚拟截止期漂移与抢占盲区**：Linux 6.6+ EEVDF 在虚拟时间轴上追求比例公平，多核 Prefill 突发导致总权重膨胀 + 默认 `3 ms` `base_slice` 推迟 Decode 达 $10\sim 30\text{ ms}$；而原生 `SCHED_FIFO` 的全局 `950ms/1000ms` RT 限流会制造灾难性的 **`50 ms` 连坐锯齿停顿**；
2. **跨锁无界优先级反转**：KV-Cache Block Allocator、GPU Command Queue 与共享内存 IPC 锁多为非 PI 锁，现有主流开源 SCX（`scx_rusty` / `scx_lavd` / `scx_bpfland` / `scx_layered`）均缺少跨锁代理优先级继承；
3. **微架构共享资源干扰盲区**：多核 Prefill 并发冲刷 L3 Cache/内存总线及同物理核 SMT 兄弟线程冲突，实测可使 Memory-Bound Decode 耗时膨胀 $2\times\sim 5\times$；
4. **推理阶段毫秒级跃迁语义鸿沟**：Continuous Batching 引擎同一 Worker 线程在毫秒内完成 `Prefill <-> Decode` 切换，传统静态 `cgroup` QoS 无法感知。

**NeuroSched-RT** 通过 Linux 6.12+ `sched_ext` 零内核补丁热插拔架构，将 QNX 微内核实时确定性理论（APS + Bankruptcy + PIP/分区计费继承）、openEuler SMT 同核驱逐与 OpenHarmony 阶段拉频思想深度融合，为异构 AI 混部构建可数学证明的确定性低抖动底座。

---

## 🏗️ 系统全景架构与核心时序机理

<p align="center">
  <img src="docs/diagrams/neurosched_architecture.svg" alt="NeuroSched-RT 系统全景架构图" width="100%"/>
</p>

<details>
<summary><b>🔍 点击展开：APS + Bounded-Chain PIP + 显存/Cache 带宽令牌桶抑制 Decode P99 尾延迟时序机理图</b></summary>
<p align="center">
  <img src="docs/diagrams/neurosched_pipeline_pip_bw.svg" alt="NeuroSched-RT 时序机理图" width="100%"/>
</p>
</details>

---

## 💡 四大系统级技术壁垒

| 创新模块 | 核心机制与冻结参数（对齐 `RFC-001`） | 攻克的底层痛点 |
| :--- | :--- | :--- |
| **1. 零浮点定点老化 + QNX APS 软熔断** | 纯 64 位整数位移（`>>10`/`>>20`/`>>24`）零浮点/零除法；50 ms 滑动窗保障配比 `[250, 400, 250, 100]‰`；Bankruptcy 软熔断记 `debt_ns` + 保留 Liveness Floor；`rescue_prio=880 < 900` 护城河 | 根除 Linux 50 ms RT 锯齿停顿，兼顾 Work-Conserving 满吞吐、硬实时隔离与 5 s SCX Watchdog 零误杀 |
| **2. Bounded-Chain PIP + 分区计费继承** | 覆盖 KV-Cache / GPU Queue / IPC Ring 共享锁；`D_max=8` 硬上限 + 栈上 32B `visited[8]` 环路检测 + 定长 `held_locks[8]` 嵌套解锁恢复；`NEURO_TF_PIP_BILLING` 将代理执行计入等待者域 | 满足 BPF Verifier 静态校验的前提下截断无界优先级反转与“隐式预算反转” |
| **3. 每 LLC 带宽感知令牌桶 + 微架构隔离** | 容量 `65,536`、迟滞水位 `8,192 / 24,576`（25% 防抖带）；$P_{\text{load}}=2N_{\text{rt}}+N_{\text{dec}}$ 驱动纯右移降档，节流态锁死并发 Prefill $\le 1$ 核（$\alpha_{\text{neuro}} \le 1.25\times$）；配合 `idle_smtmask` 隔离 + `scx_bpf_cpuperf_set(ONE)` 拉频 | 从时间片公平跃升至微架构总线隔离，压制 Prefill 缓存/总线冲刷并消除冷启动调频滞后 |
| **4. 双模推理阶段感知 + 五道防乒乓防线** | `<100 ns` 显式 Phase Hint（`task_tier_map`）+ 内核定点 EWMA 隐式兜底画像；差异化 `cache_hot_ns` + `mig_cooldown_ns=5ms`（含 Tier-0/超时破窗）+ 滞回差值 $\ge 2$ + 4 探针窃取 | 打破静态 cgroup 语义盲区，大幅削减高频跨 LLC 缓存乒乓迁移 |

---

## 📊 核心实测性能表现（高精度多核仿真引擎本机实测）

> **实验环境与基线公平性**：8 逻辑核 / 2 LLC 域（含 SMT 物理核干扰与 `schedutil` 5 ms 降频滞回），5 组随机种子 `[42, 1337, 2025, 4096, 8192]` 统计均值，全量精确串行运行 **`214` 次**（`80` 主场景 + `90` 消融 + `44` 红队/10k），**0 死锁、4 主场景全种子 `unfin = 0`**；EEVDF 忠实还原跨核 `vruntime/vlag` 重基址与唤醒抢占，FIFO 严格使用 `950ms/1000ms` 真实配额。数据 100% 源自 `sim_core/cpp_engine/build/neurosched_sim.exe` 本机实测。

| 核心压测场景 | 观测指标 | Linux 6.6+ EEVDF *(忠实还原)* | Linux FIFO *(950ms真实限流)* | Static-Prio | **NeuroSched-RT (`0x7F`)** | 相对 EEVDF 实测收益 |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| **`ai_rt_mixed`**<br>*(AI+实时+共享锁核心混部)* | `RT_CRITICAL` P99 / P99.9 | `1.898 / 2.945 ms` | `1.566 / 1.909 ms` | `1.547 / 1.791 ms` | **`1.247 / 1.450 ms`** | **↓ 34.3% / ↓ 50.8%** |
| | `AI_DECODE` (TPOT) P99 / P99.9 | `4.233 / 5.537 ms` | `3.929 / 4.620 ms` | `4.132 / 4.863 ms` | **`3.103 / 3.901 ms`** | **↓ 26.7% / ↓ 29.6%** |
| | 全系统 SLA 违约率 / 吞吐 | `1.01%` / `1189.1/s` | `0.49%` / `1189.1/s` | `0.61%` / `1189.1/s` | **`0.03%` / `1189.2/s`** | **违约 ↓ 97.5%，零吞吐损耗** |
| **`burst_spike`**<br>*(海量 Prefill 极端浪涌)* | `RT_CRITICAL` P99 / P99.9 | `4.451 / 8.819 ms` | `1.461 / 2.662 ms` | `1.448 / 2.035 ms` | **`1.324 / 1.463 ms`** | **↓ 70.3% / ↓ 83.4%** |
| | `AI_DECODE` (TPOT) P99 / P99.9 | `32.844 / 49.296 ms` | `40.882 / 69.785 ms` | `6.023 / 13.856 ms` | **`3.347 / 3.973 ms`** | **↓ 89.8% / ↓ 91.9%** |
| | `BEST_EFFORT` 最大等待 / 综合违约 | `168.45 ms` / `26.08%` | `202.95 ms` / `5.91%` | `227.36 ms` / `7.27%` | **`10.76 ms` / `3.89%`** | **Goodput +30.0% (1060 vs 815/s)** |
| **`chat_stream`**<br>*(高并发对话流)* | `AI_DECODE` P99 / P99.9 / 违约 | `3.972 / 4.825 ms` (`0.79%`) | `4.069 / 5.005 ms` (`0.87%`) | `4.427 / 5.443 ms` (`1.51%`) | **`2.872 / 3.561 ms` (`0.04%`)** | **↓ 27.7% / ↓ 26.2% (`934.1/s`)** |
| **`batch`**<br>*(纯批处理无损耗基线)* | `Prefill` P99 / `BE` MaxWait / 违约 | `23.953 ms` / `17.24 ms` (`0.00%`) | `17.680 ms` / `32.61 ms` (`0.00%`) | `56.494 ms` / `1973.5 ms` (`16.26%`) | **`21.657 ms` / `12.19 ms` (`0.00%`)** | **全面优于 EEVDF (`589.9/s`)** |
| **红队专项 & 万级压力** | `adversarial_starvation` BE 饿死 / 极等 | 饿死 `133/168` (`1960 ms`) | 饿死 `168/168` (`2235 ms`) | 饿死 `168/168` (`2235 ms`) | **0 饿死 (`168/168`, `12.18 ms`, 迁 `6.9%`)** | **100% 零饥饿且吞吐反超 +60.3%** |
| | `adversarial_pingpong` 迁移率 | `53.40%` | `87.62%` | `87.53%` | **`66.11%` (冷却拦截 `7,622` 次)** | **较全局抢占类 FIFO/Static 降 21.4 pp** |
| | `stress_10k` 完成 / 死锁 / 饿死 | `10,800` / `0` / `0` | `10,800` / `0` / `0` | `10,800` / `0` / `0` | **`10,800` / `0` / `0` (BE极等 `5.97ms`)** | **万级并发零死锁零饿死** |
| **9 组 7 位开关消融铁证** | 剥离单一模块（含反 DVFS 核验 `0x3F`） | — | — | — | 关 **PIP**(`burst`): Dec P99 **`+877.6%`** (`3.35→32.72ms`)<br>关 **BW_TB**(`burst`): Dec P99 **`+21.7%`** (`3.35→4.07ms`)<br>关 **SMT**(`ai_rt`): Dec P99 **`+18.9%`**，违约 **11.7×**<br>关 **CPUPerf (`0x3F`)**: `burst` Dec P99 **`3.52ms`** 仍碾压全基线<br>热路径开销: Avg **`65.1~119.1 ns/op`** (P99 `120~240 ns`) | **每项机制均不可替代，非靠 DVFS 偏袒** |

<p align="center">
  <img src="benchmarks/figures/fig1_4scenarios_tail_latency.png" alt="4大场景4策略尾延迟对比" width="49%"/>
  <img src="benchmarks/figures/fig2_latency_cdf_comparison.png" alt="响应延迟CDF分布收敛对比" width="49%"/>
</p>
<p align="center">
  <img src="benchmarks/figures/fig3_gantt_timeline_preemption.png" alt="真实轨迹多核甘特图对照" width="49%"/>
  <img src="benchmarks/figures/fig4_ablation_study.png" alt="7位开关消融实验定量对比" width="49%"/>
</p>

> 完整 6 张 300 DPI 实验图表与多随机种子统计明细见 [`benchmarks/BENCHMARK_REPORT.md`](benchmarks/BENCHMARK_REPORT.md)。

---

## 🚀 快速体验（3 秒现场演示 & 一键复现）

### 1. 编译 C++20 高精度多核仿真核并运行单元测试（Windows / Linux 通用）

```powershell
# Windows PowerShell (MinGW-W64 g++ >= 12)
.\sim_core\cpp_engine\build.ps1

# Linux / WSL
cd sim_core/cpp_engine && make test
```

### 2. 现场 3 秒终端对比演示 CLI（支持任意更换随机种子验真）

```bash
# 一键实时对比 FIFO / EEVDF / Static-Prio / NeuroSched-RT
python dashboard/neurosched_cli.py --scenario ai_rt_mixed --seed 2026

# 一键实时运行 7 位特性开关消融对比
python dashboard/neurosched_cli.py --scenario ai_rt_mixed --ablation

# 启动交互式菜单（答辩现场推荐）
python dashboard/neurosched_cli.py
```

### 3. 打开零依赖交互式 Web 演示看板（含多核甘特图 & 令牌桶水位动态回放）

```bash
# 如需全量重跑基准测试并刷新图表与看板数据：
python benchmarks/run_benchmarks.py
python benchmarks/plot_figures.py
python dashboard/build_dashboard_data.py

# 本地零跨域直接双击或在命令行打开：
start dashboard/index.html   # Windows
# open dashboard/index.html  # macOS / xdg-open on Linux
```

### 4. Linux 6.12+ / openEuler 真机编译与灰度加载

```bash
cd kernel_scx/
# Makefile 自动导出 build/vmlinux.h 并编译 BPF Skeleton 与用户态控制面
make
# 推荐先以 SCX_OPS_SWITCH_PARTIAL 灰度模式启动，全程享 5s Watchdog + SysRq-S 安全回退
sudo ./build/scx_neurosched --partial --flags 0x7f --interval 1
```
> 完整内核配置核验、CO-RE 兼容、BPF Verifier 排障与 openEuler 协同指南见 [`docs/LINUX_REAL_MACHINE_DEPLOYMENT.md`](docs/LINUX_REAL_MACHINE_DEPLOYMENT.md)。

---

## 📁 仓库目录导航

```text
NeuroSched-RT-OS-Champion/
├── kernel_scx/                      # Linux 6.12+ sched_ext eBPF 内核态实现 (GPL-2.0)
│   ├── include/neuro_abi.h          # 双轨 1:1 零隐式填充共享 ABI (static_assert 强校验)
│   ├── include/scx_compat.bpf.h     # 跨 Linux 6.12 / 6.13 / 6.14+ CO-RE 兼容封装层
│   ├── scx_neurosched.bpf.c         # 完整内核态调度器 (APS + PIP + BW令牌桶 + SMT隔离)
│   ├── scx_neurosched_user.c        # libbpf 用户态加载器与遥测控制面
│   ├── tests/bpf_host_audit.c       # 宿主机 C11 零警告 ABI 与纯算法逻辑静态审计桩
│   └── BPF_VERIFIER_AUDIT.md        # 逐条对照 RFC 15 条红线的行号级代码安全自审表
├── sim_core/                        # 双轨 1:1 仿真验证与 Rust 等价核心 (Apache-2.0)
│   ├── cpp_engine/                  # 高精度周期级 C++20 多核仿真引擎 + 全量单元测试
│   ├── rust_core/                   # 算法 1:1 对等 Rust 核心 crate (#[repr(C)] ABI 镜像)
│   └── python/neurosched_runner.py  # Python 封装调用接口
├── benchmarks/                      # 自动化基准压测、300DPI 科研绘图与实验报告
│   ├── run_benchmarks.py            # 4 场景 × 4 策略 + 9 组消融 + 3 红队场景总控脚本
│   ├── plot_figures.py              # 6 张 OSDI/SOSP 级 300 DPI 高清图表绘制脚本
│   ├── results/                     # 真实运行产出的 JSON / CSV / 轨迹原始数据
│   ├── figures/                     # 6 张 300 DPI 压测图表 PNG
│   └── BENCHMARK_REPORT.md          # 详尽压测实验报告
├── dashboard/                       # 零依赖交互式演示看板 & 3 秒现场演示 CLI
│   ├── index.html                   # 单文件零外网依赖暗色交互看板 (file:// 直开)
│   ├── build_dashboard_data.py      # 真实压测数据打包注入器 -> dashboard/data.js
│   └── neurosched_cli.py            # 高颜值 ANSI 彩色终端 3 秒实时对比 CLI
├── docs/                            # 权威技术文档、审计报告与国赛答辩全套交付包
│   ├── RFC_001_NeuroSched.md        # 冻结架构契约 (v1.1)、WCRT 数学证明与 15 条 Verifier 红线
│   ├── TECH_BENCHMARK_AND_INNOVATION.md  # 五大 OS 调度体系深度对标与 Linux 6.12+ API 核验
│   ├── WHITEPAPER_NeuroSched_RT.md  # 《NeuroSched-RT 国赛技术白皮书》
│   ├── LINUX_REAL_MACHINE_DEPLOYMENT.md  # 《Linux 6.12+ / openEuler 真机部署实操手册》
│   ├── DEFENSE_QA_20.md             # 《操作系统底层答辩 20 个致命拷问与硬核应答》
│   ├── QA_AUDIT_REPORT.md           # QA 二轮终验报告（40/40 Bit-Level 溯源 + 37,398 并发零滞留 PASS）
│   ├── REDTEAM_REVIEW_REPORT.md     # 红队 R1→R2 终审报告（48 → 96/100，全部 P0/P1 清零签发）
│   ├── diagrams/                    # 两张高精度矢量架构与时序原理图 (SVG)
│   ├── slides/generate_defense_ppt.py    # 19 页国赛决赛答辩 PPT 自动化生成脚本
│   └── NeuroSched_RT_Defense.pptx   # 最终嵌入 300DPI 真实图表与备注的 19 页答辩 PPT
├── LICENSE                          # 内核态 GPL-2.0-only / 用户态与仿真核 Apache-2.0 双许可声明
├── CONTRIBUTING.md                  # 开源贡献指南与双轨 ABI / Verifier 自检清单
└── README_EN.md                     # 国际开源英文版说明文档
```

---

## 🛡️ 工程质量双轨审计认证（Phase 2 签发放行）

本项目已完成两轮严苛的自动化测试、红队毒杀与独立代码审查：
- **QA 独立全量验签（[`docs/QA_AUDIT_REPORT.md`](docs/QA_AUDIT_REPORT.md)）**：C11/C++20 `-Wall -Wextra -Werror` 0 Warning 编通，11/11 核心单测与 39/39 边界/畸形 CLI Fuzz 100% PASS；**37,398 并发任务（`chat_stream 32c4l 10s`）零滞留、零死锁**；独立重跑 **40/40 组归档实验 Bit-Level 0 偏差**。
- **OSDI/SOSP 级红队终审（[`docs/REDTEAM_REVIEW_REPORT.md`](docs/REDTEAM_REVIEW_REPORT.md)）**：历经 R1 严格打回（`48/100`）→ R2 全面重构闭环，**全部 12 项 P0 + 13 项 P1 + 4 项 P2 缺陷 100% 清零**，以 **`96 / 100`** 签发放行（数学证明 `10/10`、开源合规 `10/10`、忠实基线公平性 `19/20`）。

---

## 🤝 国产开源生态协同与双许可合规

- **国产 OS 协同价值**：深度兼容 **openEuler 24.03 LTS+** 可编程调度演进路线（与 `cpu.qos_level` / Rubik 容器混部互补，向大模型算子阶段隔离纵深演进）并互鉴 **OpenHarmony RTG/FFRT** 阶段拉频思想，面向昇腾/鲲鹏智算集群与具身智能端侧提供自主可控的确定性调度底座。
- **双许可架构合规**：遵循 Linux `sched_ext` 法律边界，内核态 eBPF 代码采用 **`GPL-2.0-only`**，共享 ABI 头文件采用 **`GPL-2.0-only OR Apache-2.0`**，用户态控制面、仿真引擎、压测框架与文档采用 **`Apache-2.0`**。详见 [`LICENSE`](LICENSE) 与 [`CONTRIBUTING.md`](CONTRIBUTING.md)。
