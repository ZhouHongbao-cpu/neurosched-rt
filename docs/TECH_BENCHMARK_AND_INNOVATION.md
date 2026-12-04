# NeuroSched-RT 技术对标与创新壁垒深度分析报告

> **项目名称**：NeuroSched-RT —— 融合实时微内核思想的面向异构 AI 推理混部负载的确定性低抖动调度框架（eBPF `sched_ext` + Rust 控制面）  
> **文档定位**：RFC 架构冻结前置技术基准报告 / 操作系统前沿对标与创新壁垒论证 / Linux 6.12+ `sched_ext` 内核 API 核验手册  
> **目标对齐**：中国研究生操作系统开源创新大赛（最高荣誉奖 / 一等奖）技术评审标准 & OSDI/SOSP 顶会系统论证规范  
> **编写角色**：`os-scout`（操作系统前沿调研与创新壁垒分析师）  
> **下游消费方**：`kernel-arch`（内核态调度架构与 RFC 冻结）、`rust-c-coder`（eBPF/C 内核态与 Rust 控制面实现）

---

## 目录

1. [研究背景与核心问题定义](#1-研究背景与核心问题定义)
2. [五大操作系统调度体系深度剖析](#2-五大操作系统调度体系深度剖析)
   - [2.1 Linux CFS 与 Linux 6.6+ EEVDF](#21-linux-cfs-与-linux-66-eevdf)
   - [2.2 Linux 6.12+ `sched_ext` (SCX) 与主流开源 SCX 调度器](#22-linux-612-sched_ext-scx-与主流开源-scx-调度器)
   - [2.3 QNX Neutrino 微内核实时调度体系](#23-qnx-neutrino-微内核实时调度体系)
   - [2.4 国产服务器 OS：openEuler 24.03 LTS 混部 QoS 与可编程调度](#24-国产服务器-osopeneuler-2403-lts-混部-qos-与可编程调度)
   - [2.5 国产端侧 OS：OpenHarmony RTG 与 FFRT 任务流协同调度](#25-国产端侧-osopenharmony-rtg-与-ffrt-任务流协同调度)
   - [2.6 五大调度体系全方位定量/机理对比总表](#26-五大调度体系全方位定量机理对比总表)
3. [核心攻防问答：通用调度器的不可逾越边界与 NeuroSched-RT 破局之道](#3-核心攻防问答通用调度器的不可逾越边界与-neurosched-rt-破局之道)
   - [3.1 攻防焦点一：为何现有通用/开源调度器无法给出混部 AI 推理确定性 P99/P99.9 尾延迟上界？](#31-攻防焦点一为何现有通用开源调度器无法给出混部-ai-推理确定性-p99p999-尾延迟上界)
   - [3.2 攻防焦点二：NeuroSched-RT 的四大技术壁垒与系统级创新](#32-攻防焦点二neurosched-rt-的四大技术壁垒与系统级创新)
   - [3.3 攻防焦点三：与国产开源操作系统生态（openEuler / OpenHarmony）的协同与落地价值](#33-攻防焦点三与国产开源操作系统生态openeuler--openharmony的协同与落地价值)
4. [Linux 6.12+ `sched_ext` 核心 API 核验清单与工程避坑红线](#4-linux-612-sched_ext-核心-api-核验清单与工程避坑红线)
   - [4.1 `struct sched_ext_ops` 关键回调与配置字段核验表](#41-struct-sched_ext_ops-关键回调与配置字段核验表)
   - [4.2 核心 `scx_bpf_*` kfunc 核验与跨版本兼容矩阵（6.12 LTS vs 6.13/6.14+）](#42-核心-scx_bpf_-kfunc-核验与跨版本兼容矩阵612-lts-vs-613614)
   - [4.3 关键内置 DSQ 标识、Flags 与常量速查](#43-关键内置-dsq-标识flags-与常量速查)
   - [4.4 BPF Verifier 约束与 `kernel-arch` / `rust-c-coder` 六条工程铁律](#44-bpf-verifier-约束与-kernel-arch--rust-c-coder-六条工程铁律)

---

## 1. 研究背景与核心问题定义

随着大语言模型（LLM）推理向云-边-端全场景渗透，单一物理计算节点（如具身智能机器人域控、边缘 AI 推理一体机、高密度多租户算力服务器）正普遍承载**三类异构混合关键级（Mixed-Criticality）负载的深度共置（Co-location）**：

1. **硬实时/准实时控制与感知任务（RT-Control / Sensor Fusion）**：如高频控制回路、视觉/激光雷达前处理、语音流帧同步，要求严格的微秒级唤醒延迟与有界抖动（Jitter），单次超期即导致系统失稳或丢帧。
2. **LLM Decode 阶段任务（Latency-Jitter Sensitive）**：自回归逐 Token 生成阶段，单步迭代中 Host CPU 侧执行短突发（50~300 μs）的请求调度、Sampling、KV-Cache 元数据更新与异步 Kernel Launch（CUDA/ROCm/Ascend ACL），极度敏感于**时间片排队延迟、内存带宽争用与主机侧唤醒抖动**，直接决定 **TPOT（Time Per Output Token） / ITL（Inter-Token Latency）的 P99/P99.9 尾延迟**。
3. **LLM Prefill 与离线批处理任务（Throughput / Compute-Memory Heavy）**：长上下文 Prompt 预填充（高并发 Tokenizer、CPU 侧 MoE 专家 Offload 计算、大块 KV-Cache 搬运）以及向量索引构建、日志压缩等 Best-Effort（BE）后台任务，具有强算力吞吐冲击与缓存/内存带宽侵占特征。

当前操作系统调度领域面临尖锐的结构性断层：**通用宏内核调度器（Linux CFS/EEVDF）以统计公平性与宏观吞吐为优化目标，缺乏确定性隔离上界；传统 RTOS 微内核（QNX Neutrino）具备严密的数学确定性与分区隔离能力，却严重缺失现代 AI 异构计算栈与云原生开源生态。**

Linux 6.12 正式合入主线的 `sched_ext`（SCX）为打破这一断层提供了历史性契机。**NeuroSched-RT** 的核心使命，是在 Linux 6.12+ 生态中通过 **eBPF `sched_ext` 内核态快路径 + Rust 用户态自适应控制面**，将实时微内核的**确定性时间预算隔离（APS）、预算破产熔断（Bankruptcy）与代理优先级继承（PIP）**思想，深度融合到 **LLM 推理阶段感知与微架构拓扑隔离**之中，为混部异构 AI 负载提供可验证的 P99/P99.9 低抖动调度底座。

---

## 2. 五大操作系统调度体系深度剖析

### 2.1 Linux CFS 与 Linux 6.6+ EEVDF

#### 1. CFS 的公平模型与启发式债务
经典 CFS（Completely Fair Scheduler，`kernel/sched/fair.c`）基于加权公平排队（WFQ）近似，通过红黑树（RB-Tree）按虚拟运行时间 `vruntime` 排序，每次优先选取 `min_vruntime` 最小的可运行实体：

$$\Delta vruntime_i = \Delta t_{\text{exec}} \cdot \frac{W_0}{w_i}, \quad W_0 = \text{NICE\_0\_LOAD} = 1024$$

CFS 原生模型**只有吞吐权重 $w_i$，没有延迟维度**。为了缓解交互任务卡顿，内核陆续堆砌了 `sched_latency_ns`、`sched_min_granularity_ns`、`wakeup_granularity_ns`、`GENTLE_FAIR_SLEEPERS` 等大量脆弱的启发式补丁，导致在多核高并发混部下行为极难预测，出现严重的唤醒抖动与吞吐/时延顾此失彼。

#### 2. Linux 6.6+ EEVDF 的核心机制与数学模型
Linux 6.6 正式以 **EEVDF（Earliest Eligible Virtual Deadline First）** 替代 CFS 调度决策核心，引入“资格（Eligibility）”与“虚拟截止期（Virtual Deadline）”双维度约束：

- **加权平均虚拟时间（`avg_vruntime`）**：队列维护全局参考基准 $\bar{V}$，由 `cfs_rq` 上所有实体的权重和与虚拟时间加权计算得出，取代原先单纯依赖 `min_vruntime` 的静态偏移锚点。
- **服务滞后量（`lag` 与 `se->vlag`）**：定义实体 $i$ 应得服务与实际已得服务之差：
  $$\text{lag}_i = S(t) - s_i(t) = w_i \cdot (\bar{V} - v_i)$$
  其中 `se->vlag` 维护虚拟滞后（`update_entity_lag()` 会在睡眠/唤醒及权重变更时进行钳位防溢出）。
  - $\text{lag}_i \ge 0$（即 $v_i \le \bar{V}$）：任务落后于公平份额，被 `entity_eligible()` 判定为 **Eligible（具备运行资格）**；
  - $\text{lag}_i < 0$：任务超支了公平份额，属于 **Ineligible**，必须等待 $\bar{V}$ 推进后方能重新获得资格。
- **虚拟截止期（`se->deadline`）与基础时间片（`sysctl_sched_base_slice`）**：每个实体按其请求的切片大小 $r_i$（默认锚定 `sysctl_sched_base_slice`，典型默认值为 $3\text{ ms}$）计算虚拟截止期：
  $$v_{d,i} = v_{e,i} + \frac{r_i \cdot W_0}{w_i}$$
- **决策路径（`__pick_eevdf()`）**：在以 `deadline` 为主序、节点子树维护 `min_vruntime` 增强信息的红黑树中，筛选所有满足 `entity_eligible()` 的实体，并挑选 **最早 `deadline`** 者投入运行；配合 `SCHED_FEAT(PLACE_LAG)` 与 `SCHED_FEAT(RUN_TO_PARITY)` 保护唤醒实体并抑制无意义的高频抖动抢占。

#### 3. EEVDF 在 AI 推理混部下的结构性缺陷
尽管 EEVDF 在数学上消除了 CFS 的多数启发式补丁，但其本质仍是**虚拟时间域上的比例公平调度器**：
1. **虚拟截止期 $\neq$ 物理硬截止期**：当 Prefill 批处理或 OpenMP 线程池突发拉起数十个高权重并发线程时，物理时间到虚拟时间的流速比 $\frac{d\bar{V}}{dt} = \frac{W_0}{\sum w_k}$ 急剧放缓，导致 Decode 或实时任务的实际物理等待时间随负载规模线性放大；
2. **默认 `base_slice` 颗粒度与 `RUN_TO_PARITY` 保护引发的抢占盲区**：即使实时或 Decode 线程被唤醒，在 `RUN_TO_PARITY` 保护或无显式自定义极短 slice（用户态常规无法精细且安全地高频动态调整每个子阶段 slice）条件下，仍可能被迫等待当前运行的大计算任务走完数毫秒时间片；
3. **跨层与微架构盲视**：EEVDF 完全不感知 LLM Prefill/Decode 状态跃迁、GPU Kernel Launch 关键路径、用户态非 PI 锁持有链，以及 LLC/内存带宽/SMT 兄弟核干扰。

---

### 2.2 Linux 6.12+ `sched_ext` (SCX) 与主流开源 SCX 调度器

#### 1. `sched_ext` 内核架构与 DSQ 模型
Linux 6.12 正式合入主线的 `sched_ext`（`kernel/sched/ext.c`, `include/linux/sched/ext.h`）定义了一个新的调度类 `ext_sched_class`，允许通过 BPF `struct_ops`（`struct sched_ext_ops`）安全热插拔用户自定义 CPU 调度器：

- **调度类优先级层级**：
  $$\text{stop} > \text{dl (SCHED\_DEADLINE)} > \text{rt (SCHED\_FIFO/RR)} > \text{ext (SCHED\_EXT)} \approx \text{fair (EEVDF)} > \text{idle}$$
  - 默认全局模式下，加载 SCX 后所有 `SCHED_NORMAL` / `SCHED_BATCH` / `SCHED_IDLE` / `SCHED_EXT` 任务均交由 SCX 接管；若设置 `SCX_OPS_SWITCH_PARTIAL` 标志，则仅显式标记为 `SCHED_EXT` 策略的任务由 SCX 接管，其余仍归 EEVDF，极大便利灰度验证与精准隔离。
  - 高优先级 `RT/DL` 任务仍可抢占 SCX 占用的 CPU，内核通过 `ops.cpu_release()` 与 `ops.cpu_acquire()` 通知 BPF 调度器实时调整算力编排。
- **DSQ（Dispatch Queue）三级抽象模型**：
  - **`SCX_DSQ_GLOBAL`**：内核内置全局 FIFO 调度队列；
  - **`SCX_DSQ_LOCAL` / `SCX_DSQ_LOCAL_ON | cpu`**：每核本地运行队列，任务落入本地 DSQ 后即可由目标 CPU 直接消费执行，跳过再次调度回调，实现超低开销快路径；
  - **自定义 DSQ（`scx_bpf_create_dsq(dsq_id, node)`）**：支持创建任意逻辑分区/拓扑域队列，既可作为 FIFO 使用，也可通过 `vtime` 接口作为按 `dsq_vtime` 排序的优先级队列（内部基于红黑树实现），天然契合 NeuroSched-RT 的多级实时与 AI 阶段分级队列设计。

```mermaid
flowchart LR
    Wakeup["Task Wakeup / Enqueue"] --> SelectCPU["ops.select_cpu()"]
    SelectCPU -->|"命中空闲核 Fast-Path"| LocalDSQ["SCX_DSQ_LOCAL / LOCAL_ON"]
    SelectCPU -->|"核忙 / 需策略路由"| Enqueue["ops.enqueue()"]
    Enqueue --> CustomDSQ1["Tier-0 DSQ: RT_CRITICAL (DSQ_RT_LOCAL / Strict)"]
    Enqueue --> CustomDSQ2["Tier-1 DSQ: AI_DECODE (DSQ_DECODE_SHARED / vtime)"]
    Enqueue --> CustomDSQ3["Tier-2 DSQ: AI_PREFILL (Budget & BW Throttled)"]
    Enqueue --> CustomDSQ4["Tier-3 DSQ: BEST_EFFORT (DSQ_BE_FALLBACK)"]
    CustomDSQ1 --> Dispatch["ops.dispatch()"]
    CustomDSQ2 --> Dispatch
    CustomDSQ3 --> Dispatch
    CustomDSQ4 --> Dispatch
    Dispatch -->|"move_to_local / consume"| LocalDSQ
    LocalDSQ --> CPUExec["CPU Execution + ops.running() / stopping()"]
```

#### 2. BPF Verifier 约束与运行时安全边界
`sched_ext` 能进入主线并用于生产的关键，在于**双层安全兜底机制**：
1. **加载期静态验证（BPF Verifier）**：指令路径上限 100 万条（1M verified insns）、单帧栈上限 512 Bytes、禁止内核态浮点运算、禁止无界循环（遍历 DSQ 必须使用安全迭代器 `bpf_for_each(scx_dsq, ...)`）、强制 kptr 引用配对释放（如 `scx_bpf_get_idle_cpumask()` 必须配对 `scx_bpf_put_idle_cpumask()`），以及严格区分可睡眠钩子（如 `init`/`exit`）与持 `rq->lock` 原子钩子（如 `enqueue`/`dispatch`/`running`/`stopping`）。
2. **运行期熔断看门狗（Watchdog）**：`struct sched_ext_ops` 提供 `timeout_ms` 字段（上限默认 30,000 ms）。内核周期性巡检所有可运行任务，若任意任务滞留超过 `timeout_ms` 未获执行，或 BPF 代码主动触发 `scx_bpf_error()`，内核将瞬间强制卸载 SCX 调度器并无损回退至原生 EEVDF（同时支持 `SysRq-S` 人工紧急撤回），确保永不引发系统死锁宕机。

#### 3. 现有主流开源 SCX 调度器能力与面向 AI 混部的盲区
| 开源 SCX 调度器 | 核心机制与强项 | 在 LLM Prefill + Decode + 实时混部中的核心盲区 |
| :--- | :--- | :--- |
| **`scx_rusty`** | 多 LLC / NUMA 域划分、跨核负载均衡与缓存热亲和（Rust 控制面 + BPF 骨架），兼顾吞吐与扩展性 | 通用统计型负载均衡器；**无硬预算隔离（APS）、无关键任务抢占上界、无 AI 推理阶段感知**，Prefill 高负载仍可淹没同一 LLC 域内的 Decode 与实时线程。 |
| **`scx_lavd`** | Latency-criticality Aware Virtual Deadline；通过唤醒/等待频次与执行占比自动推断延迟敏感度，并支持 Core Compaction 节能 | **黑盒启发式推断易被欺骗**：LLM 推理框架的短忙等（spin-wait）、CUDA/NPU 异步同步及周期性 Batch 聚合常导致延迟敏感度误判；无硬预算边界与 Bankruptcy 过载熔断保护。 |
| **`scx_bpfland`** | 基于 `vruntime` 与自愿上下文切换频次倾斜保护桌面交互/音视频线程，支持混合大小核（P/E-core）拓扑优选 | 强假设“高自愿睡眠 = 高延迟敏感”；但在混部 AI 场景下，I/O 密集的日志/Prefill 数据加载线程同样频繁自愿睡眠，会错误挤占 Decode 与高频控制回路的优先槽位。 |
| **`scx_layered`** | Meta 生产级分层隔离：按 cgroup / comm / 规则划分 Layer，独立配置权重、CPU 软亲和与独占/共享策略 | **静态粗粒度匹配 + 缺少依赖继承**：难以应对同一推理服务进程内毫秒级 Prefill $\leftrightarrow$ Decode 动态状态切换；未提供跨锁/IPC 优先级继承（PIP），无法消除跨 Layer 锁争用导致的无界优先级反转。 |

---

### 2.3 QNX Neutrino 微内核实时调度体系

QNX Neutrino 是车规级自动驾驶（ISO 26262 ASIL-D）、航空航天与工业控制领域的标杆微内核 RTOS，其核心调度思想为 NeuroSched-RT 提供了最直接的理论蓝本：

1. **微内核确定性抢占底座**：
   - 将驱动、文件系统、网络协议栈全部移出内核态至用户空间独立进程，内核态执行路径极短且高度可抢占；
   - 基于静态优先级抢占调度（`SCHED_FIFO` / `SCHED_RR` / `SCHED_SPORADIC`），在确定性硬件平台上可实现微秒级（典型数微秒至十余微秒）的中断响应与线程调度切换延迟上界。
2. **APS（Adaptive Partitioning Scheduler）自适应分区调度**：
   - **滑动时间窗硬预算保障**：将系统线程划分到不同 Partition，在滑动平均窗口（Averaging Window，默认 $100\text{ ms}$）内为每个分区承诺最低保证 CPU 预算百分比 $B_k$（$\sum B_k = 100\%$）。
   - **Work-Conserving 弹性借用与过载硬收敛**：当系统轻载（存在空闲核或某分区未用满预算）时，其他高需求分区（如非实时计算）可自由借用空闲算力，最大化 CPU 利用率；一旦系统进入过载竞争，APS 瞬间切换回严格预算仲裁，保证关键分区绝不被非关键过载拖垮，避免传统静态硬分区（Fixed Partitioning / ARINC 653）的算力浪费。
3. **Critical Threads 与 Bankruptcy（关键线程与预算破产治理）**：
   - 面对极端突发的硬实时中断处理需求，APS 允许为分区内关键线程配置独立的 **Critical Budget**。系统过载时，持有 Critical Budget 的线程可按绝对优先级立即抢占并穿透普通预算限制。
   - **Bankruptcy（破产机制）**：若某分区关键线程在滑动窗口内耗尽了 Critical Budget，QNX 将其判定为设计越界或异常死循环（Bankruptcy），立即按预设策略执行治理：**Basic**（发出事件通知并将该分区标记为 out-of-budget，压制其关键特权直至窗口回落）、**Cancel**（清零其 Critical Budget，强制降级为普通调度）或 **Force Reboot**（测试阶段直接触发安全故障停机）。这从根本上解决了 Linux `SCHED_FIFO` 失控锁死整机或全局 `RT throttling` 一刀切误伤所有实时任务的顽疾。
4. **PIP（Priority Inheritance Protocol）与 Partition Inheritance（分区继承）**：
   - 在 QNX 同步消息传递（`MsgSend`/`MsgReceive`/`MsgReply`）和互斥锁（`pthread_mutex`）路径上，当高优先级 Client 请求低优先级 Server 或等待其持有的锁时，Server 不仅瞬间**继承 Client 的高优先级**（截断优先级反转），更同步**继承 Client 的 APS 分区上下文**，将服务开销精确计费到 Client 所在分区（Partition Inheritance），防止关键路径因服务端自身分区预算枯竭而卡死。
5. **QNX 的生态局限与迁移价值**：
   - QNX 为闭源商业系统，缺乏 PyTorch / vLLM / SGLang / CUDA / Ascend CANN / 云原生容器等现代 AI 推理软件栈支撑。
   - **核心启示**：无需抛弃 Linux 庞大的异构 AI 生态，只需将 QNX 的 **APS 滑动窗口预算 + Critical/Bankruptcy 熔断 + PIP/Partition 继承** 提炼为可验证的数学状态机，通过 Linux 6.12+ `sched_ext` 注入通用内核！

---

### 2.4 国产服务器 OS：openEuler 24.03 LTS 混部 QoS 与可编程调度

openEuler 是中国最具代表性的开源服务器与算力基础设施操作系统，在 **openEuler 24.03 LTS**（基于 Linux 6.6 LTS 内核）中针对云原生在离线混部构建了极具实战价值的调度体系：

1. **多优先级混部 QoS 调度（`cpu.qos_level`）**：
   - 突破了早期仅支持在线（`0`）/ 离线（`-1`）二分的局限，在 openEuler 24.03 LTS 中扩展至 **`-2 ~ 2` 五级优先级配置**，并支持通过 `qos_level_weight` / `/proc/sys/kernel/qos_level_weights` 配置跨级算力比例；
   - **跨级唤醒强抢占（Wakeup Preemption）**：高 QoS 在线业务（LC）被唤醒时，内核可直接压制低 QoS 离线任务（BE）的时间片并触发抢占，大幅降低在线请求尾延迟；
   - **多核 QoS 均衡与 SMT 同核驱逐**：感知超线程（SMT）微架构共享冲突，当高优先级在线任务运行于某物理核时，内核主动驱离或抑制同物理核 SMT 兄弟线程上的离线任务，有效缓解 L1/L2 Cache、ALU/Load-Store 执行端口的硬件干扰（配合云原生混部引擎 **Rubik** 实现节点级 QoS 闭环）。
2. **可编程调度（Programmable Scheduling）演进路线**：
   - openEuler 社区高度重视基于 eBPF 的可编程调度演进方向，推动内核原生 `cpu.qos_level`（面向通用云原生 LC/BE 混部的开箱即用基线）与 `sched_ext` 可插拔调度框架（面向 AI 推理、超低时延等垂直高阶场景）形成分层协同。
3. **在 AI 推理混部下的演进空间（空白点）**：
   - `cpu.qos_level` 锚定在静态 cgroup 目录层级，天然适合“Web 容器（LC）+ 大数据容器（BE）”的进程级粗粒度隔离；
   - 但在 LLM 推理引擎中，Prefill 与 Decode 常共享同一推理服务进程、同一线程池甚至同一批 KV-Cache 共享锁，依赖静态 `cgroup` 无法完成毫秒级阶段感知切换，且缺少类似 QNX APS 的关键预算破产降级机制与跨锁 PIP 代理继承。

---

### 2.5 国产端侧 OS：OpenHarmony RTG 与 FFRT 任务流协同调度

OpenHarmony 面向全场景智能终端、车机与具身边缘设备，其调度架构的核心亮点在于打破“应用框架—用户态运行时—内核调度器”三层割裂，形成 **FFRT + RTG + Frame Aware** 贯通设计：

1. **内核态 RTG（Related Thread Group，关联线程组）**：
   - 解决传统 Linux 单线程独立负载追踪（PELT）无法识别“多协作线程构成同一关键链路”的痛点；
   - 将强耦合的关键线程（如 UI 主线程、渲染线程、音视频解码线程）编入同一 RTG，在内核层执行**组级聚合负载统计与趋势预测**、**优选异构大小核 Cluster（如大核/超大核绑定）**以及**组驱动定向调频（OPP Scaling）**，从根源消除“单线程负载看似不高、但整条串行链路卡顿掉帧”的现象。
2. **用户态 FFRT（Function Flow Runtime，函数流并发引擎）**：
   - 用**数据驱动任务图（Task DAG：`in_deps` / `out_deps`）**替代粗放的 `pthread` 直接创建模型；
   - 通过用户态轻量级协程将高并发任务收敛至受控 Worker 线程池，消除“线程风暴”导致的内核上下文切换抖动；
   - 内建多级 QoS（`UserInteractive` / `UserInitiated` / `Utility` / `Background`），由全局资源调度子系统（Resource Schedule Service）结合帧感知插件（Frame Aware）动态拉高前台关键 Worker 线程的内核 QoS 与 RTG 归属。
3. **对 NeuroSched-RT 的启发与互补边界**：
   - OpenHarmony 架构深耕于端侧固定帧周期（60/120Hz，即 16.6ms / 8.3ms）的流畅度与功耗平衡，尚不覆盖多租户 AI 推理混部的硬预算分区（APS）及 Prefill/Decode 显存-主机协同抢占；
   - 但其**“任务链路成组（RTG）”与“负载-频率联动（Cluster 优选 + OPP 定向拉频）”**思想极具迁移价值——NeuroSched-RT 可利用 `sched_ext` 提供的 `scx_bpf_cpuperf_set()` 与自定义群组 DSQ，将 LLM Decode 链路及其关键驱动提交线程编组协同，在边缘具身智能场景实现端-核-频一体化确定性保障。

---

### 2.6 五大调度体系全方位定量/机理对比总表

| 对比维度 | Linux CFS / 6.6+ EEVDF | Linux 6.12+ 原生 `sched_ext` 及主流开源 SCX (`rusty`/`lavd`/`bpfland`/`layered`) | QNX Neutrino 微内核 RTOS | openEuler 24.03 LTS (`cpu.qos_level` + Rubik) | OpenHarmony (RTG + FFRT) | **NeuroSched-RT (本方案目标)** |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **核心调度范式** | 虚拟时间比例公平（`vruntime` / `vlag` / `deadline` 增强红黑树） | BPF `struct_ops` 可插拔 DSQ 模型；主流开源侧重拓扑均衡/启发式交互/静态分层 | 绝对优先级抢占 + APS 滑动窗预算 + Critical/Bankruptcy + 同步 IPC 继承 | 内核态 5 级 cgroup QoS (`-2~2`) + 唤醒抢占 + SMT 驱逐 + 演进可编程调度 | 用户态 DAG 协程 (FFRT) + 内核关联线程组 (RTG) + 帧感知调频 | **SCX 内核态 APS 预算隔离 + AI 阶段状态机 + 轻量 PIP + SMT/LLC/调频协同** |
| **延迟确定性模型** | **统计公平（无物理硬上界）**；等待时间随并发权重和线性漂移 | 取决于策略；现有开源均为软启发式或静态权重，**无硬预算上界** | **强确定性微秒级抢占上界**（典型 $< 20\ \mu\text{s}$），过载按硬预算收敛 | 强在线保护（跨级抢占压制离线），但同级内仍回归 EEVDF 公平排队 | 端侧帧周期级保障（8.3~16.6 ms 帧率确定性），弱多租户硬隔离 | **面向 RT 与 Decode 的有界低抖动**（过载下通过硬预算+瞬时抢占锁定 P99/P99.9 上界） |
| **过载防饿死与熔断** | 公平份额防饿死，但牺牲实时尾延迟；`SCHED_FIFO` 靠粗粒度 RT Throttling（易发 50ms 抖动） | 内核 Watchdog（`timeout_ms` $\le 30\text{s}$）保底防死机，但策略层缺少细粒度过载熔断 | **Critical Budget + Bankruptcy**（Basic 限流 / Cancel 清零 / Reboot），精确治理越界 | 离线压制（Throttle）保护在线，缺少关键任务自越界细粒度破产降级 | QoS 队列分流与 Worker 池收敛，控制并发线程总数 | **毫秒级 APS 滑动窗 + Bankruptcy 软熔断降级** + SCX Watchdog 双保险 |
| **优先级反转防护 (PIP)** | 仅 `FUTEX_LOCK_PI` 支持内核 PI；普通 mutex、跨进程 IPC、AI 运行时锁无防护 | 现有主流 SCX（`rusty`/`lavd`/`layered`）**均未内置跨锁/跨层 PIP 机制** | **原生全链路 PIP + Partition Inheritance**（IPC 与 Mutex 同步继承优先级与计费分区） | 无专门针对用户态 AI 锁/混部链路的跨级代理继承 | 局部关键路径依赖感知，非通用多租户内核态 PIP | **eBPF 轻量化 Proxy PIP + 分区计费继承**（追踪关键锁/依赖，截断无界阻塞链） |
| **微架构/硬件协同 (SMT/LLC/Freq)** | 基础 NUMA/Cache 拓扑亲和 + `schedutil` 被动调频 | `rusty`/`bpfland` 具备 LLC/大小核感知；`lavd` 支持 Core Compaction | 强核绑定（Runmask）+ 最小内核态污染，依赖静态工程规划 | **SMT 同核驱逐** + 多核 QoS 均衡（领先的服务器混部硬件隔离） | **RTG 组级负载预测 + 异构大核优选 + 定向 OPP 调频** | **SMT 兄弟核隔离 (`idle_smtmask`) + LLC 域分组 + `scx_bpf_cpuperf_set` 阶段联动拉频** |
| **LLM 推理阶段感知** | **无（语义盲区）** | **无**（`lavd` 启发式易误判，`layered` 仅静态 cgroup/comm） | **无**（且缺少现代异构 AI 推理软件栈） | **无**（停留在进程/容器级静态 QoS） | 面向图形/多媒体/端侧算子 DAG，非 LLM Prefill/Decode 动态阶段机 | **原生双模感知**（显式轻量化 Phase Hint + 内核态短突发运行画像，毫秒级热切换） |
| **安全边界与部署侵入性** | 内核原生，不可热更新；定制策略需重编译内核 | **零内核侵入热插拔**；BPF Verifier 静态验证 + Watchdog 故障自动回退 | 微内核进程隔离安全性极高，但闭源商业绑定 | 需发行版定制内核补丁（openEuler 原生集成） | 需 OpenHarmony 定制内核与北向框架协同 | **零内核修改、热加载、CO-RE 跨 6.12+ 运行**，原生兼容 openEuler/上游 Linux |

---

## 3. 核心攻防问答：通用调度器的不可逾越边界与 NeuroSched-RT 破局之道

### 3.1 攻防焦点一：为何现有通用/开源调度器无法给出混部 AI 推理确定性 P99/P99.9 尾延迟上界？

> **评委常见尖锐追问**：*“Linux 6.6 已经有 EEVDF 了，也可以用 `SCHED_FIFO` 或 `cgroups` 绑核，开源社区也有 `scx_lavd` 和 `scx_layered`，为什么它们做不到在 LLM Prefill + Decode + 实时任务混部下保证确定性 P99/P99.9 尾延迟上界？”*

我们在内核调度机理层面将其解构为**四大结构性根因（Four Root Causes）**，缺一不可：

#### 根因一：时间片与虚拟截止期漂移（Slice & Virtual Deadline Drift）
- **EEVDF 的虚拟时间弹性陷阱**：EEVDF 的虚拟截止期 $v_{d,i} = v_{e,i} + \frac{r_i W_0}{w_i}$ 定义在虚拟时间轴 $\bar{V}(t)$ 而非物理墙钟 $t$ 上。当混部节点上有 $N$ 个 Prefill 计算线程（如 Tokenizer / CPU-offload MoE / 数据预处理）同时处于可运行状态时，总权重 $W_{\text{total}} = \sum_{j=1}^N w_j$ 激增，单个 Decode 控制线程或实时任务的**物理排队等待上界**退化为 $O\left(\frac{W_{\text{total}}}{w_{\text{decode}}} \cdot \text{base\_slice}\right)$。在默认 `sysctl_sched_base_slice = 3ms` 与 `RUN_TO_PARITY` 保护下，仅数个突发线程即可将原本只需 $100\ \mu\text{s}$ 的 Decode Kernel Launch 推迟至 $10\sim 30\text{ ms}$，直接击穿 P99/P99.9 ITL/TPOT 目标。
- **启发式 SCX 的误判失稳**：`scx_lavd` / `scx_bpfland` 试图用历史自愿睡眠占比和唤醒频次推断延迟敏感度。但在 LLM 推理中，高性能引擎为了压缩同步开销常采用短时忙等（busy-polling CUDA/NPU completion）或微秒级批处理轮询，致使推理关键线程在启发式指标上被误判为“CPU-bound 吞吐线程”而遭降权。

#### 根因二：优先级反转与无界阻塞链（Unbounded Priority Inversion & Lock Holding）
- **原生静态优先级（`SCHED_FIFO`/`SCHED_RR`）的双重死穴**：
  1. **缺少预算边界导致“饿死”或“锯齿停顿”**：若将 Decode/RT 线程简单设为 `SCHED_FIFO`，一旦突发死循环或高密度请求占满核，会彻底饿死内核 `kworker`、网卡软中断或驱动回收线程；若依赖 Linux 内核默认的 `sched_rt_runtime_us = 950000 / sched_rt_period_us = 1000000` 全局 RT Throttling，则每当配额触顶，**所有实时线程会被全局强行挂起整整 $50\text{ ms}$**，直接制造灾难性的 P99.9 毛刺！
  2. **跨优先级锁与驱动资源导致的无界反转**：现代 AI 推理服务高度依赖共享数据结构——如 KV-Cache Block Manager 互斥锁、Python GIL、C++ 内存池锁、共享内存 RingBuffer 锁以及 GPU/NPU 驱动 `ioctl` 临界区。当一个低优先级/BE 线程持有上述普通非 PI 锁时，高优先级 Decode/RT 线程进入阻塞等待；此时中优先级 Prefill 批处理线程持续抢占持锁的低优先级线程，导致**高优先级任务被任意数量的中优先级任务间接无限期阻塞**。CFS、EEVDF 与现有开源 SCX（`scx_rusty`/`scx_lavd`/`scx_layered`）在调度器层均缺乏轻量级代理优先级继承（PIP）与分区预算继承机制。

#### 根因三：微架构级资源争用干扰（LLC / Memory Bandwidth / SMT / GPU Submit Contention）
- **CPU 时间片公平 $\neq$ 硬件执行速度确定**：LLM Decode 是典型的 **Memory-Bandwidth Bound** 阶段（每生成一个 Token 都伴随权重或 KV-Cache 跨总线/内存访问，在 CPU 推理或异构 Offload 场景下尤为突出），而实时控制回路极度依赖 **L1/L2/LLC 缓存热命中**；与之相反，Prefill 和离线批处理任务会吞吐数百 MB 至 GB 级的激活张量与中间缓冲区，构成强烈的“缓存杀手（Cache Thrasher）”。
- **SMT 与跨 NUMA 放大效应**：通用调度器将逻辑核（Hyper-Thread）近乎等价对待。若将 Prefill 线程与 Decode/RT 线程调度到同一物理核的两个 SMT 逻辑线程上，二者争抢同一套 L1i/L1d Cache、ROB 重排序缓冲与执行发射端口，实测可导致关键路径执行耗时暴涨 1.5x~3x；同时在多路 NUMA 架构下，一次不合理的跨 Node 迁移即可引发远程内存访问与 LLC 失效雪崩，使单步执行时间呈现严重右偏长尾。

#### 根因四：缺乏推理阶段感知的语义鸿沟（Semantic Gap of Inference Phase Dynamics）
- **同一进程内的毫秒级角色突变**：传统云原生混部假设“一个进程/容器对应一种恒定 QoS（在线或离线）”，这也是 openEuler `cpu.qos_level` 与 `scx_layered` 静态规则的前提。但 LLM 推理（特别是 Continuous Batching + Chunked Prefill 引擎如 vLLM / SGLang / llama.cpp）彻底打破了这一静态假设：
  - 同一推理 Worker 线程在 $t_0 \sim t_0 + 40\text{ ms}$ 可能正在执行重负载 Prompt 预处理与 Prefill 计算（应受预算约束，防止挤占实时控制回路）；
  - 紧接着在 $t_0 + 40\text{ ms}$ 转入 Decode 阶段，每隔 $10\sim 20\text{ ms}$ 突发执行 $100\ \mu\text{s}$ 的极低延迟采样与算子下发（此时必须立即进入高优先、短抢占、无 SMT 干扰的快通道）；
  - 随后又可能触发后台 KV-Cache Swap/Offload（应降级为带宽受控的低优通道）。
- **语义盲区必然导致策略失效**：通用内核调度器与静态分层调度器只能观测到固定的 `PID` 与历史 CPU 利用率，滞后数个调度周期才能“事后察觉”负载变化，绝无可能实现面向 LLM 阶段跃迁的零延迟精准护航。

```mermaid
flowchart TD
    Problem["混部 AI 推理 P99/P99.9 尾延迟不可控"]
    Problem --> R1["根因 1: 虚拟截止期漂移 (EEVDF 权重膨胀与 3ms base_slice 抢占盲区)"]
    Problem --> R2["根因 2: 优先级反转与无界阻塞 (非 PI 锁链与 SCHED_FIFO 50ms 锯齿)"]
    Problem --> R3["根因 3: 微架构资源争用 (SMT 兄弟核冲突与 Prefill 冲刷 LLC/内存带宽)"]
    Problem --> R4["根因 4: 推理阶段语义鸿沟 (同进程 Prefill 与 Decode 毫秒级跃迁不可见)"]

    R1 --> S1["NeuroSched-RT 解法 1: QNX APS 滑动窗硬预算 + 分级 DSQ + 强抢占 Kick"]
    R2 --> S2["NeuroSched-RT 解法 2: Critical Bankruptcy 软熔断 + eBPF Proxy PIP 分区继承"]
    R3 --> S3["NeuroSched-RT 解法 3: SMT 物理核驱离 (idle_smtmask) + LLC 域隔离 + 定向拉频"]
    R4 --> S4["NeuroSched-RT 解法 4: 双模推理阶段感知 (Phase Hint + 内核短突发画像)"]
```

---

### 3.2 攻防焦点二：NeuroSched-RT 的四大技术壁垒与系统级创新

针对上述四大根因，NeuroSched-RT 确立了差异化、难以被简单参数调优替代的**四大核心技术壁垒**：

1. **壁垒一：微内核 APS 确定性时间预算模型在 `sched_ext` 内核态的定点无锁化重构**
   - 将 QNX Neutrino 的 **APS（Adaptive Partitioning）+ Critical Budget + Bankruptcy** 机制提炼为纯定点整数算术状态机（完全满足 BPF Verifier 无浮点、512B 栈与低开销约束），部署于 `sched_ext` 热路径；
   - **四级分层 + 弹性借用**：建立 Tier-0 `RT_CRITICAL`（`DSQ_RT_LOCAL` 硬/软实时控制）、Tier-1 `AI_DECODE`（`DSQ_DECODE_SHARED` 推理 Decode 低抖动保障）、Tier-2 `AI_PREFILL`（带带宽/预算节流的 `DSQ_PREFILL_THROTTLED`）与 Tier-3 `BEST_EFFORT`（`DSQ_BE_FALLBACK` 离线批处理）四类逻辑通道；在滑动窗口内（如 $20\sim 100\text{ ms}$）维护各分区物理纳秒预算与定点防饥饿老化机制，空闲期 Work-Conserving 充分释放给 `AI_PREFILL`/`BEST_EFFORT` 提升吞吐，过载期瞬时收敛至硬预算并用 `SCX_ENQ_PREEMPT` / `SCX_KICK_PREEMPT` 强制抢占；
   - **Bankruptcy 软熔断替代 RT Throttling**：当关键分区超支 Critical Budget 时，仅对该单一异常分区执行精细降级并向 Rust 控制面上报事件，既杜绝全机饿死，又彻底消除 Linux 全局 50ms RT Throttling 导致的“连坐式”尾延迟尖峰。

2. **壁垒二：双模耦合的 LLM 推理阶段感知闭环（Explicit Hint + Implicit Telemetry）**
   - **显式零拷贝语义通告（Explicit Phase Hint）**：在用户态提供极轻量化 Rust/C SDK 及 eBPF `uprobe`/共享内存 Map 接口，推理引擎（llama.cpp / vLLM / SGLang）或仿真器在切换 `PREFILL` $\leftrightarrow$ `DECODE` $\leftrightarrow$ `KV_OFFLOAD` 瞬间写入 `BPF_MAP_TYPE_TASK_STORAGE` 或共享状态表，耗时 $< 100\text{ ns}$、零系统调用开销；
   - **隐式内核态行为画像（Implicit Fallback）**：针对未集成 SDK 的黑盒推理负载，内核态在 `ops.running()` / `ops.stopping()` 钩子中采用定点 EWMA 持续追踪单次运行 burst 长度、唤醒间隔周期与自愿让出特征，自动识别短突发高敏感的 Decode 驱动线程与长突发算力密集的 Prefill 线程，由 Rust 控制面周期校准分类阈值。

3. **壁垒三：面向混部共享资源的轻量级有界链代理优先级继承（Bounded-Chain PIP & Partition Inheritance）**
   - 借鉴 QNX 的 PIP 与分区继承思想，在 `sched_ext` 之上叠加轻量级锁/依赖追踪路径（挂钩关键 futex/KV-Cache 锁/GPU 提交队列锁或显式关键区标注）：当高优先级 `RT_CRITICAL` 或 `AI_DECODE` 线程阻塞于某一持锁者 `owner_tid` 时，eBPF 在有界深度（如 $D_{\max}=8$，带环路检测以严格通过 BPF Verifier 静态校验）内将 `owner_tid` 的有效调度级别临时跃迁至等待者级别，并路由至高优 DSQ 且将其消耗计入等待者所在 APS 分区预算；一旦嵌套锁释放立即精准还原，彻底截断中优先级 `AI_PREFILL` 线程引发的无界优先级反转链。

4. **壁垒四：SMT 物理核隔离 + 显存/LLC 带宽令牌桶 + 阶段联动调频的微架构确定性护航**
   - 吸收 openEuler SMT 驱逐与 OpenHarmony RTG 调频精髓：在 `ops.select_cpu()` 阶段，针对 `RT_CRITICAL` 与 `AI_DECODE` 任务优先查询 `scx_bpf_get_idle_smtmask()` 选择**整颗物理核完全空闲（双 SMT 兄弟均空闲）**且命中上次 L3 LLC 缓存热窗口（`cache_hot_ns`）的核心；当必须抢占时优先避让正在运行 `RT_CRITICAL`/`AI_DECODE` 的物理核兄弟线程，禁止将 `AI_PREFILL`/`BEST_EFFORT` 放置到其 SMT 对端；同时结合显存/LLC 带宽感知令牌桶将超限 `AI_PREFILL` 节流至 `DSQ_PREFILL_THROTTLED`；
   - 同步调用 `scx_bpf_cpuperf_set()`，在 `AI_DECODE` 与 `RT_CRITICAL` 线程切入运行瞬间将目标核目标性能拉升至 `SCX_CPUPERF_ONE`，而在纯 `BEST_EFFORT` 执行时平滑回落，避免 `schedutil` 调频爬坡滞后带来的冷启动延迟抖动。

---

### 3.3 攻防焦点三：与国产开源操作系统生态（openEuler / OpenHarmony）的协同与落地价值

NeuroSched-RT 并非脱离国产底座的孤立学术原型，而是精准卡位国产操作系统迈向“AI 原生确定性底座”的关键缺口：

1. **赋能 openEuler 服务器与边缘算力生态（补齐云-边 AI 混部拼图）**：
   - openEuler 24.03 LTS 虽已具备成熟的 `cpu.qos_level`（`-2~2`）与 Rubik 在离线混部框架，但面对国产昇腾（Ascend）/鲲鹏异构集群上的大模型推理混部，急需从“静态容器级 QoS”跃升至“AI 算子/阶段感知的微秒级确定性调度”；
   - NeuroSched-RT 采用**零内核侵入的 eBPF `sched_ext` + Rust 控制面架构**，高度契合 openEuler 可编程调度（Programmable Scheduling）技术演进路线，既可通过 `SCX_OPS_SWITCH_PARTIAL` 与现有调度体系平滑共存，又可直接集成进 openEuler 的 AI 容器/推理节点底座，为国产大模型基础设施提供自主可控的低抖动调度插件。
2. **联动 OpenHarmony 端侧与具身智能生态（补齐混合关键级硬隔离能力）**：
   - 在智能座舱、人形机器人与工业边缘终端中，端侧大模型（SLM/VLM）正与实时控制/传感器融合运行于同一异构 SoC 之上；
   - NeuroSched-RT 借鉴并兼容 OpenHarmony RTG（关联线程组）与 FFRT（任务流依赖）的分组/调频理念，进一步补齐了端侧 AI 混部所亟需的 **QNX 级 APS 硬预算与 Bankruptcy 故障隔离能力**，探索出一条“Linux/openEuler/OpenHarmony 共性内核能力 + 微内核实时理论”的国产开源融合创新路径。

---

## 4. Linux 6.12+ `sched_ext` 核心 API 核验清单与工程避坑红线

> **致 `kernel-arch` 与 `rust-c-coder`**：本节所有内核结构、回调签名、kfunc 名称与跨版本变更均已针对 Linux 6.12 上游主线及 6.13/6.14+ 演进进行核验，请以此作为 RFC 冻结与编码实现的唯一 API 基准，**严禁臆造或混用未校验的内核符号**。

### 4.1 `struct sched_ext_ops` 关键回调与配置字段核验表

在 eBPF C 代码中通过 `SEC(".struct_ops.link")` 注册 `struct sched_ext_ops` 实例（**唯一必填字段为 `name`**，其余回调均按需实现）：

| 字段 / 回调 | 核验 C 原型 / 类型 | 执行上下文与锁特征 | 在 NeuroSched-RT 中的推荐职责 |
| :--- | :--- | :--- | :--- |
| **`name`** | `char name[SCX_OPS_NAME_LEN]` | 静态元数据 | 必填，如 `"neurosched_rt"`（须符合 BPF 对象命名规范）。 |
| **`flags`** | `u64` | 静态配置标志 | 推荐支持 `SCX_OPS_KEEP_BUILTIN_IDLE`（复用内核空闲追踪位图）及按 CLI 参数可选开启 `SCX_OPS_SWITCH_PARTIAL`（仅接管 `SCHED_EXT` 策略任务，便于对比基准测试）。 |
| **`timeout_ms`** | `u32` | Watchdog 阈值（上限 30000 ms） | 建议研发态设 `3000`~`5000` ms，生产态设 `5000`~`10000` ms，防止策略异常卡死宿主机。 |
| **`init`** | `s32 (*init)(void)` | **可睡眠（Sleepable）** | 调用 `scx_bpf_create_dsq()` 初始化四级自定义 DSQ（`DSQ_RT_LOCAL` / `DSQ_DECODE_SHARED` / `DSQ_PREFILL_THROTTLED` / `DSQ_BE_FALLBACK` 及各 LLC 域队列）；初始化 APS 窗口与带宽令牌桶全局参数。 |
| **`exit`** | `void (*exit)(struct scx_exit_details *ei)` | 可睡眠，卸载时触发 | 将退出原因（正常卸载 / Watchdog 超时 / `scx_bpf_error`）回传给 Rust 控制面打印诊断。 |
| **`init_task`** | `s32 (*init_task)(struct task_struct *p, struct scx_init_task_args *args)` | 任务创建或切入 SCX 时 | 通过 `bpf_task_storage_get(..., BPF_LOCAL_STORAGE_GET_F_CREATE)` 初始化每任务上下文（APS 分区 ID、推理阶段、PIP 提升状态、EWMA burst 画像）。 |
| **`exit_task`** | `void (*exit_task)(struct task_struct *p, struct scx_exit_task_args *args)` | 任务退出或离场时 | 清理统计计数、回收残留 PIP 代理提升标记。 |
| **`select_cpu`** | `s32 (*select_cpu)(struct task_struct *p, s32 prev_cpu, u64 wake_flags)` | 唤醒快路径（原子上下文） | 核心拓扑路由：RT/Decode 优先通过 `scx_bpf_get_idle_smtmask()` + `scx_bpf_test_and_clear_cpu_idle()` 抢占完全空闲物理核并直接直插 `SCX_DSQ_LOCAL` 快路径；否则返回目标核交由 `enqueue`。 |
| **`enqueue`** | `void (*enqueue)(struct task_struct *p, u64 enq_flags)` | 持 `rq->lock`（原子上下文） | 读取任务 APS 剩余预算、Bankruptcy 标志、LLM Phase 与 PIP 有效优先级，计算 `slice` 与 `vtime`，投递至对应分级 DSQ；对高优 RT/Decode 必要时触发 `SCX_ENQ_PREEMPT` 或 `scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT)`。 |
| **`dequeue`** | `void (*dequeue)(struct task_struct *p, u64 deq_flags)` | 持 `rq->lock`（原子上下文） | 可选；用于精确追踪任务离队阻塞原因或维护各分区活跃任务计数。 |
| **`dispatch`** | `void (*dispatch)(s32 cpu, struct task_struct *prev)` | 持 `rq->lock`（原子上下文） | CPU 本地 DSQ 为空时触发。按严格优先级与 APS 预算/带宽水位仲裁顺序依次从 `Tier-0 RT_CRITICAL` $\rightarrow$ `Tier-1 AI_DECODE` $\rightarrow$ `Tier-2 AI_PREFILL` $\rightarrow$ `Tier-3 BEST_EFFORT` 拉取任务到本地执行（Work-Conserving 弹性借用在此闭环）。 |
| **`running`** | `void (*running)(struct task_struct *p)` | 持 `rq->lock`（原子上下文） | 记录任务开始执行的纳秒时间戳 `exec_start_ns`；若为 `RT_CRITICAL` 或 `AI_DECODE`，联动调用 `scx_bpf_cpuperf_set(cpu, SCX_CPUPERF_ONE)` 瞬间拉频。 |
| **`stopping`** | `void (*stopping)(struct task_struct *p, bool runnable)` | 持 `rq->lock`（原子上下文） | 计算本次物理执行耗时 `delta_ns`，扣减所属（或 PIP 继承的）APS 分区滑动窗口预算；检测 Critical Budget 是否触发 Bankruptcy；更新定点 EWMA 运行 burst 长度（区分短突发 Decode 与长计算 Prefill）。 |
| **`tick`** | `void (*tick)(struct task_struct *p)` | 时钟中断上下文（原子） | 毫秒级检查当前运行的 Prefill/BE 任务是否耗尽预算或高优队列是否积压，必要时清零 `p->scx.slice = 0` 触发即刻抢占让出。 |
| **`cpu_release`** | `void (*cpu_release)(s32 cpu, struct scx_cpu_release_args *args)` | CPU 被更高类（RT/DL）抢占时 | 感知物理核被系统高优 RT/DL 抢占，重新分流该核本地队列或更新空闲拓扑状态。（*注：需关注 6.14+ 后续演进是否调整，做好 CO-RE 防护*）。 |
| **`cpu_acquire`** | `void (*cpu_acquire)(s32 cpu, struct scx_cpu_acquire_args *args)` | CPU 归还给 SCX 时 | 恢复该核进入 NeuroSched-RT 调度池参与分发。 |

---

### 4.2 核心 `scx_bpf_*` kfunc 核验与跨版本兼容矩阵（6.12 LTS vs 6.13/6.14+）

> **⚠️ 极其关键的工程排雷（必须对齐！）**：Linux 6.12 首次合入 `sched_ext` 后，上游社区在 **Linux 6.13** 对 DSQ 入队与消费类 kfunc 进行了大规模命名规范化重构（`dispatch/consume` $\rightarrow$ `dsq_insert/dsq_move`），并在 **Linux 6.14** 新增了高性能时钟 `scx_bpf_now()`。若目标运行环境同时涵盖 **Linux 6.12 LTS** 与 **6.13/6.14+ 最新内核**，`rust-c-coder` 必须引入兼容宏层（参考内核 `tools/sched_ext/include/scx_common.bpf.h` 的 `___compat` 或 `bpf_ksym_exists()` 模式）！

| 功能分类 | Linux 6.12 原生 kfunc 名称 | Linux 6.13 / 6.14+ 演进名称 | 核心语义与使用约束 |
| :--- | :--- | :--- | :--- |
| **DSQ 创建/销毁** | `scx_bpf_create_dsq(u64 dsq_id, s32 node)`<br>`scx_bpf_destroy_dsq(u64 dsq_id)` | 同左（保持稳定） | 在 `ops.init()`（sleepable 上下文）创建自定义 FIFO/vtime DSQ；`node` 可传 `NUMA_NO_NODE (-1)` 或特定 NUMA 节点 ID。 |
| **FIFO 入队** | `scx_bpf_dispatch(p, dsq_id, slice, enq_flags)` | **`scx_bpf_dsq_insert(p, dsq_id, slice, enq_flags)`** *(6.13 重命名)* | 将任务 `p` 附带时间片 `slice`（ns）插入指定 DSQ；6.13~6.16 提供 `___compat` 过渡别名，6.17+ 彻底移除旧名。 |
| **vtime 排序入队** | `scx_bpf_dispatch_vtime(p, dsq_id, slice, vtime, enq_flags)` | **`scx_bpf_dsq_insert_vtime(p, dsq_id, slice, vtime, enq_flags)`** *(6.13 重命名)* | 按 `vtime` 升序插入自定义 DSQ（同一 DSQ 内不可混用 FIFO 与 vtime 插入！），适合 `DSQ_DECODE_SHARED` 的虚拟截止期微排序。 |
| **从 DSQ 消费至本地核** | `scx_bpf_consume(u64 dsq_id)` | **`scx_bpf_dsq_move_to_local(u64 dsq_id)`** *(6.13 重命名)* | 在 `ops.dispatch()` 中弹出 `dsq_id` 队首任务至当前 CPU 本地 DSQ；**严禁在持有任何 BPF spinlock 时调用**。 |
| **跨 DSQ 搬移任务** | `scx_bpf_dispatch_from_dsq(...)`<br>`scx_bpf_dispatch_vtime_from_dsq(...)` | **`scx_bpf_dsq_move(...)`**<br>**`scx_bpf_dsq_move_vtime(...)`** *(6.13 重命名)* | 配合 `bpf_for_each(scx_dsq, p, dsq_id, flags)` 迭代审视并精准搬移队列中任务（例如跨核窃取或按 PIP 提权移出旧队列）。 |
| **队列长度探测** | `scx_bpf_dsq_nr_queued(u64 dsq_id)` | 同左 | O(1) 返回指定 DSQ 当前排队任务数，用于负载均衡、APS 拥塞判别与 `tick()` 抢占决策。 |
| **空闲核选取（默认）** | `scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle)` | 保持可用（社区逐步鼓励结合 `pick_idle_cpu` 自定义） | 快速按内核默认逻辑找寻空闲核，返回目标 CPU 并设置 `*is_idle`。 |
| **空闲核与 SMT 位图** | `scx_bpf_pick_idle_cpu(cpus_allowed, flags)`<br>`scx_bpf_test_and_clear_cpu_idle(s32 cpu)`<br>`scx_bpf_get_idle_cpumask()`<br>`scx_bpf_get_idle_smtmask()`<br>`scx_bpf_put_idle_cpumask(const cpumask)` | 同左 | **微架构隔离核心接口**：`get_idle_smtmask()` 获取整颗物理核全空闲的 SMT 掩码，`test_and_clear_cpu_idle()` 原子认领核；`get_*` 返回的 kptr **必须**在同路径配对调用 `scx_bpf_put_idle_cpumask()`，否则被 BPF Verifier 拒绝。 |
| **跨核抢占唤醒** | `scx_bpf_kick_cpu(s32 cpu, u64 flags)` | 同左 | 向目标 `cpu` 发送重调度 IPI；传入 `SCX_KICK_PREEMPT` 强制打断目标核当前低优任务并触发 `ops.dispatch()`。 |
| **任务状态与核查询** | `scx_bpf_task_cpu(const struct task_struct *p)`<br>`scx_bpf_task_running(const struct task_struct *p)` | 同左 | 安全查询任务当前所在 CPU 及是否正处于核上运行状态（可用于 PIP 提权时决定是否发 `kick_cpu`）。 |
| **定向频率缩放** | `scx_bpf_cpuperf_set(s32 cpu, u32 perf)` | 同左 | 对接 `schedutil`，以 `[0, SCX_CPUPERF_ONE]` 线性尺度直接设定 `cpu` 性能档位（实现 Decode/RT 切入瞬间拉满频率）。 |
| **高精度低开销时钟** | *6.12/6.13 无此 kfunc，使用 `bpf_ktime_get_ns()`* | **`scx_bpf_now()`** *(Linux **6.14** 新增)* | 复用 `rq` 已更新缓存时钟避免冗余硬件 TSC 读取；**兼容写法**：优先用 `bpf_ksym_exists(scx_bpf_now)` 动态分支，6.12/6.13 自动回退 `bpf_ktime_get_ns()`。 |
| **诊断与安全熔断** | `scx_bpf_error(fmt, ...)` | 同左 | 发现不变量破坏时触发结构化诊断日志并安全卸载 SCX 回退 EEVDF。 |

---

### 4.3 关键内置 DSQ 标识、Flags 与常量速查

1. **内置 DSQ IDs**：
   - `SCX_DSQ_GLOBAL`：内核内置全局 FIFO DSQ；
   - `SCX_DSQ_LOCAL`：当前执行 CPU 的本地 DSQ；
   - `SCX_DSQ_LOCAL_ON | cpu`：指定远端目标 `cpu` 的本地 DSQ；
   - **自定义 DSQ ID 规范**：自定义 ID 严禁置位高标志位（`SCX_DSQ_FLAG_BUILTIN` 保留给内置队列），推荐采用紧凑的低位正整数命名空间（如 `0x1001` = `DSQ_RT_LOCAL`, `0x1002` = `DSQ_DECODE_SHARED`, `0x1003` = `DSQ_PREFILL_THROTTLED`, `0x1004` = `DSQ_BE_FALLBACK`，按 LLC 域展开时可采用 `(tier << 8) | llc_id`）。
2. **入队 Flags（`enq_flags`）**：
   - `SCX_ENQ_PREEMPT`：插入本地 DSQ 时立刻清零当前运行任务时间片、隐含 `SCX_ENQ_HEAD` 并唤醒目标 CPU 强制抢占；
   - `SCX_ENQ_HEAD`：插入目标 DSQ 队头而非队尾（适用于 PIP 提权任务或硬实时抢占）；
   - `SCX_ENQ_WAKEUP`：标识任务由阻塞态唤醒入队（而非时间片耗尽重排）。
3. **Kick Flags（`scx_bpf_kick_cpu`）**：
   - `SCX_KICK_IDLE`：仅在目标 CPU 空闲时唤醒，不打断正在运行的任务；
   - `SCX_KICK_PREEMPT`：强制向目标 CPU 触发重调度抢占（RT / Decode 抢占低优 Prefill/BE 核的关键武器）；
   - `SCX_KICK_WAIT`：同步等待目标 CPU 完成响应（热路径慎用，避免跨核自旋延迟放大）。
4. **Slice 常量**：
   - `SCX_SLICE_DFL`：默认 20 ms（**对 AI 混部过长！** NeuroSched-RT 应按级别精细化定片：例如 `RT_CRITICAL` 设 $0.5\sim 1\text{ ms}$ 配合抢占、`AI_DECODE` 设 $0.5\sim 2\text{ ms}$、`AI_PREFILL` 设 $2\sim 4\text{ ms}$、`BEST_EFFORT` 设 $1\sim 2\text{ ms}$ 以便快速让渡）；
   - `SCX_SLICE_INF`：无限时间片（**高危**，仅限完全可控且必主动让出的极特殊场景，否则极易触发 Watchdog 卸载）。

---

### 4.4 BPF Verifier 约束与 `kernel-arch` / `rust-c-coder` 六条工程铁律

为避免设计文档在编码与内核加载阶段遭遇 BPF Verifier 拒绝或高并发死锁，特冻结以下**六条工程铁律**：

1. **铁律一（零浮点 + 定点整数算术）**：
   - eBPF 字节码严禁任何浮点运算。APS 滑动时间窗预算比率、Bankruptcy 阈值、EWMA 运行时长画像必须统一使用 **Q10（`<< 10`）或纯纳秒整型运算**；所有除法分母必须在分支内静态证明 `> 0`。
2. **铁律二（Per-Task 存储首选 `BPF_MAP_TYPE_TASK_STORAGE`）**：
   - 任务级上下文（所属 APS 分区、当前推理阶段 `Phase`、PIP 代理优先级、最近 burst 均值）必须存入 `BPF_MAP_TYPE_TASK_STORAGE`（在 `ops.init_task()` 预创建）。相比全局 `BPF_MAP_TYPE_HASH`，它具备 O(1) 指针直达、零哈希冲突锁争用、随 `task_struct` 销毁自动释放内存的绝对优势，同时规避了 512B 栈空间超限问题。
3. **铁律三（严守 `rq->lock` 与 BPF 自旋锁禁令）**：
   - `ops.enqueue` / `ops.dispatch` / `ops.running` / `ops.stopping` 均在内核持有 `rq->lock` 的原子上下文下执行；**严禁在持有 `bpf_spin_lock` 期间调用 `scx_bpf_consume()` / `scx_bpf_dsq_move_to_local()` / `scx_bpf_kick_cpu()`**，且应尽量以 Per-CPU Array（`BPF_MAP_TYPE_PERCPU_ARRAY`）+ 原子加减（`__sync_fetch_and_add`）替代全局自旋锁，避免多核缓存行乒乓（Cache Line Bouncing）。
4. **铁律四（Bankruptcy 永不永久饿死原则——防 Watchdog 误杀）**：
   - 当某一关键分区触发 Bankruptcy 熔断时，**严禁无限期拒绝调度其队列任务**（否则滞留超过 `timeout_ms` 将导致内核 Watchdog 误判调度器死锁并强制卸载整个 NeuroSched-RT！）。正确设计是在 Bankruptcy 窗口内将其降级路由至 `DSQ_BE_FALLBACK` 或保底分配极低比例的“救生时间片”（Liveness Floor，如 1%~2%，配合防饥饿老化上界 $T_{\text{starve\_max}} \ll \text{timeout\_ms}$），既严厉遏制超支干扰，又绝对保证活性通过 Watchdog 校验。
5. **铁律五（CO-RE 跨 6.12 / 6.13+ 统一编译兼容层）**：
   - 建议在 `bpf/include/scx_compat.bpf.h` 中统一封装 `ns_dsq_insert()`、`ns_dsq_insert_vtime()`、`ns_dsq_move_to_local()` 与 `ns_now_ns()`，利用 `bpf_ksym_exists()` / `___compat` 适配 6.12 LTS 与 6.13/6.14+，确保同一 Rust + `libbpf-rs` 可执行产物在选手开发机、评测机与 openEuler 新内核环境下零修改通过验证加载。
6. **铁律六（严格限制热路径指令数与迭代上界）**：
   - 尽管 BPF Verifier 上限为 100 万条验证路径，但在 `select_cpu` / `enqueue` / `dispatch` 纳秒级热路径上，任何循环（如遍历 LLC 域或 `bpf_for_each(scx_dsq, ...)`）必须设置**极小的静态常数跳出上限**（如最多扫描 4~8 个候选核或任务），将复杂全局重平衡、策略热更新与指标聚合（Prometheus/JSONL 遥测）彻底下沉至 **Rust 用户态控制面**（每 $10\sim 50\text{ ms}$ 异步巡检刷新 BPF Map），确保内核态快路径调度开销控制在亚微秒至微秒级。

---

> **报告结论**：NeuroSched-RT 立足于 Linux 6.12+ `sched_ext` 工业级可扩展调度基座，精准填补了 EEVDF、现有开源 SCX、QNX 商业微内核以及国产 openEuler/OpenHarmony 在“异构 AI 推理动态混部确定性低抖动调度”上的能力空白。上述机理剖析与核验 API 清单已具备冻结 RFC 并进入架构设计与代码实现的全部前置条件。
