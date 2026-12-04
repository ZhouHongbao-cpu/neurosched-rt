# RFC-001: NeuroSched-RT 确定性低抖动异构 AI 调度框架架构规范与 Phase 1 编码契约

| 元数据项 | 规范内容 |
| :--- | :--- |
| **文档编号** | `RFC-001` |
| **项目名称** | NeuroSched-RT：融合实时微内核思想的面向异构 AI 推理混部负载的确定性低抖动调度框架 |
| **版本状态** | **`v1.1-frozen`（已响应红队 R1 评审 [REDTEAM_REVIEW_REPORT.md](REDTEAM_REVIEW_REPORT.md) 全部数学证明、零破坏 ABI、APS 批处理规则与 6.12+ 契约修订并正式冻结）** |
| **架构负责** | `kernel-arch`（内核调度首席架构师） |
| **目标平台（双轨 1:1）** | **内核真机轨 (`kernel_scx/`)**：Linux 6.12+ Mainline `sched_ext` (SCX) / openEuler 6.6+ 混部与 6.12 演进内核<br>**仿真与用户态轨 (`sim_core/`)**：C++20 (`g++ -O3 -std=c++20`) 多核周期级调度仿真引擎 + 算法 1:1 对等 Rust 核心 (`rust_core/`) |
| **设计定位** | Phase 1 唯一权威编码契约（ABI、整数算术、状态机、WCRT 证明与 BPF Verifier 校验红线） |

---

## 目录

1. [问题定义与 4 级异构任务域模型](#1-问题定义与-4-级异构任务域模型)
2. [调度状态机与确定性延迟上界（WCRT）形式化数学证明](#2-调度状态机与确定性延迟上界wcrt形式化数学证明)
3. [整数定点化防饥饿老化公式与 QNX APS 域预算保护](#3-整数定点化防饥饿老化公式与-qnx-aps-域预算保护)
4. [有界链优先级继承协议（Bounded-Chain PIP）](#4-有界链优先级继承协议bounded-chain-pip)
5. [显存/Cache 带宽感知令牌桶（Memory/LLC Bandwidth-Aware Token Bucket）](#5-显存cache-带宽感知令牌桶memoryllc-bandwidth-aware-token-bucket)
6. [无锁每核队列、DSQ 拓扑架构与防乒乓跨核负载均衡](#6-无锁每核队列dsq-拓扑架构与防乒乓跨核负载均衡)
7. [双轨 1:1 工程实现契约（ABI、超参数表、回调映射与 BPF Verifier 清单）](#7-双轨-11-工程实现契约abi超参数表回调映射与-bpf-verifier-清单)

---

## 1. 问题定义与 4 级异构任务域模型

### 1.1 系统物理模型与混部冲突背景

随着具身智能、车端/边端大模型推理及云边协同推理集群的普及，单台多核异构计算节点上常同时混部三类物理特征截然冲突的工作负载：
1. **硬/软实时控制环路**（如机器人运控、工业传感闭环、音视频实时管线），要求亚毫秒至毫秒级截止期（Deadline）与极低响应抖动（Jitter）；
2. **大语言模型（LLM）推理的两阶段负载**：
   - **Decode 阶段（自回归逐 Token 生成）**：单步计算突发短（典型 $0.3\text{--}3\text{ ms}$）、频繁唤醒与同步，本质受限于 **Memory/LLC/显存带宽（Memory-Bound）**，核心 SLA 为逐 Token 延迟（**TPOT**, Time Per Output Token）的 **P99 / P99.9 尾延迟**；
   - **Prefill 阶段（Prompt 并行预填充）**：长计算突发（典型 $5\text{--}50\text{ ms}$）、高 GEMM/Attention 算力与访存吞吐，疯狂冲刷共享 LLC（Last-Level Cache）与 DDR/HBM 内存控制器带宽，核心 SLA 为首字延迟（**TTFT**, Time To First Token）与系统总吞吐；
3. **离线批处理与控制面后台任务**（日志压缩、模型异步 checkpoint、监控遥测等），关注长期进展与无饥饿性。

设系统包含 $M$ 个逻辑 CPU 核 $\mathcal{C} = \{0, 1, \dots, M-1\}$，按物理拓扑划分为 $N_{\text{llc}}$ 个共享末级缓存/内存控制器域（LLC/NUMA Domain）$\mathcal{L}_0, \mathcal{L}_1, \dots, \mathcal{L}_{N_{\text{llc}}-1}$。当上述负载在传统通用调度器上直接混部时，会产生**排队无界、优先级反转无界、微架构带宽互扰、核间乒乓迁移与低优饥饿**五重耦合退化。

### 1.2 4 级异构任务域模型（4-Tier Heterogeneous Domain Model）

NeuroSched-RT 将系统内全部受管任务 $\Gamma = \{\tau_1, \tau_2, \dots, \tau_n\}$ 划分为严格正交的 4 个调度域（Tier），每个任务 $\tau_i$ 归属静态域标签 $d_i \in \{0, 1, 2, 3\}$。系统内部统一采用 **Higher-is-Better（数值越大优先级越高）** 的 10 位无符号整数优先级空间 $[0, 1023]$，便于定点老化加法、PIP 最大值传播及抢占判定，并在入队 `sched_ext` 的 `vtime` 有序队列时执行单调无损逆映射（见 6.2 节）。

| 层级 | C/Rust 枚举常量 | 典型负载特征 | 核心 SLA 指标 | 基础优先级 $P_{\text{base}}$ | 常规动态区间 $[P_{\text{floor}}, P_{\text{ceil}}]$ | 基础时间片 `base_slice_ns` | 默认 APS 保障占比 $B_{\text{guar}}$ | 目标主 DSQ |
| :--- | :--- | :--- | :--- | :---: | :---: | :---: | :---: | :--- |
| **Tier-0** | `NEURO_TIER_RT_CRITICAL = 0` | 工业/机器人控制环路、实时通信/中断底半部、硬实时传感 | 截止期 $D_i \le 1\text{--}2\text{ ms}$，零违约、确定性 WCRT | `900` | `[800, 999]`（PIP 上限 `1023`） | `1,000,000 ns` (1 ms) | `250‰` (25%) | `NEURO_DSQ_RT_LOCAL` (`SCX_DSQ_LOCAL`) |
| **Tier-1** | `NEURO_TIER_AI_DECODE = 1` | LLM Decode Worker、Speculative Decoding 校验、实时 Token 采样 | **TPOT P99 / P99.9** 尾延迟确定性上界，低访存干扰 | `650` | `[500, 849]`（PIP 上限 `1023`） | `2,000,000 ns` (2 ms) | `400‰` (40%) | `NEURO_DSQ_DECODE_SHARED` (Per-LLC) |
| **Tier-2** | `NEURO_TIER_AI_PREFILL = 2` | LLM Prefill Worker、Embedding 批处理、KV-Cache 预计算 | **TTFT** 与多核吞吐最大化；受带宽令牌桶自适应节流 | `400` | `[250, 620]`（PIP 上限 `1023`） | 正常 `4 ms` / 节流 `1.5 ms` | `250‰` (25%) | `NEURO_DSQ_PREFILL_NORMAL` / `NEURO_DSQ_PREFILL_THROTTLED` |
| **Tier-3** | `NEURO_TIER_BEST_EFFORT = 3` | 离线训练数据预处理、监控日志、GC/压缩与常规系统后台 | **零饥饿（Zero Starvation）**、保障最低进展 | `150` | `[50, 380]`（救援 `880`；PIP `1023`） | `2,000,000 ns` (2 ms) | `100‰` (10%) | `NEURO_DSQ_BE_FALLBACK` |

> **关键不变量（Priority Separation Invariant）**：
> 1. **硬实时隔离红线**：常规老化上限与饥饿救济优先级 `P_RESCUE_PRIO = 880` 严格低于 Tier-0 基础优先级 `900`（$880 < 900$）。任何低域常规老化或防饥饿救济均**不得**反超处于保障预算内的 Tier-0 实时任务。
> 2. **PIP 受控越界特权**：仅当低域任务持有被更高域任务（如 Tier-0/1）等待的共享锁时，允许 `pip_prio` 临时将其有效优先级抬升至等待者的 `eff_prio`（最高 `1023`），以尽快释放锁并消除优先级反转；锁释放后立即精确回落。

### 1.3 双模耦合推理阶段感知机制（Explicit Phase Hint + Implicit Telemetry）

为打破传统调度器（含 openEuler `cpu.qos_level` 与 `scx_layered`）停留在进程/cgroup 级静态标签的语义盲区，NeuroSched-RT 采用双模协同分类：
1. **显式零拷贝语义通告（Explicit Phase Hint，高优先级）**：用户态 Rust Control Plane 或推理框架（如 vLLM / SGLang / llama.cpp 插件）在线程发生 `PREFILL` $\leftrightarrow$ `DECODE` $\leftrightarrow$ `KV_OFFLOAD` 毫秒级跃迁瞬间，通过 BPF Map `task_tier_map`（按 PID/TGID）或 `cgroup_tier_map`（按 `cgroup_id`）写入精确的 `neuro_tier` 与 `bw_weight_per_ms`（延迟 $< 100\text{ ns}$、零系统调用），在 `init_task()` / `enqueue()` 中 $O(1)$ 生效。
2. **隐式内核态定点行为画像（Implicit Fallback，针对未显式标注线程）**：对黑盒未标注线程，内核在 `running()` / `stopping()` 中采用无浮点定点 EWMA（右移 `>> 2` 平滑）追踪其连续运行突发时长 `avg_burst_ns` 与唤醒频次：若连续主动让出前运行小于 `2 ms` 且高唤醒率，倾向识别为延迟敏感型（Tier-1）；若连续打满时间片且无主动阻塞，降级归入计算密集型（Tier-2/Tier-3），杜绝未标注批处理伪装成实时任务。

---

## 2. 调度状态机与确定性延迟上界（WCRT）形式化数学证明

### 2.1 为什么通用调度器做不到确定性上界？

在 LLM Prefill + Decode + 实时控制混部场景下，Linux CFS、Linux 6.6+ EEVDF、原生静态实时策略（`SCHED_FIFO`/`SCHED_RR`）及现有主流开源 `sched_ext` 调度器（`scx_rusty`, `scx_lavd`, `scx_bpfland`, `scx_layered`）均无法给出严格的确定性尾延迟上界。结合 [技术对标与创新壁垒报告](TECH_BENCHMARK_AND_INNOVATION.md) 的深入机理剖析，其根本原因在于以下 **四大结构性根因（Four Root Causes）**：

1. **根因一：时间片与虚拟截止期漂移（Slice & Virtual Deadline Drift）**：
   - CFS 基于 `vruntime`、EEVDF 基于 `lag` 与 `virtual deadline` ($v_{d,i} = v_{e,i} + r_i W_0 / w_i$) 追求虚拟时间轴 $\bar{V}(t)$ 上的长期比例公平。当大量 Prefill 线程涌入导致总权重 $W_{\text{total}} = \sum w_k$ 激增时，物理排队等待退化为 $O((W_{\text{total}}/w_{\text{dec}})\cdot \text{base\_slice})$；加之 EEVDF 默认 `sysctl_sched_base_slice = 3 ms` 与 `RUN_TO_PARITY` 保护制造抢占盲区，Decode 短突发被推迟至 $10\sim 30\text{ ms}$。
   - 现有启发式 SCX（`scx_lavd` / `scx_bpfland`）依赖“高自愿睡眠率 = 高延迟敏感”的黑盒推断，极易被 LLM 推理中的 CUDA/NPU 短时忙等（busy-polling）欺骗而误降权。
2. **根因二：优先级反转无界阻塞与 `SCHED_FIFO` 50 ms RT Throttling 锯齿停顿**：
   - 原生 `SCHED_FIFO` 缺少 QNX APS 式的单域预算边界与 Bankruptcy 软熔断：若关闭限流，单个失控线程即可饿死内核线程；若启用 Linux 默认 `sched_rt_runtime_us = 950000 / sched_rt_period_us = 1000000` 全局 RT Throttling，则配额触顶瞬间**所有实时线程会被全局连坐挂起整整 $50\text{ ms}$**，制造灾难性 P99.9 毛刺。
   - 同时，LLM 推理中 Prefill 与 Decode 共享 KV-Cache Block Allocator 锁、GPU Stream Command Queue 互斥锁与 IPC RingBuffer 锁。通用调度器与现有开源 SCX 均缺少**有界链优先级继承（Bounded-Chain PIP）与分区计费继承（Partition Inheritance）**，低优持锁者一旦被中优线程抢占即导致无界阻塞。
3. **根因三：微架构共享资源争用盲区（SMT / LLC / Memory Bandwidth / 调频滞后）**：
   - 通用调度器仅分配 CPU 时间片，不感知共享 LLC 冲刷、DDR/HBM 内存总线饱和与超线程（SMT）兄弟核 L1/L2/执行端口冲突，且依赖 `schedutil` 被动调频爬坡。放任多核 Prefill 并发或与 Decode 共用同一物理核 SMT 兄弟线程，实测可使纯访存受限的 Decode 耗时膨胀 $2\times\text{--}5\times$，TPOT P99.9 彻底失控。
4. **根因四：推理阶段毫秒级跃迁的语义鸿沟与核间乒乓迁移**：
   - 传统云原生混部（包括 openEuler 静态 `cpu.qos_level` 与 `scx_layered` 静态 cgroup 规则）假设进程 QoS 恒定，无法感知 Continuous Batching + Chunked Prefill 引擎中同一 Worker 线程在毫秒内完成 `Prefill` $\leftrightarrow$ `Decode` 角色突变；同时缺乏迁移冷却期，高频唤醒易引发跨 LLC/NUMA 乒乓迁移（Cache Ping-Pong）。

> **国产开源生态协同定位**：NeuroSched-RT 零内核侵入地构建于 Linux 6.12+ `sched_ext` 之上，吸收了 **QNX Neutrino（APS + Critical Bankruptcy + PIP/Partition Inheritance）**、**openEuler（SMT 同核驱逐 + 混部 QoS）** 与 **OpenHarmony（RTG 链路成组 + 阶段定向拉频）** 的核心精髓，面向 openEuler 服务器混部与具身智能端侧生态补齐“微秒级 AI 阶段确定性隔离”拼图。

### 2.2 NeuroSched-RT 完整任务调度状态机

```mermaid
stateDiagram-v2
    [*] --> CREATED : "init_task() 分配 neuro_task_ctx"
    CREATED --> RUNNABLE_CLASSIFY : "任务就绪 / 唤醒 (select_cpu + enqueue)"

    state RUNNABLE_CLASSIFY {
        [*] --> EVAL_PRIO : "定点老化 + debt扣减 + PIP取最大"
        EVAL_PRIO --> CHECK_APS_BW : "检查 APS 预算与 LLC 带宽令牌桶"
        CHECK_APS_BW --> [*]
    }

    RUNNABLE_CLASSIFY --> Q_RT_LOCAL : "Tier-0 且未越界 (SCX_DSQ_LOCAL + PREEMPT)"
    RUNNABLE_CLASSIFY --> Q_RESCUE : "触发防饥饿红线 或 APS_GUARANTEED 抢回"
    RUNNABLE_CLASSIFY --> Q_DECODE : "Tier-1 (DSQ_DECODE_SHARED[llc], vtime有序)"
    RUNNABLE_CLASSIFY --> Q_PREFILL_NORM : "Tier-2 且 bw_state == NORMAL"
    RUNNABLE_CLASSIFY --> Q_PREFILL_THROT : "Tier-2 且 bw_state == THROTTLED"
    RUNNABLE_CLASSIFY --> Q_BE : "Tier-3 (DSQ_BE_FALLBACK, vtime有序)"

    Q_RT_LOCAL --> RUNNING : "直通抢占执行"
    Q_RESCUE --> RUNNING : "dispatch() 第二优先消费"
    Q_DECODE --> RUNNING : "dispatch() 消费 (本LLC优先/有界窃取)"
    Q_PREFILL_NORM --> RUNNING : "dispatch() 消费 (4ms slice)"
    Q_PREFILL_THROT --> RUNNING : "受控并发 <= max_throttled_conc (1.5ms slice)"
    Q_BE --> RUNNING : "dispatch() 兜底消费"

    RUNNING --> PREEMPTED : "高优任务 SCX_KICK_PREEMPT / stopping(runnable=true)"
    RUNNING --> SLICE_EXPIRED : "tick() / 时间片耗尽, 结算 APS + 扣令牌 + 记 debt"
    RUNNING --> BLOCKED_LOCK : "争用 KV-Cache/GPU 锁, 触发 Bounded-Chain PIP (D_max<=8)"
    RUNNING --> BLOCKED_IO : "I/O 或 GPU 等待 / stopping(runnable=false) -> quiescent"

    PREEMPTED --> RUNNABLE_CLASSIFY : "保留剩余 slice 重入队"
    SLICE_EXPIRED --> RUNNABLE_CLASSIFY : "重置 slice, 刷新 vtime_key"
    BLOCKED_LOCK --> RUNNABLE_CLASSIFY : "持锁者解锁并恢复 pip_prio, 唤醒等待者"
    BLOCKED_IO --> RUNNABLE_CLASSIFY : "事件完成唤醒 (select_cpu 亲和/防乒乓检查)"

    RUNNING --> EXITED : "exit_task() 清理上下文"
    BLOCKED_IO --> EXITED : "任务终止"
    EXITED --> [*]
```

### 2.3 确定性最坏响应时间（WCRT）形式化数学证明

#### 2.3.1 形式化符号定义

| 符号 | 含义 | 约束/取值域 |
| :--- | :--- | :--- |
| $M,\ N_{\text{llc}}$ | 系统总逻辑核数、LLC/NUMA 域数量 | $M \ge 1,\ N_{\text{llc}} \ge 1$ |
| $C_i^{\text{base}}$ | 任务 $\tau_i$ 在无共享带宽争用下的最坏独立执行时间（WCET） | $C_i^{\text{base}} > 0$ |
| $T_i,\ D_i,\ J_i$ | 任务 $\tau_i$ 的最小到达间隔（周期）、相对截止期、释放抖动 | $0 < D_i \le T_i,\ J_i \ge 0$ |
| $\alpha(\beta)$ | 共享 LLC/内存带宽争用导致的服务时间膨胀系数，$\beta$ 为同 LLC 并发 Prefill 核数 | $\alpha(\beta) = 1 + \kappa_{\text{bw}} \cdot \beta$ |
| $K_{\text{pf}}^{\text{throt}}$ | 带宽令牌桶节流态允许的最大同 LLC 并发 Prefill 核数（`bw_max_throttled_conc`） | 常量，默认 $K_{\text{pf}}^{\text{throt}} = 1$（或高压为 $0$） |
| $C_i^{\text{eff}}$ | 受带宽令牌桶保护后的有效最坏执行时间（含稳态膨胀与冷突发过渡期上界） | $C_i^{\text{eff}} = \alpha(K_{\text{pf}}^{\text{throt}}) \cdot C_i^{\text{base}} + \Delta_{\text{bw}}^{\text{trans}}$ |
| $S_{\text{tick}},\ S_{\text{pf}}$ | 内核调度时钟周期（`tick()` 检流粒度）与 Prefill 当前残余时间片上界 | $S_{\text{tick}} \le 1\text{ ms},\ S_{\text{pf}} \le 4\text{ ms}$ |
| $\Delta_{\text{preempt}}$ | 最坏抢占建立延迟：$\Delta_{\text{preempt}} = \Delta_{\text{ipi}} + \Delta_{\text{kern\_np}} + C_{\text{bpf}}^{\max}$ | 确定性微秒级常量（见定理 3） |
| $C_{\text{ctx}}$ | 单次硬件上下文切换开销（含寄存器与调度器记账） | 确定性微秒级常量 |
| $D_{\max}$ | Bounded-Chain PIP 最大优先级继承传递链深度 | 硬常量 $D_{\max} = 8$ |
| $L_{\text{cs}}^{\max},\ Q_L,\ K_{\text{acq},i}$ | 受管锁单次最坏持锁时长、锁上同/高优竞争等待者数、任务 $\tau_i$ 单作业获锁次数 | $L_{\text{cs}}^{\max} \in [5, 100]\,\mu\text{s},\ Q_L \ge 0,\ K_{\text{acq},i} \ge 0$ |
| $B_d,\ W_{\text{aps}}$ | 域 $d$ 的 APS 保障算力占比（$B_d = \text{aps\_share\_permille}[d]/1000$）与滑动窗口长度 | $\sum_{d=0}^{3} B_d = 1,\ B_0 < 1,\ W_{\text{aps}} = 50\text{ ms}$ |
| $S_{\text{rescue}},\ N_{\text{res}}^{\max}$ | 防饥饿救济单次受限时间片、单窗口全局救援并发配额上限 | 默认 $S_{\text{rescue}} = 1\text{ ms},\ N_{\text{res}}^{\max} \le M$ |

#### 2.3.2 引理 1（带宽令牌桶稳态与过渡期受控膨胀界）

> **引理 1**：设某 LLC 域内共包含 $M_{\text{llc}}$ 个逻辑核。当存在活跃 Tier-0 或 Tier-1 任务（即压力指数 $P_{\text{load}} = 2 N_{\text{rt}} + N_{\text{dec}} > 0$）且带宽令牌桶进入节流态 `NEURO_BW_THROTTLED` 时，至多允许 $K_{\text{pf}}^{\text{throt}}$ 个 Prefill 线程并发执行。考虑最坏冷启动突发情形（此前无 RT/Decode 活跃，桶处于 `NORMAL` 且最多有 $M_{\text{llc}}$ 个核运行 Prefill），内核 `.tick()` 周期检测下水位并置零 `p->scx.slice = 0` 提前驱逐超额 Prefill，故过渡期最坏持续时长为 $\tau_{\text{trans}} = \min(S_{\text{tick}},\ S_{\text{pf}})$。由此，同 LLC 域内任意 Tier-0/1 任务的微架构访存膨胀满足**稳态受控上界 + 有界过渡期附加项**：
> $$\alpha_{\text{neuro}} \le 1 + \kappa_{\text{bw}} \cdot K_{\text{pf}}^{\text{throt}} \ll 1 + \kappa_{\text{bw}} \cdot M_{\text{llc}} = \alpha_{\text{unbounded}}$$
> $$C_i^{\text{eff}} \le \alpha_{\text{neuro}} \cdot C_i^{\text{base}} + \Delta_{\text{bw}}^{\text{trans}}, \quad \text{其中 } \Delta_{\text{bw}}^{\text{trans}} = \kappa_{\text{bw}} \cdot \max\big(0,\ M_{\text{llc}} - K_{\text{pf}}^{\text{throt}}\big) \cdot \min\big(C_i^{\text{base}},\ S_{\text{tick}},\ S_{\text{pf}}\big)$$
> 当持续高压使令牌桶已处于稳态 `NEURO_BW_THROTTLED` 时，$\Delta_{\text{bw}}^{\text{trans}} = 0$。当配置 $K_{\text{pf}}^{\text{throt}} = 1$（或极严苛实时模式 $0$）且 $\kappa_{\text{bw}} \approx 0.15\text{--}0.25$ 时，稳态访存膨胀收敛在 $1.0\times\text{--}1.25\times$ 以内，消除了通用调度器下 $M_{\text{llc}}$ 核满载 Prefill 导致的 $3\times\text{--}5\times$ 内存总线崩溃。

#### 2.3.3 引理 2（有界链 PIP 阻塞时间上界 $B_i^{\text{pip}}$）

> **引理 2**：假设系统内受管共享锁的资源依赖图无静态死锁环路（任何动态环路在运行时由第 4 节检环算法即刻截断并返回 `-EDEADLK`）、单次临界区最坏有效持锁时长有界 $L_{\text{cs}}^{\max}$，且**受准入应用的实际嵌套传递链深度满足 $k \le D_{\max} = 8$**（若恶意/非准入应用构造深度 $> 8$ 的非法嵌套链，第 8 跳将被安全截断并置位 `NEURO_LF_DEPTH_CAPPED` 告警，不纳入本硬实时准入边界）。设任务 $\tau_i \in \Gamma_0 \cup \Gamma_1$ 单次作业至多申请 $K_{\text{acq},i}$ 次受管锁，且每次申请的共享锁上最多存在 $Q_L$ 个优先级不低于 $\tau_i$ 的先到同/高优竞争等待者，则 $\tau_i$ 承受的最坏锁阻塞上界为：
> $$B_i^{\text{pip}} \le K_{\text{acq},i} \cdot \left[ D_{\max} \cdot \Big( L_{\text{cs}}^{\max} + \Delta_{\text{preempt}} + 2 C_{\text{ctx}} \Big) + Q_L \cdot \Big( L_{\text{cs}}^{\max} + 2 C_{\text{ctx}} \Big) \right]$$
> 特例（单次锁申请 $K_{\text{acq},i} = 1$ 且无同/高优队列叠加 $Q_L = 0$，典型单关键任务竞争共享锁场景）退化为：$B_i^{\text{pip,single}} \le D_{\max} \cdot (L_{\text{cs}}^{\max} + \Delta_{\text{preempt}} + 2 C_{\text{ctx}})$。
>
> **证明**：考察 $\tau_i$ 某次阻塞于受管锁 $L_1$。
> 1. **低优先级持锁链阻塞**：若锁 $L_1$ 由低优先级链 $\tau^{(1)} \to L_2 \to \dots \to L_k \to \tau^{(k)}$（$1 \le k \le D_{\max}$）持有，阻塞瞬间协议在 $O(D_{\max})$ 内完成链上 `pip_prio` 与 Partition Inheritance 计费域向上传播，并向链尾持锁者 $\tau^{(k)}$ 所在核触发 `SCX_KICK_PREEMPT`。因同时继承了等待者的高优 APS 域预算，$\tau^{(k)}$ 既不会被中等优先级任务抢占，也不会因自身低优域超支被 APS 压制；经至多 $\Delta_{\text{preempt}} + C_{\text{ctx}}$ 上核、执行至多 $L_{\text{cs}}^{\max}$ 释放 $L_k$ 并经 $C_{\text{ctx}}$ 交接至 $\tau^{(k-1)}$。对长度 $k \le D_{\max}$ 归纳累加得至多 $D_{\max} \cdot (L_{\text{cs}}^{\max} + \Delta_{\text{preempt}} + 2 C_{\text{ctx}})$。
> 2. **同/高优先级等待队列叠加**：在锁等待队列按优先级 + FIFO 出队规则下，先于 $\tau_i$ 到达的至多 $Q_L$ 个优先级 $\ge P_{\text{eff}}(\tau_i)$ 的竞争者每人至多持锁 $L_{\text{cs}}^{\max}$ 并引入 $2 C_{\text{ctx}}$ 切换与移交开销，总计至多 $Q_L \cdot (L_{\text{cs}}^{\max} + 2 C_{\text{ctx}})$。
> 3. 对单作业至多 $K_{\text{acq},i}$ 次独立锁申请求和即得上界。证毕。 $\blacksquare$

#### 2.3.4 定理 1（Tier-0 `RT_CRITICAL` 确定性 WCRT 上界：单核精确 RTA 与多核 Carry-in 安全包络）

> **定理 1**：设 Tier-0 任务集 $\Gamma_0$ 满足 APS 准入条件 $\sum_{\tau_j \in \Gamma_0} \frac{\tilde{C}_j}{T_j} \le B_0 \cdot M$（其中 $\tilde{C}_j = C_j^{\text{eff}} + 2 C_{\text{ctx}}$，$C_j^{\text{eff}}$ 已按引理 1 计入稳态及过渡期微架构膨胀），且任务 $\tau_i \in \Gamma_0$ 调度于容量为 $m_0$ 核（$1 \le m_0 \le M$）的亲和核集合上。因系统保证常规低域上限与防饥饿救济优先级 `P_RESCUE_PRIO = 880 < 900 = P_base(Tier-0)`，且满足准入条件的 Tier-0 永不触发 `APS_OVER_BUDGET`，记 $\text{hep}_0(i) = \text{hp}_0(i) \cup \text{ep}_0(i)$（不含 $\tau_i$ 自身）：
>
> - **情形 A（分区/单核亲和精确 RTA，$m_0 = 1$）**：不存在多核 Carry-in 作业，$\tau_i$ 的最坏响应时间 $R_i^{(0)}$ 为如下单调不动点方程的最小正不动点：
>   $$R_i^{(0)} = C_i^{\text{eff}} + \Delta_{\text{preempt}} + 2 C_{\text{ctx}} + B_i^{\text{pip}} + \sum_{j \in \text{hep}_0(i)} \left\lceil \frac{R_i^{(0)} + J_j}{T_j} \right\rceil \tilde{C}_j$$
> - **情形 B（全局/多核集群调度，$m_0 > 1$，含经典 $(m_0 - 1)$-Carry-in 安全包络）**：在长度为 $L$ 的问题窗口内，对任意干扰任务 $\tau_j \in \text{hep}_0(i)$ 定义无 Carry-in 干扰与含 1 个左边界 Carry-in 作业的干扰（带窗口截断）：
>   $$I_j^{\text{nc}}(L) = \min\left( \left\lceil \frac{L + J_j}{T_j} \right\rceil \tilde{C}_j,\ L \right), \quad I_j^{\text{ci}}(L) = \min\left( \left( \left\lfloor \frac{L + J_j + R_j^{(0)} - \tilde{C}_j}{T_j} \right\rfloor + 1 \right) \tilde{C}_j,\ L \right)$$
>   由于在 $m_0$ 个处理器上跨越问题窗口左边界的 Carry-in 作业至多来自 $m_0 - 1$ 个不同任务（Baruah 2007 / Bertogna & Cirinei 2007），记 $\Delta_{\text{ci},0}^{(m_0 - 1)}(L)$ 为集合 $\{I_j^{\text{ci}}(L) - I_j^{\text{nc}}(L) \mid j \in \text{hep}_0(i)\}$ 中最大的前 $\min(m_0 - 1,\ |\text{hep}_0(i)|)$ 项之和，则 $\tau_i$ 的最坏响应时间严格满足以下单调不动点上界：
>   $$R_i^{(0)} \le C_i^{\text{eff}} + \Delta_{\text{preempt}} + 2 C_{\text{ctx}} + B_i^{\text{pip}} + \left\lfloor \frac{1}{m_0} \left( \sum_{j \in \text{hep}_0(i)} I_j^{\text{nc}}\big(R_i^{(0)}\big) + \Delta_{\text{ci},0}^{(m_0 - 1)}\big(R_i^{(0)}\big) \right) \right\rfloor$$
>   （注：当 $m_0 = 1$ 时 $m_0 - 1 = 0 \implies \Delta_{\text{ci},0}^{(0)} = 0$，自动严格退化为情形 A。）
>
> **证明**：
> 1. 考察 $\tau_i$ 从释放时刻 $t_r$ 至完成时刻 $t_f = t_r + R_i^{(0)}$ 的问题窗口 $[t_r, t_f]$。因 Tier-0 域未超支 APS 预算，且所有非 PIP 低域任务优先级 $\le 880 < 900 \le P_{\text{eff}}(\tau_i)$，低域任务对 $\tau_i$ 的全部干扰仅限于：(a) 释放瞬间内核非抢占与 IPI 建立延迟 $\Delta_{\text{preempt}} + 2 C_{\text{ctx}}$；(b) 受管锁阻塞 $B_i^{\text{pip}}$（引理 2）；(c) 已计入 $C_i^{\text{eff}}$ 的微架构稳态与过渡期膨胀（引理 1）。
> 2. 其余能阻塞 $\tau_i$ 执行的必为 $\text{hep}_0(i)$ 中的同/高优先级 Tier-0 任务。按多核实时调度必要条件，仅当全部 $m_0$ 个核同时被其他任务占满时 $\tau_i$ 才被迫等待；在 $[t_r, t_f]$ 上，最多有 $m_0 - 1$ 个任务可携带跨越 $t_r$ 的 Carry-in 作业进入窗口，各自贡献至多 $I_j^{\text{ci}}(R_i^{(0)})$，其余任务至多贡献 $I_j^{\text{nc}}(R_i^{(0)})$，总干扰核时均摊至 $m_0$ 核即得 $\lfloor \frac{1}{m_0}(\sum I_j^{\text{nc}} + \Delta_{\text{ci},0}^{(m_0-1)}) \rfloor$。
> 3. 当 Tier-0 总利用率 $\sum_{j \in \Gamma_0} \tilde{C}_j / T_j < m_0$ 时，右端单调非减算子 $\Phi_0(R)$ 从初值 $R^{(0,0)} = C_i^{\text{eff}} + \Delta_{\text{preempt}} + 2 C_{\text{ctx}} + B_i^{\text{pip}}$ 出发有限步迭代必收敛于最小正不动点 $R_i^{(0)}$；若 $R_i^{(0)} \le D_i$，硬实时截止期 100% 确定性可满足。证毕。 $\blacksquare$

#### 2.3.5 定理 2（Tier-1 `AI_DECODE` 确定性 TPOT 响应上界）

> **定理 2**：考察 $M$ 核混部系统中运行的任意 Tier-1 LLM Decode 任务 $\tau_i \in \Gamma_1$，记 $\tilde{C}_k^{\text{dec}} = C_k^{\text{dec,eff}} + 2 C_{\text{ctx}}$（已按引理 1 计入稳态及过渡期微架构膨胀）。假设满足以下两条 **完备准入前提**：
> - **(A1) Tier-1 域预算准入**：$U_1^{\text{eff}} = \frac{1}{M} \sum_{k \in \Gamma_1} \frac{\tilde{C}_k^{\text{dec}}}{T_k} \le B_1$（确保 Tier-1 自身在正常负载下不触发 `APS_OVER_BUDGET`，从而不会在 `dispatch()` 中被低域 BE 凭 APS 法则 B 抢先夺回 CPU）；
> - **(A2) 系统高优总容量收缩条件**：$B_0 + U_1^{\text{eff}} + \frac{\mathcal{Q}_{\text{res}}}{M \cdot W_{\text{aps}}} < 1$（其中 $\mathcal{Q}_{\text{res}} = N_{\text{res}}^{\max} \cdot S_{\text{rescue}}$ 为单窗口最大救援核时）。
>
> 在 QNX APS 域预算保护、受控防饥饿救援配额与每 LLC 带宽令牌桶压制（引理 1）三重约束下，$\tau_i$ 单步 Token 生成的最坏响应时间（即 **确定性 TPOT 上界**）$R_i^{(1)}$ 满足含 $(M - 1)$-Carry-in 的单调不动点上界：
> $$R_i^{(1)} \le C_i^{\text{dec,eff}} + \Delta_{\text{preempt}} + 2 C_{\text{ctx}} + B_i^{\text{pip}} + \left\lfloor \frac{1}{M} \left[ \mathcal{W}_0\big(R_i^{(1)}\big) + \mathcal{W}_{\text{res}}\big(R_i^{(1)}\big) + \sum_{k \in \text{hep}_1(i)} I_{1,k}^{\text{nc}}\big(R_i^{(1)}\big) + \Delta_{\text{ci},1}^{(M - 1)}\big(R_i^{(1)}\big) \right] \right\rfloor$$
> 其中，任意长度为 $t$ 的时间区间内：
> - Tier-0 实时域最多消耗的受保护核时包络为：$\mathcal{W}_0(t) \le \min\Big( B_0 \cdot M \cdot t + 2 B_0 \cdot M \cdot W_{\text{aps}},\ \sum_{j \in \Gamma_0} I_{0,j}^{\text{ci}}(t) \Big)$（前项为任意跨窗口对齐的保守线性包络，后项为合法准入任务集紧缩包络）；
> - 防饥饿救援通道最多消耗核时包络为：$\mathcal{W}_{\text{res}}(t) \le \left( \left\lfloor \frac{t}{W_{\text{aps}}} \right\rfloor + 2 \right) \cdot \min\big( (B_2 + B_3) \cdot M \cdot W_{\text{aps}},\ \mathcal{Q}_{\text{res}} \big)$；
> - $\Delta_{\text{ci},1}^{(M - 1)}(t)$ 为 $\text{hep}_1(i)$ 中至多 $M - 1$ 个同/高优 Decode 任务的 Carry-in 干扰增量之和（定义同定理 1）；
> - 常规 Tier-2 Prefill 与 Tier-3 BE 在前提 (A1) 下处于更低 DSQ 消费序位，除单次抢占建立延迟 $\Delta_{\text{preempt}}$ 与受限 PIP 阻塞 $B_i^{\text{pip}}$ 外，**对 Decode 排队时间零额外贡献**。
>
> **推论（P99 / P99.9 尾延迟确定性收敛）**：在前提 (A1) 与 (A2) 同时成立时，右端算子斜率严格小于 $1$，不动点迭代必在有限步内收敛于有限上界 $R_i^{(1)} < \infty$。无论后端混部多少 Prefill 与 BE 流氓任务，LLM Decode 的 P99/P99.9 TPOT 尾延迟均被严格钳制在确定性包络 $R_i^{(1)}$ 之内，彻底消除“长尾爆炸”。 $\blacksquare$

#### 2.3.6 定理 3（BPF Verifier 与调度器自身复杂度确定性上界）

> **定理 3**：NeuroSched-RT 所有内核态 `sched_ext` 回调的时间复杂度与指令路径数均严格静态有界：
> - `select_cpu()`：$O(1)$（先试探原核，再查同 LLC 空闲位图或调用 `scx_bpf_pick_idle_cpu()`，无变长循环）；
> - `enqueue()`：$O(1)$（纯整数老化、APS 掩码检查、带宽桶惰性补充与 `vtime_key` 编码，无任何循环）；
> - `dispatch()`：$O(N_{\text{dsq}} + N_{\text{steal}})$，其中固定 DSQ 层级 $N_{\text{dsq}} = 5$，跨 LLC 窃取探测上限 $N_{\text{steal}} = 4$，总计常量级；
> - `neuro_pip_boost_chain()` / `neuro_pip_recalc_owner()`：$O(D_{\max})$，硬上限 $D_{\max} = 8$（`#pragma unroll` / `bpf_for`）。
>
> 由此可得调度器热路径单次执行最坏开销 $C_{\text{bpf}}^{\max} = O(D_{\max}) < 2\,\mu\text{s}$，且全路径 BPF 指令数静态严格远低于 Linux BPF Verifier 的 `BPF_COMPLEXITY_LIMIT_INSNS`（1,000,000 条校验指令），保证可静态通过校验并支撑定理 1/2 中 $\Delta_{\text{preempt}}$ 的确定性常数假设。 $\blacksquare$

---

## 3. 整数定点化防饥饿老化公式与 QNX APS 域预算保护

### 3.1 零浮点 64 位整数定点化防饥饿老化算法

鉴于 Linux eBPF 字节码严禁任何浮点指令（`float`/`double`），且 64 位整数变量除法指令代价高并存在除零校验风险，NeuroSched-RT 全部算术逻辑采用 **Q10 定点（乘数缩放 $2^{10} = 1024$）与 2 的幂位移（`>> 20` 近似纳秒转毫秒，$2^{20}\text{ ns} = 1.048576\text{ ms}$）**，并在双轨（eBPF C / C++20 / Rust）保持 bit-for-bit 完全一致。

#### 3.1.1 精确整数计算步骤

给定当前单调时钟 `now_ns`、任务上下文 `t`（所属域 `d = t->tier & 3`）与全局配置 `cfg`：

1. **安全等待时长（防多核时钟微小回退导致的无符号下溢）**：
   $$\text{wait\_ns} = \begin{cases} \text{now\_ns} - t.\text{ready\_since\_ns}, & \text{if } \text{now\_ns} > t.\text{ready\_since\_ns} \\ 0, & \text{otherwise} \end{cases}$$
   $$\text{w\_ms} = \min\big(\text{wait\_ns} \gg 20,\ 65535\text{ULL}\big)$$
   *溢出检查*：$\text{w\_ms} \le 65535$（覆盖约 $68.7$ 秒连续等待），`age_rate_q10[d]` $\le 65535$，乘积 $< 2^{32} \ll 2^{64}$，绝对零溢出。

2. **老化增益（Aging Boost）**：
   $$\text{age\_boost} = \min\Big( \big(\text{w\_ms} \times \text{cfg.age\_rate\_q10}[d]\big) \gg 10,\ \text{cfg.max\_age\_boost}[d] \Big)$$

3. **债务自然半衰（Debt Exponential Decay，纯右移实现）**：
   当任务在非运行态经历的时间 `idle_ns = (now_ns > t->last_run_at_ns) ? (now_ns - t->last_run_at_ns) : 0` 超过衰减周期 `2^24 ns`（`16.777 ms`）时：
   $$\text{decay\_steps} = \min\big(\text{idle\_ns} \gg 24,\ 16\text{ULL}\big)$$
   $$t.\text{debt\_ns} \leftarrow t.\text{debt\_ns} \gg \text{decay\_steps}$$

4. **流氓任务债务惩罚（Debt Penalty）**：
   $$\text{d\_ms} = \min\big(t.\text{debt\_ns} \gg 20,\ 65535\text{ULL}\big)$$
   $$\text{debt\_pen} = \min\Big( \big(\text{d\_ms} \times \text{cfg.debt\_pen\_q10}[d]\big) \gg 10,\ \text{cfg.max\_debt\_pen}[d] \Big)$$

5. **饱和加减合成基础有效优先级（杜绝下溢与越界）**：
   $$\text{raw} = t.\text{base\_prio} + \text{age\_boost}$$
   $$\text{eff\_base} = \begin{cases} \max\big(\text{raw} - \text{debt\_pen},\ \text{cfg.prio\_floor}[d]\big), & \text{if } \text{raw} > \text{debt\_pen} \\ \text{cfg.prio\_floor}[d], & \text{otherwise} \end{cases}$$
   $$\text{eff\_base} = \min\big(\text{eff\_base},\ \text{cfg.prio\_ceil}[d]\big)$$

6. **防饥饿逃逸判定（Starvation Rescue）**：
   若 $d \in \{1, 2, 3\}$ 且 $\text{wait\_ns} \ge \text{cfg.starve\_thresh\_ns}[d]$ 且 $t.\text{debt\_ns} == 0$：
   - 置位 `t->flags |= NEURO_TF_STARVATION_RESCUE`；
   - `eff_aged = max(eff_base, cfg.rescue_prio)`（其中 `cfg.rescue_prio = 880 < 900`）。
   否则清除 `NEURO_TF_STARVATION_RESCUE`，`eff_aged = eff_base`。

7. **叠加 Bounded-Chain PIP 继承优先级**：
   $$t.\text{eff\_prio} = \min\Big(\max\big(\text{eff\_aged},\ t.\text{pip\_prio}\big),\ 1023\Big)$$

#### 3.1.2 数值行为示例验算（确保直观可控）

- **Tier-3 (`BEST_EFFORT`) 守规任务**（`base=150`, `age_rate_q10=2048` 即 ~2点/ms, `ceil=380`, `starve_thresh=80 ms`）：
  - 刚入队：`eff_prio = 150`；
  - 等待 40 ms：`w_ms = 38`, `age_boost = (38 * 2048) >> 10 = 76`，`eff_prio = 226`（同域内优先于新到达的 BE 任务）；
  - 等待 80 ms：触达防饥饿红线，`NEURO_TF_STARVATION_RESCUE` 置位，`eff_prio` 跃升至 `880` 并进入 `NEURO_DSQ_RESCUE` 获得 `1 ms` 救济时间片（同时严格不干扰 `900` 以上的 Tier-0 实时任务）。
- **Tier-2 (`AI_PREFILL`) 流氓超支任务**（`base=400`, `debt_pen_q10=4096` 即 ~4点/ms, `floor=250`）：
  - 单窗口超支配额累计 `debt_ns = 32 ms`：`d_ms = 30`, `debt_pen = min((30 * 4096) >> 10, 150) = 120`；
  - `eff_prio` 直接被压低至 `400 - 120 = 280`，无法触发饥饿救济（`debt_ns != 0`），且下次时间片减半强制高频让出 CPU。

### 3.2 QNX APS（Adaptive Partitioning Scheduler）域预算保护机制

借鉴 QNX Neutrino 微内核的自适应分区调度（APS）思想，NeuroSched-RT 在 $W_{\text{aps}} = 50\text{ ms}$ 滑动窗口内维护全局域账本 `struct neuro_aps_domain_state`：

1. **预算预计算（热路径零除法）**：
   系统初始化时按总核数 $M$ 与千分比 `aps_share_permille[d]`（默认 `[250, 400, 250, 100]`）预计算各域单窗口保障核时：
   $$\text{domain\_budget\_ns}[d] = \frac{M \cdot W_{\text{aps}} \cdot \text{aps\_share\_permille}[d]}{1000}$$
   例如 $M = 8$ 核、$W_{\text{aps}} = 50\text{ ms}$（总核时 $400\text{ ms}$）时，4 个域保障预算分别为：$100\text{ ms}$ (RT)、$160\text{ ms}$ (Decode)、$100\text{ ms}$ (Prefill)、$40\text{ ms}$ (BE)。

2. **无锁窗口滚动（O(1) CAS Epoch Advance）**：
   任意核在 `stopping()` / `tick()` 时检查 `now_ns - aps.win_start_ns >= cfg.aps_window_ns`；若成立，通过单次原子 CAS 推进 `aps.win_start_ns` 与 `aps.aps_epoch++`，重置 `aps.used_ns[0..3] = 0` 与 `aps.over_budget_mask = 0`。任务本地记录 `t->aps_epoch`，发现 epoch 变更时惰性清零 `t->win_runtime_ns = 0`。

3. **三大 QNX APS 运行法则**：
   - **法则 A（Work-Conserving 空闲算力自由借用）**：当系统中没有其他“有就绪任务且尚有剩余保障预算（`used_ns[d'] < domain_budget_ns[d']`）”的域时，任何域即便已用尽自身保障预算，仍可借用全部空闲核全速运行，确保低负载/纯 Prefill 阶段 100% 利用多核算力。
   - **法则 B（拥塞态保障预算硬隔离）**：一旦某高域 $d_{\text{hi}}$ 达到 `used_ns[d_hi] >= domain_budget_ns[d_hi]`（置位 `over_budget_mask |= (1u << d_hi)`），而某低域 $d_{\text{lo}}$ 存在就绪任务（`queued_cnt[d_lo] > 0`）且 `used_ns[d_lo] < domain_budget_ns[d_lo]`（即具备 `APS_GUARANTEED` 资格），则在 `dispatch()` 中优先放行 `APS_GUARANTEED` 域的任务进入执行，防止超载的高域将低域彻底饿死。
   - **法则 C（分层 APS Bankruptcy 软熔断与纯批处理防误杀语义）**：当任务 $\tau$ 结束本次执行片段 `delta_ns` 时，更新 `t->win_runtime_ns += delta_ns` 与全局 `aps.used_ns[billed_d] += delta_ns`（若处于 PIP 分区计费继承态，则记入等待者域 `billed_d`，见 4.2 节）。结合 QNX APS Critical Bankruptcy 原教旨，严格区分 **高优强占域** 与 **后台计算域**：
     1. **高优强占域（Tier-0 `RT_CRITICAL` & Tier-1 `AI_DECODE`）**：当且仅当同时满足 `(t->win_runtime_ns > cfg.task_quota_ns[d]) && (aps.over_budget_mask & (1u << d)) && other_domain_contending`（存在其他未超支域就绪竞争）时，触发 **Critical Bankruptcy 软熔断**，置位 `t->flags |= (NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT)` 并累计债务 $t.\text{debt\_ns} \leftarrow \min(t.\text{debt\_ns} + \text{delta\_ns},\ \text{cfg.max\_debt\_ns})$，时间片折半 `slice = max(slice >> 1, cfg.min_granularity_ns)`，并降级路由至低优通道（保留 Liveness Floor）抑制恶意洪峰；
     2. **吞吐计算域（Tier-2 `AI_PREFILL`）与批处理防误杀**：当系统无活跃高优（`P_load == 0`，如纯 `batch` 场景）时，Prefill 超越自身 25% 份额属于法则 A 合法空闲借用；仅当 BE 具备 `APS_GUARANTEED` 时由法则 B（`dispatch()` 礼让 BE）保障其 10% 底线，**严禁将合法长突发 Prefill 判为 `NEURO_TF_BANKRUPT` 降级扔入 `DSQ_BE_FALLBACK` 队尾或砍半时间片**！仅当 Tier-2 单任务在同一窗口连续消耗超过恶意阈值 `2 * cfg.task_quota_ns[2]`（40 ms）且存在低域/高优域持续积压时，才累加温和 `debt_ns`（仍在 `DSQ_PREFILL_*` 内按不低于 `prio_floor[2]` 排队，维护批处理吞吐秩序与缓存局部性）；
     3. **反救援风暴守则（Anti-Rescue Storm）**：凡处于 `NEURO_TF_BANKRUPT`、`debt_ns > 0` 或本 APS 窗口内曾触发过破产熔断的流氓任务，**严禁进入 `NEURO_DSQ_RESCUE`**；守规任务每完成一次 `rescue_slice_ns` 执行后即刷新 `ready_since_ns`，且救援选核优先原核 `last_cpu` 或同 LLC 空闲核/运行破产流氓的核，杜绝无谓跨 LLC 抢占与救援迁移风暴。
   - **法则 D（Liveness Floor 防 Watchdog 误杀红线）**：与 Linux 全局 50 ms RT Throttling 的“一刀切硬挂起”不同，触发 Bankruptcy 软熔断的任务**严禁被永久拒绝调度**——即使处于惩罚态，仍保留最低活性保障（Liveness Floor，可经由 `DSQ_BE_FALLBACK` 保底推进），确保 $T_{\text{starve\_max}} \ll \text{timeout\_ms}$，杜绝内核 SCX Watchdog 误判死锁而强制卸载调度器。

### 3.3 定理 4（闭式零饥饿上界 $T_{\text{starve\_max}}$ 与防流氓超支证明）

> **定理 4（闭式零饥饿确定性上界）**：设系统满足 Tier-0 保障占比 $B_0 < 1$（默认 $B_0 = 0.25$）且目标域 $d \in \{1, 2, 3\}$ 保障占比 $B_d > 0$（默认 $B_3 = 0.10$）。设域 $d$ 内当前就绪任务总数为 $N_d$，全系统待救援守规任务总数为 $N_{\text{pend}} \le \sum_{k=1}^{3} N_k$，单 APS 窗口内救援通道配额上限为 $N_{\text{res}}^{\max} \ge 1$ 个时间片（每片 $S_{\text{rescue}}$），$S_{\max} = \max_k S_k$。则对域 $d$ 中任意守规就绪任务 $\tau$（`debt_ns == 0` 且未破产），其从进入就绪态至首次获得 CPU 执行的最坏等待时长 $T_{\text{starve\_max}}(d)$ 满足以下**完全显式闭式上界**：
> $$T_{\text{starve\_max}}(d) \le \min\Big(\ T_{\text{starve\_max}}^{(1)}(d),\quad T_{\text{starve\_max}}^{(2)}(d)\ \Big)$$
> 其中：
> - **第一闭式上界（防饥饿逃逸通道，含并发配额批次效应）**：
>   $$T_{\text{starve\_max}}^{(1)}(d) = T_{\text{starve\_thresh}}[d] + \left\lfloor \frac{\max(0,\ N_{\text{pend}} - 1)}{N_{\text{res}}^{\max}} \right\rfloor \cdot W_{\text{aps}} + \frac{1}{1 - B_0} \left( S_{\max} + \frac{\big(N_{\text{res}}^{\max} - 1\big) \cdot S_{\text{rescue}}}{M} + 2 B_0 \cdot W_{\text{aps}} \right)$$
> - **第二闭式上界（QNX APS 域保障预算底线，独立于救援通道）**：
>   $$T_{\text{starve\_max}}^{(2)}(d) = \left( 1 + \left\lceil \frac{N_d \cdot S_d}{B_d \cdot M \cdot W_{\text{aps}}} \right\rceil \right) \cdot W_{\text{aps}}$$
>
> **证明**：
> 1. **第一闭式上界证明**：当守规任务 $\tau$ 等待达红线 $T_{\text{starve\_thresh}}[d]$ 时进入反饥饿待救援序列（按 `ready_since_ns` 严格 FIFO 排序）。
>    - *批次排队项*：排在 $\tau$ 前面的守规待救援任务至多 $N_{\text{pend}} - 1$ 个；因单窗口配额放行 $N_{\text{res}}^{\max}$ 个救援任务，故 $\tau$ 至多等待 $K_{\text{batch}} = \lfloor \max(0, N_{\text{pend}} - 1) / N_{\text{res}}^{\max} \rfloor$ 个完整窗口即可进入当前活跃救援批次 `NEURO_DSQ_RESCUE`。
>    - *活跃批次内闭式求解*：设 $\tau$ 进入当前活跃救援批次后还需等待时长 $\Delta_{\text{act}}$ 方上核。在时长 $\Delta_{\text{act}}$ 内，$M$ 核总算力供给为 $M \cdot \Delta_{\text{act}}$；能阻挡 $\tau$ 的全部核时消耗严格不超过：(i) $M$ 核当前正在运行的残余时间片总和 $M \cdot S_{\max}$；(ii) 同批次排在 $\tau$ 前的至多 $N_{\text{res}}^{\max} - 1$ 个救援片 $(N_{\text{res}}^{\max} - 1) \cdot S_{\text{rescue}}$；(iii) Tier-0 在 $\Delta_{\text{act}}$ 内的保守 2-Window 线性核时包络 $B_0 \cdot M \cdot \Delta_{\text{act}} + 2 B_0 \cdot M \cdot W_{\text{aps}}$。由工作守恒必有：
>      $$M \cdot \Delta_{\text{act}} \le M \cdot S_{\max} + (N_{\text{res}}^{\max} - 1) \cdot S_{\text{rescue}} + B_0 \cdot M \cdot \Delta_{\text{act}} + 2 B_0 \cdot M \cdot W_{\text{aps}}$$
>      因 $1 - B_0 > 0$，移项除 $(1 - B_0) M$ 即直接消去自指变量，解得 $\Delta_{\text{act}} \le \frac{1}{1 - B_0}\left(S_{\max} + \frac{(N_{\text{res}}^{\max} - 1) S_{\text{rescue}}}{M} + 2 B_0 W_{\text{aps}}\right)$。三项相加即得 $T_{\text{starve\_max}}^{(1)}(d)$。
> 2. **第二闭式上界证明**：无论其他域如何满载攻击，在任意长度 $W_{\text{aps}}$ 的窗口内其余域耗尽 $(1 - B_d) M W_{\text{aps}}$ 后全部转入 `APS_OVER_BUDGET`，域 $d$ 凭借法则 B 强制夺回至少 $B_d M W_{\text{aps}}$ 核时；域内按 `vtime_key` 单调 FIFO + 老化推进，至多 $N_d$ 个同域任务在 $\lceil (N_d S_d)/(B_d M W_{\text{aps}}) \rceil$ 个完整窗口加上首窗口残余（至多 $1 \cdot W_{\text{aps}}$）内必服务到 $\tau$。
> 3. **数值量级与 Watchdog 安全性验证**：代入默认参数（$M=8, B_0=0.25, B_3=0.10, W_{\text{aps}}=50\text{ ms}, S_{\max}=4\text{ ms}, S_{\text{rescue}}=1\text{ ms}, N_{\text{res}}^{\max}=8$），单批次 BE 最坏等待 $T_{\text{starve\_max}}^{(1)}(3) \le 80 + 39.83 = 119.83\text{ ms} \ll 5000\text{ ms}$；即使 $N_3 = 168$ 个 BE 并发极限压测，$T_{\text{starve\_max}}^{(2)}(3) = 500\text{ ms} \ll 5000\text{ ms}$（`timeout_ms`），数学上彻底杜绝饥饿与 Watchdog 误杀。
> 4. **防流氓收敛性**：对恶意持续超支的高优流氓任务，触发 Bankruptcy 软熔断后失去 `NEURO_DSQ_RESCUE` 与 `APS_GUARANTEED` 资格、时间片折半、优先级跌至下限并降级，无法对其他域形成持续侵占。证毕。 $\blacksquare$

---

## 4. 有界链优先级继承协议（Bounded-Chain PIP）

### 4.1 AI 推理混部中的受管共享锁场景

在异构 AI 推理与实时服务混部中，四类核心共享锁极易引发跨 Tier 优先级反转：
1. `NEURO_LOCK_KV_CACHE (1)`：PagedAttention / KV-Cache Block Table 分配与驱逐互斥锁（Prefill 批量申请块时可能阻塞正在步进的 Decode 线程）；
2. `NEURO_LOCK_GPU_QUEUE (2)`：GPU Command Stream / NPU Submission Ring 互斥提交锁；
3. `NEURO_LOCK_IPC_RING (3)`：微内核式共享内存 RPC/IPC RingBuffer 锁（RT 控制线程与推理结果消费线程共享）；
4. `NEURO_LOCK_GENERIC (0)`：其他受管用户态/内核态互斥锁。

在 Linux 真机轨中，推理运行时/实时框架通过轻量级 BPF 协同钩子（`uprobe`/syscall helper 或 `futex` 追踪）向内核共享 Map `lock_ctx_map` 报告 `lock_acquire / lock_contend / lock_release`；在 C++20 仿真与 Rust 核心中直接调用同一套状态机函数，实现 1:1 精确验证。

### 4.2 关键不变式、分区计费继承与定长嵌套持锁结构

- **最大传递链深度硬约束**：`NEURO_PIP_MAX_DEPTH = 8`（直接服务于 BPF Verifier 有界循环与引理 2 的 WCRT 上界）。
- **QNX 风格分区计费继承（Partition Inheritance）与零破坏 64B 锁上下文位域**：
  - 当低优先级域（如 Tier-2/3）持锁者被高优先级域（Tier-0/1）等待者提升执行期间，协议不仅传递 `pip_prio`，还在 `owner->flags` 中置位 `NEURO_TF_PIP_BILLING` 并将等待者所属域编码写入 `(waiter->tier & 3) << NEURO_TF_PIP_TIER_SHIFT`。在 `stopping()` 结算 APS 预算时，该持锁者被代理执行期间消耗的 `delta_ns` 精确计入高优等待者所在域，防止低优服务端因自身域处于 `APS_OVER_BUDGET` 而卡死无法释放锁！
  - **零破坏 ABI 精准计费域恢复（响应红队 P0-06）**：为彻底杜绝嵌套释锁时“释放 RT 锁后仍持续盗刷 Tier-0 预算”的漏洞，**无需更改 64B `struct neuro_lock_ctx` 内存布局**，直接使用 `neuro_lock_ctx.flags` 空闲高位（`NEURO_LF_INHERITED_VALID = 1<<2`、`NEURO_LF_INHERITED_TIER_SHIFT = 8`、`NEURO_LF_INHERITED_TIER_MASK = 3<<8`）在每把锁上精确记录其最高优等待者的 `tier`！
- **无动态分配的嵌套解锁恢复与锁移交继承**：每个 `neuro_task_ctx` 内嵌固定数组 `uint32_t held_locks[NEURO_MAX_HELD_LOCKS]`（`NEURO_MAX_HELD_LOCKS = 8`）及计数 `held_lock_cnt`。
  1. 当任务释放某把锁时，固定 8 步有界循环重扫剩余已持有锁，**同步重算最高 `new_pip_prio` 与对应的 `best_tier`**，精准更新 `owner->flags` 中的 `NEURO_TF_PIP_TIER_MASK`（例如释放 RT 锁后剩余 Decode 锁立即将计费域从 Tier-0 精确回退为 Tier-1；若剩余锁均无等待者则清零 `NEURO_TF_PIP_BOOSTED | NEURO_TF_PIP_BILLING | NEURO_TF_PIP_TIER_MASK`）；
  2. 当锁移交给队列中的新持锁者 `next_owner` 时，若该锁仍存在其他等待者（`waiter_cnt > 0`），必须重算剩余等待者中的最高 `(rem_max_prio, rem_best_tier)` 写回锁上下文，并同步为 `next_owner` 激活 `pip_prio`、`NEURO_TF_PIP_BILLING` 与 `NEURO_TF_PIP_TIER_MASK`！

### 4.3 有界链传播、环路检测与嵌套解锁算法（BPF Verifier 兼容伪代码）

```c
/* 常量：严格编译期确定，满足 BPF Verifier 有界展开 */
#define NEURO_PIP_MAX_DEPTH    8
#define NEURO_MAX_HELD_LOCKS   8

/* 1. 阻塞发生时：有界链优先级继承传播 + O(D_max^2) 栈上环路检测 */
static __always_inline int neuro_pip_boost_chain(
    struct neuro_task_ctx *waiter,
    u32 target_lock_id,
    u64 now_ns)
{
    u32 cur_lock_id = target_lock_id;
    u16 boost_prio  = waiter->eff_prio;
    u8  boost_tier  = waiter->tier & 3U;
    u32 visited[NEURO_PIP_MAX_DEPTH] = {0};

    waiter->blocked_on_lock_id = target_lock_id;

    #pragma unroll
    for (u32 depth = 0; depth < NEURO_PIP_MAX_DEPTH; depth++) {
        struct neuro_lock_ctx *lctx = lookup_lock_ctx(cur_lock_id);
        if (!lctx)
            break;

        u8 cur_lock_tier = neuro_lock_get_inherited_tier(lctx);
        bool lock_valid  = (lctx->flags & NEURO_LF_INHERITED_VALID) != 0;
        if (boost_prio > lctx->inherited_prio ||
            (boost_prio == lctx->inherited_prio && (!lock_valid || boost_tier < cur_lock_tier))) {
            lctx->inherited_prio = boost_prio;
            lctx->top_waiter_pid = waiter->pid;
            neuro_lock_set_inherited_tier(lctx, boost_tier);
        }
        if ((u8)(depth + 1) > lctx->max_chain_depth_seen)
            lctx->max_chain_depth_seen = (u8)(depth + 1);

        u32 owner_pid = lctx->owner_pid;
        if (owner_pid == 0)
            break;

        /* 环路检测：检查是否回到起始 waiter 或已访问节点 (D_max=8, 最多36次比较) */
        if (owner_pid == waiter->pid) {
            lctx->flags |= NEURO_LF_DEADLOCK_DETECTED;
            return -EDEADLK;
        }
        bool cycle = false;
        #pragma unroll
        for (u32 j = 0; j < NEURO_PIP_MAX_DEPTH; j++) {
            if (j < depth && visited[j] == owner_pid) {
                cycle = true;
                break;
            }
        }
        if (cycle) {
            lctx->flags |= NEURO_LF_DEADLOCK_DETECTED;
            return -EDEADLK;
        }
        visited[depth] = owner_pid;

        struct neuro_task_ctx *owner = lookup_task_ctx_by_pid(owner_pid);
        if (!owner)
            break;

        if (boost_prio > owner->pip_prio ||
            (boost_prio == owner->pip_prio &&
             (!(owner->flags & NEURO_TF_PIP_BILLING) ||
              boost_tier < ((owner->flags & NEURO_TF_PIP_TIER_MASK) >> NEURO_TF_PIP_TIER_SHIFT)))) {
            owner->pip_prio = boost_prio;
            /* Partition Inheritance：将代理执行计费归属至高优等待者所在 APS 域 */
            owner->flags = (owner->flags & ~NEURO_TF_PIP_TIER_MASK)
                         | (((u32)boost_tier) << NEURO_TF_PIP_TIER_SHIFT)
                         | NEURO_TF_PIP_BILLING;
            __sync_fetch_and_add(&lctx->pip_boost_cnt, 1);
            neuro_recalc_eff_prio(owner, now_ns);

            /* 若 owner 当前就绪但未运行，标记提权重入队并向其所在核发送抢占 IPI */
            if (owner->state == NEURO_TS_QUEUED) {
                owner->flags |= NEURO_TF_PIP_BOOSTED;
                neuro_kick_cpu_preempt(owner->last_cpu);
            }
        }

        /* 到达链尾（owner 未阻塞在其他受管锁上）则提前退出 */
        if (owner->blocked_on_lock_id == 0)
            return 0;

        cur_lock_id = owner->blocked_on_lock_id;
    }

    /* 达到深度上限 D_max=8，安全截断并计数，保证 O(D_max) 硬上界 */
    stat_inc_pip_depth_capped();
    return 0;
}

/* 2. 锁释放时：移除锁并精确恢复嵌套持有剩余锁的最高 pip_prio 与 Partition Inheritance 计费域 */
static __always_inline void neuro_pip_on_unlock(
    struct neuro_task_ctx *owner,
    struct neuro_lock_ctx *released_lock,
    u64 now_ns)
{
    /* 从定长数组移除 released_lock->lock_id，同时扫描剩余锁重算 (max_pip, best_tier) */
    u16  new_pip_prio = 0;
    u8   best_tier    = owner->tier & 3U;
    bool has_billing  = false;
    u8   new_cnt      = 0;

    #pragma unroll
    for (u32 i = 0; i < NEURO_MAX_HELD_LOCKS; i++) {
        u32 lid = owner->held_locks[i];
        if (lid == 0)
            continue;
        if (lid == released_lock->lock_id) {
            owner->held_locks[i] = 0;
            continue;
        }
        new_cnt++;
        struct neuro_lock_ctx *other = lookup_lock_ctx(lid);
        if (!other || other->inherited_prio == 0)
            continue;
        u8 other_tier = neuro_lock_get_inherited_tier(other);
        bool other_valid = (other->flags & NEURO_LF_INHERITED_VALID) != 0;
        if (other->inherited_prio > new_pip_prio ||
            (other->inherited_prio == new_pip_prio && other_valid && (!has_billing || other_tier < best_tier))) {
            new_pip_prio = other->inherited_prio;
            if (other_valid) {
                best_tier   = other_tier;
                has_billing = true;
            }
        }
    }

    owner->held_lock_cnt = new_cnt;
    owner->pip_prio      = new_pip_prio;
    if (new_pip_prio == 0) {
        owner->flags &= ~(NEURO_TF_PIP_BOOSTED | NEURO_TF_PIP_BILLING | NEURO_TF_PIP_TIER_MASK);
    } else if (has_billing) {
        /* 精确回退计费域：例如释放 RT 锁后立即从 Tier-0 回退至剩余 Decode 锁的 Tier-1 */
        owner->flags = (owner->flags & ~NEURO_TF_PIP_TIER_MASK)
                     | (((u32)best_tier) << NEURO_TF_PIP_TIER_SHIFT)
                     | NEURO_TF_PIP_BILLING
                     | NEURO_TF_PIP_BOOSTED;
    } else {
        owner->flags &= ~(NEURO_TF_PIP_BILLING | NEURO_TF_PIP_TIER_MASK);
    }

    /* 更新释放锁的状态；若无等待者则同时清空 inherited_prio 与 NEURO_LF_INHERITED_* 位 */
    released_lock->owner_pid = 0;
    if (released_lock->waiter_cnt == 0) {
        released_lock->inherited_prio = 0;
        released_lock->top_waiter_pid = 0;
        released_lock->flags &= ~(NEURO_LF_INHERITED_VALID | NEURO_LF_INHERITED_TIER_MASK);
    }
    /* 注：移交给新 owner 时，须重算剩余等待者的 (rem_max_prio, rem_best_tier) 并同步激活其 PIP_BILLING */

    /* 立即重算解锁者有效优先级，若优先级回落且有更高优任务就绪则主动让出 */
    neuro_recalc_eff_prio(owner, now_ns);
}
```

---

## 5. 显存/Cache 带宽感知令牌桶（Memory/LLC Bandwidth-Aware Token Bucket）

### 5.1 物理抽象与整数单位定义

为在 CPU 调度层主动化解 Prefill 对 Decode/RT 的共享 LLC、DDR 内存通道及 PCIe/显存总线冲刷，NeuroSched-RT 为每个物理 LLC/NUMA 域维护一个独立的 64 字节对齐带宽令牌桶 `struct neuro_bw_bucket`。

- **逻辑令牌物理单位**：$1\text{ Token} \equiv 1\text{ KB}$ 等效内存/LLC 带宽访问信用（等价于 $1\text{ MB/s} \cdot \text{ms}$）。
- **核心容量与水位参数（每 LLC 域默认值）**：
  - 桶容量 `capacity` ($C_{\text{tok}}$)：`65,536` tokens（约 64 MB 突发访存吸收上限）；
  - 无压基准补充速率 `base_refill_per_ms` ($R_{\text{base}}$)：`16,384` tokens/ms（约 16 GB/s Prefill 满速带宽配额）；
  - 极高压兜底速率 `min_refill_per_ms` ($R_{\text{min}}$)：`1,024` tokens/ms（约 1 GB/s，防止 Prefill 零进展）；
  - 节流触发下水位 `throttle_low_wm` ($W_{\text{low}}$)：`8,192` tokens（$12.5\% \cdot C_{\text{tok}}$）；
  - 节流解除上水位 `unthrottle_high_wm` ($W_{\text{high}}$)：`24,576` tokens（$37.5\% \cdot C_{\text{tok}}$，提供 $25\%$ 迟滞带 Hysteresis，彻底消除水位临界震荡！）；
  - 默认单核 Prefill 消费权重 `bw_default_prefill_cost_per_ms` ($c_{\text{pf}}$)：`4,096` tokens/ms（约 4 GB/s/核）。

### 5.2 基于活跃 RT/Decode 压力水位的动态补充速率

定义 LLC 域 $l$ 的实时压力标量 $P_{\text{load}}(l)$：
$$P_{\text{load}}(l) = 2 \cdot \text{active\_rt\_cnt}(l) + \text{active\_decode\_cnt}(l)$$
其中 `active_rt_cnt` 与 `active_decode_cnt` 统计该 LLC 域中处于 `RUNNING` 或 `QUEUED` 状态的 Tier-0 与 Tier-1 任务数（Tier-0 权重为 2，体现硬实时更高敏感度）。

动态有效补充速率 $R_{\text{eff}}(P_{\text{load}})$ 采用 **全整数右移分段降档（零除法、零浮点）**：

| 压力等级 | 压力标量条件 $P_{\text{load}}$ | 动态补充速率公式 $R_{\text{eff}}$ | 默认数值 (tokens/ms) | 物理语义 |
| :---: | :---: | :--- | :---: | :--- |
| **Level 0（无压）** | $P_{\text{load}} == 0$ | $R_{\text{base}}$ | `16,384` (100%) | 无 RT/Decode 活跃，Prefill 满血全速吞吐 |
| **Level 1（轻压）** | $1 \le P_{\text{load}} \le 2$ | $R_{\text{base}} \gg 1$ | `8,192` (50%) | 少量 Decode/RT 运行，半速压制 Prefill 带宽 |
| **Level 2（中压）** | $3 \le P_{\text{load}} \le 5$ | $R_{\text{base}} \gg 2$ | `4,096` (25%) | 多路 Decode 并发，仅允许约 1 核等效 Prefill 稳态带宽 |
| **Level 3（高压）** | $P_{\text{load}} \ge 6$ | $\max(R_{\text{base}} \gg 4,\ R_{\text{min}})$ | `1,024` (6.25%) | 极高 RT/Decode 并发，强制冻结 Prefill 突发并保护 TPOT |

**惰性令牌补充（Lazy Refill，无需额外高精度定时器中断）与扣减公式**：
- 补充（在 `enqueue()` / `dispatch()` / `tick()` / `stopping()` 时触发）：
  $$\Delta t = \min\big(\text{now\_ns} - b.\text{last\_refill\_ns},\ 10^9\text{ULL}\big)$$
  $$\text{add\_tok} = \big(\Delta t \times R_{\text{eff}}\big) \gg 20$$
  若 $\text{add\_tok} > 0$，原子更新 `b.tokens = min(b.capacity, b.tokens + add_tok)` 并推进 `b.last_refill_ns = now_ns`。
- 扣减（当 Tier-2 Prefill 任务运行片段 `delta_ns` 结算时触发）：
  $$\text{cost} = \big(\min(\text{delta\_ns},\ 10^8\text{ULL}) \times t.\text{bw\_weight\_per\_ms}\big) \gg 20$$
  饱和扣减：`b.tokens = (b.tokens > cost) ? (b.tokens - cost) : 0`。
  *溢出验证*：$10^9 \times 16384 \approx 1.6 \times 10^{13} \ll 2^{64}$，绝对零溢出。

### 5.3 节流状态转移（至 `DSQ_PREFILL_THROTTLED`）与主动唤醒策略

```mermaid
stateDiagram-v2
    [*] --> NEURO_BW_NORMAL
    NEURO_BW_NORMAL --> NEURO_BW_THROTTLED : "tokens <= throttle_low_wm 且 P_load > 0"
    NEURO_BW_THROTTLED --> NEURO_BW_NORMAL : "tokens >= unthrottle_high_wm 或 P_load == 0"
```

1. **进入节流态（`NEURO_BW_NORMAL` $\to$ `NEURO_BW_THROTTLED`）**：
   - 条件：`b.tokens <= b.throttle_low_wm && P_load > 0`。
   - 动作：
     - 原子置位 `b.bw_state = NEURO_BW_THROTTLED`，记录 `b.last_throttle_ts_ns = now_ns` 与 `b.throttle_enter_cnt++`；
     - 此后所有进入 `enqueue()` 的常规 Tier-2 Prefill 任务全部路由至隔离队列 `NEURO_DSQ_PREFILL_THROTTLED(llc)`，分配缩短的节流时间片 `prefill_throttled_slice_ns = 1.5 ms`；
     - 在 `dispatch()` 消费 `NEURO_DSQ_PREFILL_THROTTLED(llc)` 前强制检查并发门控：仅当 `b.active_prefill_cnt < b.max_throttled_conc`（默认 `1` 核）或任务处于 `APS_GUARANTEED`/`NEURO_TF_STARVATION_RESCUE` 时才允许出队，从而直接锁死引理 1 中的访存膨胀系数 $\alpha_{\text{neuro}}$！
2. **解除节流与主动唤醒（`NEURO_BW_THROTTLED` $\to$ `NEURO_BW_NORMAL`）**：
   - 条件：惰性补充后 `b.tokens >= b.unthrottle_high_wm`，或本 LLC 域内活跃 RT/Decode 全部退场（$P_{\text{load}} == 0$，即时释放算力以保证 Work-Conserving 高吞吐！）。
   - 动作：
     - 原子切换 `b.bw_state = NEURO_BW_NORMAL`，累加 `b.throttle_duration_ns += (now_ns - b.last_throttle_ts_ns)`；
     - 检查 `scx_bpf_dsq_nr_queued(NEURO_DSQ_PREFILL_THROTTLED(llc)) > 0`：若队列非空，探测本 LLC 域空闲 CPU（`scx_bpf_pick_idle_cpu`），最多唤醒 `min(queued, 2)` 个空闲核执行 `scx_bpf_kick_cpu(idle_cpu, SCX_KICK_IDLE)`，瞬时将积压的 Prefill 恢复至全核并行执行，兼顾 TTFT 与总吞吐！

---

## 6. 无锁每核队列、DSQ 拓扑架构与防乒乓跨核负载均衡

### 6.1 无锁每核上下文与分层 `sched_ext` DSQ 拓扑

NeuroSched-RT 遵循 **“热路径无全局锁、每核 Cache-Line 隔离、按 LLC 分片共享 DSQ”** 的微内核高并发设计：
- 每个 CPU 拥有 64 字节对齐的 `struct neuro_cpu_ctx`（映射至 `BPF_MAP_TYPE_PERCPU_ARRAY`），记录本核当前任务、活跃负载与本地统计，彻底杜绝多核 False Sharing（伪共享）；
- 所有用户自定义 `sched_ext` DSQ ID 严格遵循 Linux 6.12+ 规范：最高位（bit 63）必须为 `0`（`< (1ULL << 63)`），且在可睡眠回调 `init()` 中通过 `scx_bpf_create_dsq(dsq_id, numa_node)` 创建。

#### DSQ ID 枚举规范（支持多 LLC 分片，单 LLC 时 `llc_id = 0`）

| 逻辑符号 / 宏名 | 数值编码（64-bit） | 排队策略 | 所属域 / 作用 |
| :--- | :--- | :--- | :--- |
| **`DSQ_RT_LOCAL`** (`NEURO_DSQ_RT_LOCAL`) | `SCX_DSQ_LOCAL`（远端核定向派发用 `SCX_DSQ_LOCAL_ON \| cpu`） | FIFO + `SCX_ENQ_PREEMPT` | **Tier-0 零跳数本地直通队列**，配合抢占标志即时清零原运行任务残余时间片并立即抢占 |
| **`DSQ_RT_OVERFLOW`** (`NEURO_DSQ_RT_OVERFLOW`) | `0x100ULL` | `vtime` 优先级有序 | 全核均在运行更高优 Tier-0 任务时的全局 RT 溢出兜底队列 |
| **`DSQ_RESCUE`** (`NEURO_DSQ_RESCUE`) | `0x101ULL` | `vtime` 优先级有序 | 防饥饿逃逸（`NEURO_TF_STARVATION_RESCUE`）与 `APS_GUARANTEED` 保障抢回通道 |
| **`DSQ_DECODE_SHARED`** (`NEURO_DSQ_DECODE_SHARED(llc)`) | `0x200ULL + (llc & 0x3F)` | `vtime` 优先级有序 | **Tier-1 每 LLC 共享队列**，同 LLC 核优先消费，最大化保持 KV-Cache 与权重热点 |
| **`DSQ_PREFILL_NORMAL`** (`NEURO_DSQ_PREFILL_NORMAL(llc)`) | `0x300ULL + (llc & 0x3F)` | `vtime` 优先级有序 | **Tier-2 正常带宽态队列**（`bw_state == NORMAL`） |
| **`DSQ_PREFILL_THROTTLED`** (`NEURO_DSQ_PREFILL_THROTTLED(llc)`) | `0x400ULL + (llc & 0x3F)` | `vtime` 优先级有序 | **Tier-2 带宽节流隔离队列**（`bw_state == THROTTLED`），受并发门控限制 |
| **`DSQ_BE_FALLBACK`** (`NEURO_DSQ_BE_FALLBACK`) | `0x500ULL` | `vtime` 优先级有序 | **Tier-3 全局兜底批处理队列** |

### 6.2 `vtime_key` 单调无损整数编码（兼容 `sched_ext` 有序 DSQ）

Linux `sched_ext` 的 `scx_bpf_dispatch_vtime` / `scx_bpf_dsq_insert_vtime` 按有符号差值 `(s64)(a - b) < 0`（即 `vtime` 越小越优先）出队。为将 Higher-is-Better 的 `eff_prio` $\in [0, 1023]$ 与同级 FIFO 时间戳 `enqueue_ts_ns` 精确合并为一个单调 `u64` 键值：

```c
#define NEURO_PRIO_MAX 1023U

static __always_inline u64 neuro_encode_vtime_key(u16 eff_prio, u64 enqueue_ts_ns)
{
    u64 clamped_prio = (eff_prio > NEURO_PRIO_MAX) ? NEURO_PRIO_MAX : eff_prio;
    u64 inv_prio     = (u64)(NEURO_PRIO_MAX - clamped_prio);          /* [0, 1023], 占 10 bits */
    u64 ts_tick      = (enqueue_ts_ns >> 10) & ((1ULL << 48) - 1ULL); /* 约 1.024us 粒度, 占 48 bits */
    return (inv_prio << 48) | ts_tick;                                /* 高位 bit58..63 恒为 0 (< 2^58) */
}
```

**数学性质验证**：
1. 任意生成的 `vtime_key` 严格落在 $[0,\ 2^{58}) \subset [0,\ 2^{62})$，故任意两个键值的有符号差值绝不回绕，`vtime_before(a, b)` 严格等价于 `a < b`；
2. 优先级越高（`eff_prio` 越大）$\implies$ `inv_prio` 越小 $\implies$ `vtime_key` 越小 $\implies$ 严格先出队；
3. 同等优先级下，入队时间越早（`enqueue_ts_ns` 越小）$\implies$ `ts_tick` 越小 $\implies$ 严格 FIFO（每 tick 步长 `1024 ns`，48-bit 周期为 $2^{48} \times 1024\text{ ns} = 2^{58}\text{ ns} \approx 2.88 \times 10^8\text{ s}$，连续运行约 **9.13 年** 不回绕）。

### 6.3 `dispatch(cpu, prev)` 确定性消费序位（三轨严格统一）

当 CPU `cpu`（所属 LLC 域 `llc = cpu_ctx->llc_id`）本地 DSQ 为空触发 `dispatch(cpu, prev)` 时，三轨（BPF / C++20 / Rust）严格按以下 6 级顺序消费（首次 `move_to_local` 成功立即返回）：

1. **P1**：`DSQ_RT_OVERFLOW`（无条件最优先）；
2. **P2（零饥饿与 Watchdog-Safe 反饥饿可达通道）**：
   - 先试探 `DSQ_RESCUE`；
   - **内核态可达性保底（响应红队 P0-04）**：若 `DSQ_RESCUE` 为空，通过每域最近服务时间戳 `last_served_ns[d]` 或有界 `bpf_for_each(scx_dsq, ...)`（最多检查队头 2 个任务）检测 `DSQ_BE_FALLBACK` / `DSQ_PREFILL_*` 是否已超过 `starve_thresh_ns[d]`（且单窗口未达救援上限 $N_{\text{res}}^{\max}$），若超阈值则立即拉取消费并计入 `rescue_cnt`，确保任务滞留于队列期间无需重新 `enqueue` 也能严格兑现定理 4 与 5 s Watchdog 零误杀；
3. **P3（APS 保障抢回与本 LLC Decode 消费）**：
   - 若 Tier-1 已触发 `APS_OVER_BUDGET` 且存在未超支低域（如 Tier-3 具备 `APS_GUARANTEED`），按 APS 法则 B 先放行一次有保障资格的低域队列；
   - 否则试探本 LLC 域 `DSQ_DECODE_SHARED(llc)`；
4. **P4（APS 保障、SMT 避让与带宽节流联合裁决）**：
   - **SMT 兄弟核避让**：若开启 `NEURO_CFG_F_ENABLE_SMT_ISOLATION` 且本核的 SMT 物理兄弟核正在运行 Tier-0 `RT_CRITICAL` 或 Tier-1 `AI_DECODE`（且无紧急饥饿破窗），延缓消费 Tier-2/3 吞吐负载；
   - 若 Tier-3 具备 `APS_GUARANTEED`（`!(over_budget_mask & (1<<3))` 且 `queued_cnt[3] > 0`）且 Tier-2 处于 `APS_OVER_BUDGET`，先试探 `DSQ_BE_FALLBACK`；
   - 若本 LLC 域 `bucket->bw_state == NEURO_BW_NORMAL`，试探 `DSQ_PREFILL_NORMAL(llc)`，为空时顺带清扫残留的 `DSQ_PREFILL_THROTTLED(llc)`；
   - 若本 LLC 域 `bucket->bw_state == NEURO_BW_THROTTLED`，仅当 `bucket->active_prefill_cnt < bucket->max_throttled_conc` 或 `P_load == 0` 时，依次试探消费 `DSQ_PREFILL_THROTTLED(llc)` **与残留的 `DSQ_PREFILL_NORMAL(llc)`**（响应红队 P0-04，彻底消除切入节流态后的队列孤岛！）；
5. **P5**：`DSQ_BE_FALLBACK`；
6. **P6（防抖动跨 LLC Work-Stealing）**：若本域全空且距上次窃取不短于 `500 us`，按 `DSQ_DECODE_SHARED` $\to$ `DSQ_PREFILL_NORMAL`（及满足门控的 `THROTTLED`）顺序向最多 `steal_max_probes = 4` 个邻居 LLC 域发起受控窃取。

### 6.4 防乒乓跨核负载均衡、SMT 物理核隔离与阶段联动调频策略

针对高频唤醒/高频核间迁移负载（如多路异步 Decode 回调与高频 RPC Worker）及超线程/调频微架构抖动，NeuroSched-RT 引入五道协同防线：

1. **SMT 物理核隔离（借鉴 openEuler SMT 驱逐机制）**：
   - 在 `select_cpu(p, prev_cpu, wake_flags)` 中，针对 Tier-0 `RT_CRITICAL` 与 Tier-1 `AI_DECODE` 任务，优先调用 `scx_bpf_get_idle_smtmask()` 获取**整颗物理核完全空闲（双 SMT 逻辑兄弟线程均空闲）**的位图，并配合 `scx_bpf_test_and_clear_cpu_idle()` 原子认领；同时在同路径**严格配对调用 `scx_bpf_put_idle_cpumask()`** 以满足 BPF Verifier 引用释放校验；
   - 对 Tier-2 `AI_PREFILL` 与 Tier-3 `BEST_EFFORT`，在选核与 `dispatch()` 中主动避让正在运行 `RT_CRITICAL` 或 `AI_DECODE` 的物理核 SMT 兄弟线程，消除 L1i/L1d Cache、ROB 重排序缓冲与执行发射端口干扰。
2. **阶段联动定向调频（借鉴 OpenHarmony RTG 调频协同）**：
   - 在 `running(p)` 回调中，当 `RT_CRITICAL` 或 `AI_DECODE` 切入物理核执行瞬间，若开启 `NEURO_CFG_F_ENABLE_CPUPERF`，立即调用 `scx_bpf_cpuperf_set(cpu, SCX_CPUPERF_ONE)` 通知 `schedutil` 拉满目标核频率，消除频率爬坡滞后带来的冷启动尾延迟；当核上回落至纯 `BEST_EFFORT` 时按默认性能档位平滑回降。
3. **差异化 LLC 缓存亲和粘滞窗口 `cache_hot_ns[d]`**：
   - 默认值：Tier-0 `1,000,000 ns` (1 ms)、Tier-1 Decode `2,000,000 ns` (2 ms)、Tier-2 Prefill `4,000,000 ns` (4 ms)、Tier-3 BE `2,000,000 ns` (2 ms)。
   - 在 `select_cpu(p, prev_cpu, wake_flags)` 中，若任务处于缓存热态（`now_ns - t->last_run_at_ns < cfg.cache_hot_ns[d]`）：
     - 首先在满足 SMT 隔离的前提下尝试 `scx_bpf_test_and_clear_cpu_idle(prev_cpu)` 抢占原核；
     - 若原核忙，优先在**同一 LLC 域内**探测全空闲物理核（保留 L3 缓存热点）；
     - 仅当同 LLC 域全忙且任务为 Tier-0（直接向同 LLC 内当前运行最低优先级非 RT 核发起 `SCX_KICK_PREEMPT` 抢占）或任务已变冷（Cache-Cold）时，才考虑跨 LLC 放置。
4. **分层防乒乓迁移冷却期 `mig_cooldown_ns` 与滞回阈值 `mig_imbalance_thresh`（区分同 LLC 与跨 LLC）**：
   - 默认 `mig_cooldown_ns = 5,000,000 ns` (5 ms)，`mig_imbalance_thresh = 2`。
   - 每次发生实际核间迁移（`new_cpu != prev_cpu`）时，记录 `t->last_mig_ns = now_ns`、`t->mig_count++`。
   - **分级冷却边界（响应红队 P1-05，兼顾 L3 局部性与 Decode 零额外排队）**：
     - **同 LLC 域内空核落位（Intra-LLC）**：因同 LLC 共享 L3 缓存热点且迁移开销极低，对延迟敏感的 Tier-0 `RT_CRITICAL` 与 Tier-1 `AI_DECODE`，当原核 `prev_cpu` 忙但**同 LLC 内存在空闲（优先全空 SMT）物理核**时，允许绕过 `mig_cooldown_ns` 立即落核执行，避免人为制造排队尾延迟；
     - **跨 LLC/NUMA 迁移与非紧急负载均衡（Cross-LLC）**：在冷却期内（`now_ns - t->last_mig_ns < cfg.mig_cooldown_ns`）**严格禁止**跨 LLC 迁移与被动 Work-Stealing（计数 `cpu_ctx->mig_blocked_cooldown_cnt++`）；冷却期满后也须满足 `src_queued >= dst_queued + cfg.mig_imbalance_thresh` 才允许迁移，消除振荡；
     - **安全破窗例外（Override）**：若任务为 Tier-0 `RT_CRITICAL` 且同 LLC 全忙于更高优 Tier-0，或任务连续等待时长超过 `3 * cache_hot_ns[d]`，允许打破跨 LLC 冷却期以防止核饥饿。
5. **有界防抖动 Work-Stealing**：
   - 在 `dispatch()` 的 P6 阶段，空闲核按循环偏移 `probe_llc = (my_llc + 1 + i) % nr_llc_domains` 探测至多 `NEURO_STEAL_MAX_PROBES = 4` 个邻居 LLC 域；
   - 仅当邻居 LLC 域的对应队列深度 `scx_bpf_dsq_nr_queued(target_dsq) >= cfg.mig_imbalance_thresh`（防止把邻居刚入队的单热任务偷走），且遵守带宽节流门控（不偷取处于限流态且已达并发上限的 Prefill），才执行一次 `neuro_scx_dsq_move_to_local()`；
   - 每核限制最小窃取间隔 `last_steal_ns`（不短于 `500 us`），防止多空闲核在极短微秒内并发争抢同一邻居 DSQ 引发锁总线风暴。

---

## 7. 双轨 1:1 工程实现契约（ABI、超参数表、回调映射与 BPF Verifier 清单）

> **ABI 铁律**：本节定义的全部结构体均采用**精确自然对齐、零隐式填充（Zero Implicit Padding）**，C（`kernel_scx/`）、C++20（`sim_core/cpp_engine/`）与 Rust `#[repr(C)]`（`sim_core/rust_core/`）必须通过编译期 `static_assert` / `const_assert` 校验完全一致的 `sizeof` 与 `offsetof`。

### 7.1 核心枚举与标志位定义（C / Rust 共享契约）

```c
/* ABI 版本：v1.0.0 */
#define NEURO_ABI_VERSION          0x00010000U
#define NEURO_MAX_TIERS            4U
#define NEURO_MAX_HELD_LOCKS       8U
#define NEURO_PIP_MAX_DEPTH        8U
#define NEURO_MAX_LLC_DOMAINS      16U
#define NEURO_MAX_CPUS             256U
#define NEURO_PRIO_MAX             1023U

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

/* neuro_task_ctx.flags 位定义 */
#define NEURO_TF_EXPLICIT_TIER     (1U << 0)  /* 用户态控制面显式 Phase Hint 标注 */
#define NEURO_TF_STARVATION_RESCUE (1U << 1)  /* 触发防饥饿救济 */
#define NEURO_TF_PIP_BOOSTED       (1U << 2)  /* 当前受 PIP 优先级提升 */
#define NEURO_TF_BW_THROTTLED      (1U << 3)  /* 当前处于带宽节流队列 */
#define NEURO_TF_APS_PENALIZED     (1U << 4)  /* 当前存在 debt 超支惩罚 */
#define NEURO_TF_PINNED_CPU        (1U << 5)  /* 显式亲和绑核任务 */
#define NEURO_TF_BANKRUPT          (1U << 6)  /* 触发 APS Bankruptcy 软熔断（保留 Liveness Floor） */
#define NEURO_TF_PIP_BILLING       (1U << 7)  /* Partition Inheritance 计费继承生效 */
#define NEURO_TF_PIP_TIER_SHIFT    8U         /* bit 8..9 存储 PIP 代理计费目标域 ID (0..3) */
#define NEURO_TF_PIP_TIER_MASK     (3U << NEURO_TF_PIP_TIER_SHIFT)

/* neuro_lock_ctx.flags 位定义（零破坏 64B ABI 布局，支持嵌套释锁精准恢复 Partition Inheritance） */
#define NEURO_LF_DEADLOCK_DETECTED     (1U << 0)  /* 检测到 PIP 环路死锁 */
#define NEURO_LF_DEPTH_CAPPED          (1U << 1)  /* 传递链触达 D_max=8 上限 */
#define NEURO_LF_INHERITED_VALID       (1U << 2)  /* 锁上存在有效等待者继承域 */
#define NEURO_LF_INHERITED_TIER_SHIFT  8U         /* bit 8..9 记录最高优等待者所属 Tier (0..3) */
#define NEURO_LF_INHERITED_TIER_MASK   (3U << NEURO_LF_INHERITED_TIER_SHIFT)

/* neuro_sched_cfg.flags 特性开关（支持消融实验 Ablation Study 精确开关！） */
#define NEURO_CFG_F_ENABLE_APS           (1U << 0)
#define NEURO_CFG_F_ENABLE_PIP           (1U << 1)
#define NEURO_CFG_F_ENABLE_BW_TB         (1U << 2)
#define NEURO_CFG_F_ENABLE_ANTI_PINGPONG (1U << 3)
#define NEURO_CFG_F_ENABLE_AGING_RESCUE  (1U << 4)
#define NEURO_CFG_F_ENABLE_SMT_ISOLATION (1U << 5)
#define NEURO_CFG_F_ENABLE_CPUPERF       (1U << 6)
#define NEURO_CFG_F_ALL                  (0x7FU)

/* 用户自定义 DSQ ID 拓扑（全部 < 1ULL << 63） */
#define NEURO_DSQ_RT_OVERFLOW           0x100ULL
#define NEURO_DSQ_RESCUE                0x101ULL
#define NEURO_DSQ_DECODE_BASE           0x200ULL
#define NEURO_DSQ_PREFILL_NORM_BASE     0x300ULL
#define NEURO_DSQ_PREFILL_THROT_BASE    0x400ULL
#define NEURO_DSQ_BE_FALLBACK           0x500ULL

#define NEURO_DSQ_DECODE_SHARED(llc)    (NEURO_DSQ_DECODE_BASE + ((u64)(llc) & 0x3FULL))
#define NEURO_DSQ_PREFILL_NORMAL(llc)   (NEURO_DSQ_PREFILL_NORM_BASE + ((u64)(llc) & 0x3FULL))
#define NEURO_DSQ_PREFILL_THROTTLED(llc) (NEURO_DSQ_PREFILL_THROT_BASE + ((u64)(llc) & 0x3FULL))
```

### 7.2 五大核心数据结构 + 全局 APS 账本（C99 / eBPF 精确定义）

```c
/* 1. 任务调度上下文：精确 128 字节 (2 Cache Lines)，零隐式填充 */
struct neuro_task_ctx {
    uint32_t pid;                              /* offset   0 (4B) */
    uint32_t tgid;                             /* offset   4 (4B) */
    uint8_t  tier;                             /* offset   8 (1B) enum neuro_tier */
    uint8_t  state;                            /* offset   9 (1B) enum neuro_task_state */
    uint8_t  held_lock_cnt;                    /* offset  10 (1B) 0..NEURO_MAX_HELD_LOCKS */
    uint8_t  llc_home;                         /* offset  11 (1B) 亲和 LLC 域 ID */
    uint16_t base_prio;                        /* offset  12 (2B) 0..1023 */
    uint16_t eff_prio;                         /* offset  14 (2B) 0..1023 当前有效优先级 */
    uint16_t pip_prio;                         /* offset  16 (2B) 0..1023 PIP 继承优先级 */
    uint16_t last_cpu;                         /* offset  18 (2B) 最近运行的逻辑 CPU */
    uint32_t flags;                            /* offset  20 (4B) NEURO_TF_* 位掩码 */
    uint32_t blocked_on_lock_id;               /* offset  24 (4B) 正在阻塞的锁 ID (0=无) */
    uint32_t bw_weight_per_ms;                 /* offset  28 (4B) 带宽消耗权重 tokens/ms */
    uint64_t ready_since_ns;                   /* offset  32 (8B) 连续就绪起始时间戳 */
    uint64_t last_run_at_ns;                   /* offset  40 (8B) 最近运行结束/切换时间戳 */
    uint64_t last_mig_ns;                      /* offset  48 (8B) 最近跨核迁移时间戳 */
    uint64_t win_runtime_ns;                   /* offset  56 (8B) 当前 APS 窗口累计运行时间 */
    uint64_t debt_ns;                          /* offset  64 (8B) 流氓预算超支债务时间 */
    uint64_t slice_rem_ns;                     /* offset  72 (8B) 残余/当前分配时间片 */
    uint64_t vtime_key;                        /* offset  80 (8B) 单调编码 DSQ 排序键 */
    uint32_t aps_epoch;                        /* offset  88 (4B) 上次记账的 APS 窗口编号 */
    uint32_t mig_count;                        /* offset  92 (4B) 累计跨核迁移次数 */
    uint32_t held_locks[NEURO_MAX_HELD_LOCKS]; /* offset  96 (32B) 定长嵌套持锁 ID 数组 */
}; /* sizeof == 128 */

/* 2. 无锁每核状态上下文：64 字节对齐，精确 128 字节，消除 False Sharing */
struct __attribute__((aligned(64))) neuro_cpu_ctx {
    uint32_t cpu_id;                           /* offset   0 (4B) */
    uint32_t llc_id;                           /* offset   4 (4B) */
    uint32_t curr_pid;                         /* offset   8 (4B) 0 表示当前 idle */
    uint8_t  curr_tier;                        /* offset  12 (1B) 0xFF 表示 idle */
    uint8_t  is_idle;                          /* offset  13 (1B) 1=空闲, 0=忙 */
    uint16_t curr_eff_prio;                    /* offset  14 (2B) 当前运行任务有效优先级 */
    uint32_t nr_local_queued;                  /* offset  16 (4B) 本地队列深度估算 */
    uint32_t nr_active_rt;                     /* offset  20 (4B) 本核活跃 Tier-0 计数 */
    uint32_t nr_active_decode;                 /* offset  24 (4B) 本核活跃 Tier-1 计数 */
    uint32_t nr_active_prefill;                /* offset  28 (4B) 本核活跃 Tier-2 计数 */
    uint64_t last_sched_ns;                    /* offset  32 (8B) 上次调度决策时间 */
    uint64_t last_steal_ns;                    /* offset  40 (8B) 上次 Work-Stealing 时间 */
    uint64_t local_dispatch_cnt;               /* offset  48 (8B) 本地直通派发计数 */
    uint64_t steal_success_cnt;                /* offset  56 (8B) 跨核窃取成功计数 */
    uint64_t preempt_kick_cnt;                 /* offset  64 (8B) 抢占 IPI 触发计数 */
    uint64_t mig_blocked_cooldown_cnt;         /* offset  72 (8B) 冷却期拦截乒乓次数 */
    uint64_t domain_run_ns[NEURO_MAX_TIERS];   /* offset  80 (32B) 本核各域累计运行时间 */
    uint64_t rescue_cnt;                       /* offset 112 (8B) 本核执行防饥饿救济次数 */
    uint64_t ctx_switch_cnt;                   /* offset 120 (8B) 本核上下文切换总次数 */
}; /* sizeof == 128 */

/* 3. 每 LLC 域显存/Cache 带宽感知令牌桶：64 字节对齐，精确 128 字节 */
struct __attribute__((aligned(64))) neuro_bw_bucket {
    uint32_t llc_id;                           /* offset   0 (4B) */
    uint32_t bw_state;                         /* offset   4 (4B) enum neuro_bw_state */
    uint64_t tokens;                           /* offset   8 (8B) 当前剩余令牌 */
    uint64_t capacity;                         /* offset  16 (8B) 桶最大容量 */
    uint64_t base_refill_per_ms;               /* offset  24 (8B) 无压基准补充速率 */
    uint64_t min_refill_per_ms;                /* offset  32 (8B) 极高压兜底速率 */
    uint64_t throttle_low_wm;                  /* offset  40 (8B) 触发节流下水位 */
    uint64_t unthrottle_high_wm;               /* offset  48 (8B) 解除节流上水位 */
    uint64_t last_refill_ns;                   /* offset  56 (8B) 上次惰性补充时间戳 */
    uint32_t active_rt_cnt;                    /* offset  64 (4B) 本 LLC 活跃 RT 总数 */
    uint32_t active_decode_cnt;                /* offset  68 (4B) 本 LLC 活跃 Decode 总数 */
    uint32_t active_prefill_cnt;               /* offset  72 (4B) 当前并发运行 Prefill 核数 */
    uint32_t max_throttled_conc;               /* offset  76 (4B) 节流态最大 Prefill 并发核数 */
    uint64_t throttle_enter_cnt;               /* offset  80 (8B) 累计进入节流态次数 */
    uint64_t throttle_duration_ns;             /* offset  88 (8B) 累计处于节流态时长 */
    uint64_t tokens_consumed_total;            /* offset  96 (8B) 累计消耗令牌数 */
    uint64_t last_throttle_ts_ns;              /* offset 104 (8B) 最近进入节流时间戳 */
    uint64_t eff_refill_per_ms;                /* offset 112 (8B) 当前生效动态补充速率 */
    uint64_t reserved;                         /* offset 120 (8B) 预留对齐 */
}; /* sizeof == 128 */

/* 4. 有界链 PIP 受管锁上下文：64 字节对齐，精确 64 字节 */
struct __attribute__((aligned(64))) neuro_lock_ctx {
    uint32_t lock_id;                          /* offset   0 (4B) 非 0 唯一标识 */
    uint32_t owner_pid;                        /* offset   4 (4B) 当前持锁者 PID (0=未持有) */
    uint32_t top_waiter_pid;                   /* offset   8 (4B) 最高优等待者 PID */
    uint16_t inherited_prio;                   /* offset  12 (2B) 等待队列最高优先级 */
    uint16_t waiter_cnt;                       /* offset  14 (2B) 当前等待者总数 */
    uint8_t  lock_class;                       /* offset  16 (1B) enum neuro_lock_class */
    uint8_t  max_chain_depth_seen;             /* offset  17 (1B) 历史最大 PIP 传递深度 */
    uint16_t flags;                            /* offset  18 (2B) NEURO_LF_* 位掩码 */
    uint32_t pip_boost_cnt;                    /* offset  20 (4B) 触发 PIP 提升次数 */
    uint64_t acquire_ts_ns;                    /* offset  24 (8B) 最近获锁时间戳 */
    uint64_t max_hold_ns;                      /* offset  32 (8B) 历史最长持锁临界区时长 */
    uint64_t total_contend_cnt;                /* offset  40 (8B) 累计发生争用次数 */
    uint64_t total_wait_ns;                    /* offset  48 (8B) 累计等待时长 */
    uint64_t reserved;                         /* offset  56 (8B) 预留对齐 */
}; /* sizeof == 64 */

/* 5. 全局调度超参数与 APS 域配置表：精确 400 字节，零隐式填充 */
struct neuro_sched_cfg {
    uint32_t version;                          /* offset   0 (4B) NEURO_ABI_VERSION */
    uint32_t nr_cpus;                          /* offset   4 (4B) */
    uint32_t nr_llc_domains;                   /* offset   8 (4B) */
    uint32_t flags;                            /* offset  12 (4B) NEURO_CFG_F_* 特性开关 */
    uint64_t aps_window_ns;                    /* offset  16 (8B) APS 滑动窗口长度 */
    uint64_t min_granularity_ns;               /* offset  24 (8B) 最短抢占时间片下限 */
    uint64_t rescue_slice_ns;                  /* offset  32 (8B) 防饥饿救济时间片 */
    uint64_t debt_decay_period_ns;             /* offset  40 (8B) 债务半衰周期 (2^24 ns) */
    uint64_t max_debt_ns;                      /* offset  48 (8B) 最大债务上限 */
    uint64_t cache_hot_ns[NEURO_MAX_TIERS];    /* offset  56 (32B) 各域缓存粘滞窗口 */
    uint64_t mig_cooldown_ns;                  /* offset  88 (8B) 跨核迁移冷却期 */
    uint64_t base_slice_ns[NEURO_MAX_TIERS];   /* offset  96 (32B) 各域基础时间片 */
    uint64_t prefill_throttled_slice_ns;       /* offset 128 (8B) Prefill 节流态时间片 */
    uint64_t starve_thresh_ns[NEURO_MAX_TIERS];/* offset 136 (32B) 各域防饥饿红线 */
    uint64_t domain_budget_ns[NEURO_MAX_TIERS];/* offset 168 (32B) 预计算每窗口域保障核时 */
    uint64_t task_quota_ns[NEURO_MAX_TIERS];   /* offset 200 (32B) 单任务单窗口软配额 */
    uint32_t aps_share_permille[NEURO_MAX_TIERS]; /* offset 232 (16B) 域保障千分比 */
    uint16_t base_prio[NEURO_MAX_TIERS];       /* offset 248 (8B) */
    uint16_t prio_floor[NEURO_MAX_TIERS];      /* offset 256 (8B) */
    uint16_t prio_ceil[NEURO_MAX_TIERS];       /* offset 264 (8B) */
    uint16_t rescue_prio;                      /* offset 272 (2B) 防饥饿救济优先级 (880) */
    uint16_t pip_max_depth;                    /* offset 274 (2B) PIP 最大链深 (8) */
    uint16_t mig_imbalance_thresh;             /* offset 276 (2B) 迁移负载差滞回阈值 (2) */
    uint16_t steal_max_probes;                 /* offset 278 (2B) 单次最大窃取探测数 (4) */
    uint32_t age_rate_q10[NEURO_MAX_TIERS];    /* offset 280 (16B) Q10 定点老化斜率 */
    uint16_t max_age_boost[NEURO_MAX_TIERS];   /* offset 296 (8B) 老化增益上限 */
    uint32_t debt_pen_q10[NEURO_MAX_TIERS];    /* offset 304 (16B) Q10 定点债务惩罚斜率 */
    uint16_t max_debt_pen[NEURO_MAX_TIERS];    /* offset 320 (8B) 债务惩罚上限 */
    uint64_t bw_capacity;                      /* offset 328 (8B) */
    uint64_t bw_base_refill_per_ms;            /* offset 336 (8B) */
    uint64_t bw_min_refill_per_ms;             /* offset 344 (8B) */
    uint64_t bw_throttle_low_wm;               /* offset 352 (8B) */
    uint64_t bw_unthrottle_high_wm;            /* offset 360 (8B) */
    uint32_t bw_default_prefill_cost_per_ms;   /* offset 368 (4B) */
    uint32_t bw_max_throttled_conc;            /* offset 372 (4B) */
    uint32_t bw_pressure_lvl1;                 /* offset 376 (4B) */
    uint32_t bw_pressure_lvl2;                 /* offset 380 (4B) */
    uint32_t bw_pressure_lvl3;                 /* offset 384 (4B) */
    uint32_t reserved;                         /* offset 388 (4B) */
    uint64_t watchdog_timeout_ns;              /* offset 392 (8B) 自检防僵死超时阈值 */
}; /* sizeof == 400 */

/* 6. 全局 APS 域实时窗口账本：64 字节对齐，精确 64 字节 */
struct __attribute__((aligned(64))) neuro_aps_domain_state {
    uint64_t win_start_ns;                     /* offset   0 (8B) 当前窗口起始时间戳 */
    uint32_t aps_epoch;                        /* offset   8 (4B) 单调递增窗口纪元号 */
    uint32_t over_budget_mask;                 /* offset  12 (4B) bit d=1 表示域 d 已超支 */
    uint64_t used_ns[NEURO_MAX_TIERS];         /* offset  16 (32B) 本窗口各域累计核时 */
    uint32_t queued_cnt[NEURO_MAX_TIERS];      /* offset  48 (16B) 各域全局就绪任务计数 */
}; /* sizeof == 64 */
```

### 7.3 Rust 核心 1:1 对等结构体定义（`#[repr(C)]` ABI 镜像）

```rust
pub const NEURO_ABI_VERSION: u32 = 0x0001_0000;
pub const NEURO_MAX_TIERS: usize = 4;
pub const NEURO_MAX_HELD_LOCKS: usize = 8;
pub const NEURO_PIP_MAX_DEPTH: usize = 8;
pub const NEURO_PRIO_MAX: u16 = 1023;

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroTaskCtx {
    pub pid: u32,
    pub tgid: u32,
    pub tier: u8,
    pub state: u8,
    pub held_lock_cnt: u8,
    pub llc_home: u8,
    pub base_prio: u16,
    pub eff_prio: u16,
    pub pip_prio: u16,
    pub last_cpu: u16,
    pub flags: u32,
    pub blocked_on_lock_id: u32,
    pub bw_weight_per_ms: u32,
    pub ready_since_ns: u64,
    pub last_run_at_ns: u64,
    pub last_mig_ns: u64,
    pub win_runtime_ns: u64,
    pub debt_ns: u64,
    pub slice_rem_ns: u64,
    pub vtime_key: u64,
    pub aps_epoch: u32,
    pub mig_count: u32,
    pub held_locks: [u32; NEURO_MAX_HELD_LOCKS],
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroCpuCtx {
    pub cpu_id: u32,
    pub llc_id: u32,
    pub curr_pid: u32,
    pub curr_tier: u8,
    pub is_idle: u8,
    pub curr_eff_prio: u16,
    pub nr_local_queued: u32,
    pub nr_active_rt: u32,
    pub nr_active_decode: u32,
    pub nr_active_prefill: u32,
    pub last_sched_ns: u64,
    pub last_steal_ns: u64,
    pub local_dispatch_cnt: u64,
    pub steal_success_cnt: u64,
    pub preempt_kick_cnt: u64,
    pub mig_blocked_cooldown_cnt: u64,
    pub domain_run_ns: [u64; NEURO_MAX_TIERS],
    pub rescue_cnt: u64,
    pub ctx_switch_cnt: u64,
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroBwBucket {
    pub llc_id: u32,
    pub bw_state: u32,
    pub tokens: u64,
    pub capacity: u64,
    pub base_refill_per_ms: u64,
    pub min_refill_per_ms: u64,
    pub throttle_low_wm: u64,
    pub unthrottle_high_wm: u64,
    pub last_refill_ns: u64,
    pub active_rt_cnt: u32,
    pub active_decode_cnt: u32,
    pub active_prefill_cnt: u32,
    pub max_throttled_conc: u32,
    pub throttle_enter_cnt: u64,
    pub throttle_duration_ns: u64,
    pub tokens_consumed_total: u64,
    pub last_throttle_ts_ns: u64,
    pub eff_refill_per_ms: u64,
    pub reserved: u64,
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroLockCtx {
    pub lock_id: u32,
    pub owner_pid: u32,
    pub top_waiter_pid: u32,
    pub inherited_prio: u16,
    pub waiter_cnt: u16,
    pub lock_class: u8,
    pub max_chain_depth_seen: u8,
    pub flags: u16,
    pub pip_boost_cnt: u32,
    pub acquire_ts_ns: u64,
    pub max_hold_ns: u64,
    pub total_contend_cnt: u64,
    pub total_wait_ns: u64,
    pub reserved: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct NeuroSchedCfg {
    pub version: u32,
    pub nr_cpus: u32,
    pub nr_llc_domains: u32,
    pub flags: u32,
    pub aps_window_ns: u64,
    pub min_granularity_ns: u64,
    pub rescue_slice_ns: u64,
    pub debt_decay_period_ns: u64,
    pub max_debt_ns: u64,
    pub cache_hot_ns: [u64; NEURO_MAX_TIERS],
    pub mig_cooldown_ns: u64,
    pub base_slice_ns: [u64; NEURO_MAX_TIERS],
    pub prefill_throttled_slice_ns: u64,
    pub starve_thresh_ns: [u64; NEURO_MAX_TIERS],
    pub domain_budget_ns: [u64; NEURO_MAX_TIERS],
    pub task_quota_ns: [u64; NEURO_MAX_TIERS],
    pub aps_share_permille: [u32; NEURO_MAX_TIERS],
    pub base_prio: [u16; NEURO_MAX_TIERS],
    pub prio_floor: [u16; NEURO_MAX_TIERS],
    pub prio_ceil: [u16; NEURO_MAX_TIERS],
    pub rescue_prio: u16,
    pub pip_max_depth: u16,
    pub mig_imbalance_thresh: u16,
    pub steal_max_probes: u16,
    pub age_rate_q10: [u32; NEURO_MAX_TIERS],
    pub max_age_boost: [u16; NEURO_MAX_TIERS],
    pub debt_pen_q10: [u32; NEURO_MAX_TIERS],
    pub max_debt_pen: [u16; NEURO_MAX_TIERS],
    pub bw_capacity: u64,
    pub bw_base_refill_per_ms: u64,
    pub bw_min_refill_per_ms: u64,
    pub bw_throttle_low_wm: u64,
    pub bw_unthrottle_high_wm: u64,
    pub bw_default_prefill_cost_per_ms: u32,
    pub bw_max_throttled_conc: u32,
    pub bw_pressure_lvl1: u32,
    pub bw_pressure_lvl2: u32,
    pub bw_pressure_lvl3: u32,
    pub reserved: u32,
    pub watchdog_timeout_ns: u64,
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, Default)]
pub struct NeuroApsDomainState {
    pub win_start_ns: u64,
    pub aps_epoch: u32,
    pub over_budget_mask: u32,
    pub used_ns: [u64; NEURO_MAX_TIERS],
    pub queued_cnt: [u32; NEURO_MAX_TIERS],
}

/* 编译期 ABI 尺寸强校验契约 */
const _: () = {
    assert!(core::mem::size_of::<NeuroTaskCtx>() == 128);
    assert!(core::mem::size_of::<NeuroCpuCtx>() == 128);
    assert!(core::mem::size_of::<NeuroBwBucket>() == 128);
    assert!(core::mem::size_of::<NeuroLockCtx>() == 64);
    assert!(core::mem::size_of::<NeuroSchedCfg>() == 400);
    assert!(core::mem::size_of::<NeuroApsDomainState>() == 64);
};
```

### 7.4 全套数值化默认超参数表（冻结参考基准）

| 参数名 | 默认值（Tier-0 / Tier-1 / Tier-2 / Tier-3 或标量） | 单位 | 工程与理论依据 |
| :--- | :--- | :---: | :--- |
| `aps_window_ns` | `50,000,000` (50 ms) | ns | 兼顾多轮 LLM Decode 步进与快速域预算结算 |
| `aps_share_permille` | `[250, 400, 250, 100]` | ‰ | RT 25%、Decode 40%、Prefill 25%、BE 10%（总和 1000‰） |
| `base_prio` | `[900, 650, 400, 150]` | 点 | 10-bit 优先级空间内留足域内老化与惩罚缓冲带 |
| `prio_floor` | `[800, 500, 250, 50]` | 点 | 惩罚下限，防域间越界倒挂 |
| `prio_ceil` | `[999, 849, 620, 380]` | 点 | 常规老化上限，严格满足 `849 < 880 < 900` |
| `rescue_prio` | `880` | 点 | 高于常规 Decode/Prefill/BE，严格低于 Tier-0 基础 `900` |
| `base_slice_ns` | `[1_000_000, 2_000_000, 4_000_000, 2_000_000]` | ns | 1 ms / 2 ms / 4 ms / 2 ms（短片快速让渡，将 $S_{\max}$ 压低至 4 ms） |
| `prefill_throttled_slice_ns` | `1_500_000` (1.5 ms) | ns | 节流态进一步缩减 Prefill 粒度，加快令牌复检与让出 |
| `min_granularity_ns` | `200_000` (200 µs) | ns | 防止过度频繁上下文切换吞噬有效算力 |
| `rescue_slice_ns` | `1_000_000` (1 ms) | ns | 限制单次防饥饿救济对 Decode 延迟的扰动 |
| `starve_thresh_ns` | `[4_000_000, 10_000_000, 40_000_000, 80_000_000]` | ns | 4 ms / 10 ms / 40 ms / 80 ms 零饥饿红线 |
| `task_quota_ns` | `[12_500_000, 20_000_000, 20_000_000, 10_000_000]` | ns | 单任务单 50 ms 窗口软配额，防流氓任务霸占 |
| `age_rate_q10` | `[4096, 8192, 3072, 2048]` | Q10/ms | 约 +4 / +8 / +3 / +2 优先级点每 ms |
| `max_age_boost` | `[99, 199, 220, 230]` | 点 | 与 `base_prio` 匹配，平滑收敛至 `prio_ceil` |
| `debt_pen_q10` | `[2048, 2048, 4096, 4096]` | Q10/ms | 对 Prefill/BE 流氓超支施加更严厉的 2 倍惩罚斜率 |
| `max_debt_pen` | `[100, 150, 150, 100]` | 点 | 精确对应 `base_prio - prio_floor` |
| `debt_decay_period_ns` | `16_777_216` ($2^{24}\text{ ns} \approx 16.78\text{ ms}$) | ns | 纯右移 `>> 24` 计算半衰步数，零除法 |
| `max_debt_ns` | `100_000_000` (100 ms) | ns | 防止无限累计债务导致任务永久无法恢复 |
| `pip_max_depth` | `8` | 跳 | 硬限定 PIP 链长，满足 BPF Verifier 与 WCRT 上界 |
| `bw_capacity` | `65,536` | tokens | 每 LLC 域 64 MB 等效突发带宽吸收容量 |
| `bw_base_refill_per_ms` | `16,384` | tokens/ms | 无压基准 16 GB/s Prefill 吞吐配额 |
| `bw_min_refill_per_ms` | `1,024` | tokens/ms | 高压兜底 1 GB/s，保障 Prefill 最小进展 |
| `bw_throttle_low_wm` | `8,192` | tokens | 12.5% 下水位触发节流 |
| `bw_unthrottle_high_wm` | `24,576` | tokens | 37.5% 上水位解除节流（25% 迟滞防抖带） |
| `bw_default_prefill_cost_per_ms` | `4,096` | tokens/ms | 单核满载 Prefill 默认约 4 GB/s 带宽开销 |
| `bw_max_throttled_conc` | `1` | 核/LLC | 节流态单 LLC 至多 1 核并发 Prefill，锁死 $\alpha_{\text{neuro}}$ |
| `bw_pressure_lvl1/2/3` | `1 / 3 / 6` | 标量 | $P_{\text{load}} = 2 N_{\text{rt}} + N_{\text{dec}}$ 三档右移降速阈值 |
| `cache_hot_ns` | `[1_000_000, 2_000_000, 4_000_000, 2_000_000]` | ns | 缓存热态亲和粘滞窗口 |
| `mig_cooldown_ns` | `5_000_000` (5 ms) | ns | 防高频核间乒乓迁移冷却期 |
| `mig_imbalance_thresh` | `2` | 任务数 | 跨核迁移最小负载差滞回阈值 |
| `steal_max_probes` | `4` | LLC 域 | `dispatch` Work-Stealing 最大有界探测次数 |
| `watchdog_timeout_ns` | `5_000_000_000` (5 s) | ns | 自检僵死告警阈值（远严于内核 30 s SCX Watchdog） |

### 7.5 Linux 6.12+ `sched_ext_ops` 回调与 CO-RE 跨版本 kfunc 兼容映射表

鉴于 Linux 6.12 首次合入 `sched_ext` 主线后，**Linux 6.13** 对 DSQ 入队/消费/搬移类 kfunc 进行了去歧义重命名（6.17 移除过渡别名），且 **Linux 6.14** 新增了低开销时钟 `scx_bpf_now()`，**`kernel_scx/include/scx_compat.bpf.h` 必须采用 CO-RE `bpf_ksym_exists()` 运行时自适应封装**，确保单一编译产物在 Linux 6.12 LTS、6.13/6.14+ 主线与 openEuler 新内核上零修改加载通过：

```c
/* kernel_scx/include/scx_compat.bpf.h：CO-RE 跨 Linux 6.12 / 6.13 / 6.14+ 统一兼容与 __ksym 声明契约 */
#ifndef SCX_OPS_DEFINE
#define SCX_OPS_DEFINE(__name, ...) \
    SEC(".struct_ops.link")         \
    struct sched_ext_ops __name = { \
        __VA_ARGS__                 \
    }
#endif

/* 显式声明核心 kfunc __ksym（防止 Linux 6.12+ 真机编译缺符号报错） */
extern struct task_struct *bpf_task_from_pid(s32 pid) __ksym;
extern void bpf_task_release(struct task_struct *p) __ksym;
extern struct cgroup *scx_bpf_task_cgroup(struct task_struct *p) __ksym __weak;
extern void bpf_cgroup_release(struct cgroup *cgrp) __ksym __weak;
extern bool bpf_cpumask_test_cpu(u32 cpu, const struct cpumask *cpumask) __ksym;

static __always_inline u64 neuro_task_cgroup_id(struct task_struct *p)
{
    /* 严禁在 init_task/enqueue 中调用 bpf_get_current_cgroup_id()（会错取唤醒者 current） */
    if (bpf_ksym_exists(scx_bpf_task_cgroup) && bpf_ksym_exists(bpf_cgroup_release)) {
        struct cgroup *cgrp = scx_bpf_task_cgroup(p);
        if (cgrp) {
            u64 id = BPF_CORE_READ(cgrp, kn, id);
            bpf_cgroup_release(cgrp); /* 严格配对释放，满足 [V-13] */
            return id;
        }
    }
    return BPF_CORE_READ(p, cgroups, dfl_cgrp, kn, id);
}

static __always_inline u64 neuro_scx_now_ns(void)
{
    /* scx_bpf_now() 为 Linux 6.14+ 新增，6.12/6.13 自动回退 bpf_ktime_get_ns() */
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
```

| `struct sched_ext_ops` 字段/回调 | 精确原型 / 配置（Linux 6.12+ 源码核验） | 执行上下文 & 核心 kfunc | NeuroSched-RT 职责 |
| :--- | :--- | :--- | :--- |
| `.name` | `char name[SCX_OPS_NAME_LEN] = "neurosched_rt"` | 静态元数据（唯一必填） | 调度器注册名，供 `/sys/kernel/sched_ext/root/ops` 查询 |
| `.timeout_ms` | `u32 timeout_ms = 5000`（上限 30000 ms） | Watchdog 阈值 | 与 `watchdog_timeout_ns` 对齐，异常 5 s 内熔断回退 EEVDF |
| `.flags` | `SCX_OPS_KEEP_BUILTIN_IDLE \| SCX_OPS_ENQ_LAST`（按 CLI 可选 `SCX_OPS_SWITCH_PARTIAL`） | 静态标志 | 保留内核高性能内置空闲位图；支持 `SWITCH_PARTIAL` 灰度接管与 openEuler 共存 |
| `.init` | `s32 BPF_STRUCT_OPS_SLEEPABLE(neuro_init)` | **可睡眠（Sleepable）**；`scx_bpf_create_dsq()` | 创建 `DSQ_RT_OVERFLOW`, `DSQ_RESCUE`, Per-LLC `DSQ_DECODE_SHARED` / `PREFILL_NORMAL` / `PREFILL_THROTTLED`, `DSQ_BE_FALLBACK`；初始化各 LLC 令牌桶与 APS 窗口 |
| `.exit` | `void BPF_STRUCT_OPS(neuro_exit, struct scx_exit_info *ei)` | **可睡眠**；`UEI_RECORD(uei, ei)` | 精确读取 `ei->kind` 与 `ei->reason`（注：Linux 6.12 源码结构体为 `struct scx_exit_info`，字段为 `kind`），上报 Rust 控制面并无损交还 EEVDF |
| `.init_task` | `s32 BPF_STRUCT_OPS(neuro_init_task, struct task_struct *p, struct scx_init_task_args *args)` | 任务创建/切入 SCX；`bpf_task_storage_get(..., BPF_LOCAL_STORAGE_GET_F_CREATE)`, `neuro_task_cgroup_id(p)` | 预建 `neuro_task_ctx`，按目标任务 `p` 自身 PID/cgroup 查询 `task_tier_map` / `cgroup_tier_map` 绑定初始 Tier 与带宽权重 |
| `.exit_task` | `void BPF_STRUCT_OPS(neuro_exit_task, struct task_struct *p, struct scx_exit_task_args *args)` | 任务退出/离场；`bpf_task_storage_get()` | 触发防孤儿锁清理、按记账快照扣减残余活跃计数并置位 `NEURO_TS_EXITED` |
| `.select_cpu` | `s32 BPF_STRUCT_OPS(neuro_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)` | 唤醒快路径（原子）；`bpf_cpumask_test_cpu()`, `scx_bpf_get_idle_smtmask()`, `scx_bpf_test_and_clear_cpu_idle()`, **`scx_bpf_put_idle_cpumask()`**, `scx_bpf_pick_idle_cpu()` | 强制校验 `bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr)`；执行 SMT 物理核隔离 + 分级 `cache_hot_ns` / `mig_cooldown_ns` 防乒乓选核；Tier-0 命中合法空闲核直通 `SCX_DSQ_LOCAL` 绕过 `enqueue` |
| `.runnable` | `void BPF_STRUCT_OPS(neuro_runnable, struct task_struct *p, u64 enq_flags)` | 持 `rq->lock`（原子）；原子计数递增 | **与 `.quiescent()` 严格成对维护** LLC 域 `active_rt_cnt` / `active_decode_cnt`（并在任务画像中保存 `acct_active / acct_tier / acct_llc` 快照），彻底杜绝快路径绕过 `enqueue`、跨 LLC 迁移或 EWMA 变 Tier 造成的压力计数永久泄漏！ |
| `.enqueue` | `void BPF_STRUCT_OPS(neuro_enqueue, struct task_struct *p, u64 enq_flags)` | 持 `rq->lock`（原子）；`neuro_scx_dsq_insert()`, `neuro_scx_dsq_insert_vtime()`, `scx_bpf_kick_cpu()` | 执行定点老化 + PIP 合成（含检查并触发待传播的受管锁 PIP 提升）+ `vtime_key` 编码 + 带宽桶原子惰性补充；保留 `hint->llc_pref` 亲和提示；Tier-0 使用 `SCX_DSQ_LOCAL` + `SCX_ENQ_PREEMPT` 及 `SCX_KICK_PREEMPT`，其余路由至对应 vtime DSQ |
| `.dequeue` *(可选)* | `void BPF_STRUCT_OPS(neuro_dequeue, struct task_struct *p, u64 deq_flags)` | 持 `rq->lock`（原子） | 精确维护各域排队计数与跨 DSQ 提权离队统计 |
| `.dispatch` | `void BPF_STRUCT_OPS(neuro_dispatch, s32 cpu, struct task_struct *prev)` | 持 `rq->lock`（原子）；`neuro_scx_dsq_move_to_local()`, `scx_bpf_dsq_nr_queued()`, `scx_bpf_kick_cpu()` | 按 §6.3 P1~P6 确定性序位消费 DSQ（含 Watchdog-Safe 反饥饿保底、APS 保障/法则 A+B 裁决、SMT 兄弟核避让、节流态清扫 `PREFILL_THROTTLED` + `PREFILL_NORMAL` 与 `steal_max_probes=4` 窃取） |
| `.running` | `void BPF_STRUCT_OPS(neuro_running, struct task_struct *p)` | 持 `rq->lock`（原子）；`neuro_scx_now_ns()`, `scx_bpf_task_cpu()`, `scx_bpf_cpuperf_set()` | 记录开始时间戳、更新跨核迁移状态与 LLC `active_prefill_cnt`；若为 `RT_CRITICAL`/`AI_DECODE` 立即调用 `scx_bpf_cpuperf_set(cpu, SCX_CPUPERF_ONE)` 定向拉频 |
| `.stopping` | `void BPF_STRUCT_OPS(neuro_stopping, struct task_struct *p, bool runnable)` | 持 `rq->lock`（原子）；`neuro_scx_now_ns()`, `scx_bpf_kick_cpu()` | 结算 `delta_ns`：更新 APS 域账本（含 PIP 分区计费继承与法则 A `other_domain_contending` 判定）、按分层规则处理 Bankruptcy 与 `debt_ns`、扣减 Prefill 带宽令牌并检查解流唤醒；更新定点 EWMA 突发画像（变更 Tier 时按快照同步迁移活跃计数） |
| `.quiescent` | `void BPF_STRUCT_OPS(neuro_quiescent, struct task_struct *p, u64 deq_flags)` | 持 `rq->lock`（原子）；原子计数递减 | **与 `.runnable()` 严格配对**：任务离开可运行态时按 `acct_tier / acct_llc` 快照精准递减 `active_rt_cnt` / `active_decode_cnt`，并触发潜在 Prefill 节流解除 |
| `.tick` | `void BPF_STRUCT_OPS(neuro_tick, struct task_struct *p)` | 时钟中断（原子）；`neuro_scx_now_ns()`, `scx_bpf_dsq_nr_queued()` | 周期复检运行中任务的 APS 超支与带宽令牌耗尽（若长 Prefill 打穿下水位且高优到达，立即清零 `p->scx.slice = 0` 触发提前让出） |
| `.cpu_release` / `.cpu_acquire` *(可选)* | `void (*cpu_release)(s32 cpu, struct scx_cpu_release_args *args)`<br>`void (*cpu_acquire)(s32 cpu, struct scx_cpu_acquire_args *args)` | 核被系统 RT/DL 抢占/归还时 | 感知更高调度类占用物理核，动态更新本核可用状态（做好 CO-RE 版本条件防护） |

### 7.6 BPF Verifier 强制安全规则检查清单（Phase 1/2 代码审计 15 条红线）

所有 `kernel_scx/*.bpf.c` 代码在合入前必须 100% 满足以下 15 条强约束（与 [技术对标与创新壁垒报告](TECH_BENCHMARK_AND_INNOVATION.md) 六条工程铁律及红队复审规范完全一致）：

1. **[V-01] 严格零浮点**：严禁出现 `float`、`double` 或任何隐式浮点转换；全部加权、老化、衰减、带宽计算必须使用 `u64`/`s64` 与位运算。
2. **[V-02] 全部循环静态有界与防展开爆炸**：所有循环必须具备编译期常量上界（`NEURO_MAX_TIERS=4`, `NEURO_PIP_MAX_DEPTH=8`, `NEURO_MAX_HELD_LOCKS=8`, `NEURO_STEAL_MAX_PROBES=4`），严禁出现 $8 \times 8$ 等双层全展开宏导致 Verifier 指令路径数膨胀，应结合 `noinline` BPF 子程序或 Linux 6.12+ `bpf_for` 有界循环控制校验复杂度。
3. **[V-03] 空指针强制防御与正确上下文辅助函数**：所有 `bpf_task_storage_get()`、`bpf_map_lookup_elem()` 返回指针在任何解引用前必须显式判空（`if (!ctx) return;`），失败路径须具备向 `SCX_DSQ_GLOBAL` 的安全降级派发；在 `init_task`/`enqueue` 等回调中严禁使用 `bpf_get_current_cgroup_id()`，必须使用针对目标 `p` 的 `neuro_task_cgroup_id(p)`。
4. **[V-04] 数组下标位掩码/显式上界收敛**：访问 `[NEURO_MAX_TIERS]` 数组前必须使用 `u32 d = tier & 3U;`；访问 LLC 域数组前必须检查 `if (llc >= NEURO_MAX_LLC_DOMAINS) llc = 0;`。
5. **[V-05] 栈帧空间严控 $\le 512$ 字节**：严禁在栈上实例化 `neuro_task_ctx` / `neuro_sched_cfg` 等大结构体；临时栈变量总和须控制在 `< 256` 字节以内。
6. **[V-06] 零动态内存分配**：严禁 `malloc` / VLA / 变长栈数组；所有任务状态托管于 `BPF_MAP_TYPE_TASK_STORAGE`（在 `init_task` 预建），每核状态托管于 `BPF_MAP_TYPE_PERCPU_ARRAY`。
7. **[V-07] `rq->lock` 原子上下文、并发无竞态与 `bpf_spin_lock` 纪律**：跨核共享字段（`used_ns`, `tokens`, `last_refill_ns`, `bw_state`, `active_*_cnt`, `owner->flags`）必须使用原子 CAS / `__sync_fetch_and_*` 或仅包裹纯内存标量的轻量 `bpf_spin_lock` 消除 Data Race 与 TOCTOU；持 `bpf_spin_lock` 期间**严禁调用 `scx_bpf_consume` / `scx_bpf_dsq_move_to_local` / `scx_bpf_kick_cpu` 等任何 kfunc 或 BPF helper**，且严禁嵌套加锁。
8. **[V-08] 消除热路径变量除法**：严禁在热路径执行 `u64 / var` 运算，全部通过 `>> 10`、`>> 20`、`>> 24` 或 `.init()` 预计算常量替代，彻底规避除零校验分支与高周期除法指令。
9. **[V-09] 防无符号时间戳下溢**：计算任意时间差必须显式保护 `u64 delta = (now > prev) ? (now - prev) : 0;` 并进行合理上限 clamp（如 `min(delta, 1_000_000_000ULL)`），抵御跨核 TSC 微小漂移。
10. **[V-10] Bankruptcy Liveness Floor、反饥饿可达性与 Watchdog 绝对合规**：每个进入 `.enqueue()` 的任务必被派发至有效 DSQ；内核态 `dispatch()` 必须具备实际可达的反饥饿保底与节流态 `PREFILL_NORMAL` 残留清扫；触发 APS Bankruptcy 软熔断时**严禁永久拒绝调度**，保留 Liveness Floor 确保 $T_{\text{starve\_max}} \ll \text{timeout\_ms}$ (5 s)，杜绝 Watchdog 误杀卸载。
11. **[V-11] Sleepable 上下文隔离**：`scx_bpf_create_dsq()` 仅允许在 `BPF_STRUCT_OPS_SLEEPABLE(neuro_init)` 中调用，绝不在持有 `rq->lock` 的原子调度回调中动态创建 DSQ；非 `struct_ops` BPF 程序严禁直接调用 `scx_bpf_kick_cpu()` 等仅限 `struct_ops` 的 kfunc。
12. **[V-12] 双轨 1:1 纯决策函数等价性**：核心纯算法函数——`neuro_calc_eff_prio()`、`neuro_encode_vtime_key()`、`neuro_bw_calc_refill_rate()`、`neuro_bw_step_state()`、`neuro_pip_boost_chain()`、`neuro_pip_on_unlock()` 与 APS 法则 A/B/C——在 `kernel_scx/`、`sim_core/cpp_engine/` 与 `sim_core/rust_core/` 三套实现中必须输入输出 **bit-for-bit 100% 一致**，并由单元测试强制交叉验签。
13. **[V-13] 全量 kptr 引用配对释放红线**：所有获取内核只读/引用计数 kptr 的接口——`scx_bpf_get_idle_cpumask()`/`scx_bpf_get_idle_smtmask()` $\leftrightarrow$ `scx_bpf_put_idle_cpumask()`、`bpf_task_from_pid()` $\leftrightarrow$ `bpf_task_release()`、`scx_bpf_task_cgroup()` $\leftrightarrow$ `bpf_cgroup_release()`——**必须在每条控制流分支退出前严格配对释放**，否则将被 BPF Verifier 静态拒载。
14. **[V-14] 同 DSQ 严禁混用 FIFO 与 vtime 入队**：内置本地 `SCX_DSQ_LOCAL` / `SCX_DSQ_LOCAL_ON` 仅使用 FIFO 插入（`neuro_scx_dsq_insert` + `SCX_ENQ_PREEMPT`）；所有自定义策略 DSQ（`DSQ_RT_OVERFLOW`, `DSQ_RESCUE`, `DSQ_DECODE_SHARED`, `DSQ_PREFILL_NORMAL`, `DSQ_PREFILL_THROTTLED`, `DSQ_BE_FALLBACK`）**统一仅使用 `neuro_scx_dsq_insert_vtime()`**，严禁在同一自定义 DSQ 上混调 FIFO 与 vtime 接口。
15. **[V-15] CPU 亲和掩码强校验红线**：在 `select_cpu()` 中任何返回或直通派发至 `prev_cpu` 或目标 `cpu` 的路径，**必须先通过 `bpf_cpumask_test_cpu(cpu, p->cpus_ptr)` 合法性校验**，非法时回退 `scx_bpf_select_cpu_dfl()`，彻底杜绝因 `taskset`/`cpuset` 动态绑核变更触发 `scx_ops_error("disallowed cpu")` 崩溃卸载。

---

> **RFC 冻结声明（v1.1-frozen）**：本文档已完成对 [TECH_BENCHMARK_AND_INNOVATION.md](TECH_BENCHMARK_AND_INNOVATION.md) 及红队 R1 深度评审 [REDTEAM_REVIEW_REPORT.md](REDTEAM_REVIEW_REPORT.md)（P0-06、P0-11、P1-06、P1-07、P2-01 及内核态/三轨契约对齐）的全部闭环修订，保持 6 大核心结构体 100% 零破坏 ABI 尺寸不变（128 / 128 / 128 / 64 / 400 / 64 字节），现正式冻结为 Round 2 重构实现与终审验收的唯一权威架构契约。
