# NeuroSched-RT 技术白皮书

**融合实时微内核思想的面向异构 AI 推理混部负载的确定性低抖动调度框架（Linux 6.12+ eBPF `sched_ext` + Rust/C 双轨 1:1 架构）**

| 文档属性 | 内容 |
| :--- | :--- |
| **参赛作品名称** | NeuroSched-RT：面向异构 AI 推理混部负载的确定性低抖动内核调度框架 |
| **目标赛事** | 中国研究生操作系统开源创新大赛（最高荣誉奖 / 一等奖申报白皮书） |
| **作者 / 维护者** | 周宏宝（北京邮电大学人工智能学院研一，GitHub: [`ZhouHongbao-cpu`](https://github.com/ZhouHongbao-cpu)） |
| **架构基准** | `RFC-001 v1.1-frozen`（ABI `0x00010000`） |
| **开源许可** | 内核 eBPF 态 `GPL-2.0-only` / 共享 ABI 双许可 / 用户态与仿真核 `Apache-2.0` |
| **数据来源口径声明** | 本文档全部定量压测数据严格区分：**性能评测数据 100% 源自本机实测的高精度多核周期级仿真引擎（`sim_core/cpp_engine`）输出**；**Linux 6.12+ / openEuler 真机路径提供完整规范可审计的 eBPF 源码（`kernel_scx/`）、15 条 BPF Verifier 红线自审表与实操部署手册**，绝不混标数据口径。 |

---

## 摘要

随着大语言模型（LLM）推理向具身智能机器人域控、边缘 AI 一体机与高密度多租户算力集群加速下沉，单一多核节点普遍承载**硬/软实时控制环路（RT-Control）**、**访存与尾延迟极度敏感的 LLM Decode 阶段**、**算力与带宽密集的 LLM Prefill 阶段**以及**后台离线批处理任务**的深度混部。然而，当前操作系统调度领域面临尖锐的结构性断层：Linux 6.6+ EEVDF 等通用宏内核调度器追求虚拟时间轴上的统计公平，缺乏物理尾延迟确定性上界与微架构带宽隔离；现有开源 `sched_ext` 调度器（`scx_rusty` / `scx_lavd` / `scx_bpfland` / `scx_layered`）缺乏跨锁优先级继承与推理阶段动态感知；而 QNX Neutrino 等商业实时微内核虽具备严密的确定性隔离理论，却缺失现代异构 AI 推理与云原生开源生态。

本文提出并实现了 **NeuroSched-RT**——一种零内核侵入、基于 Linux 6.12+ `sched_ext`（SCX）的确定性低抖动异构调度框架。NeuroSched-RT 将微内核实时调度理论提炼为纯 64 位无锁整数定点状态机，确立了四大系统级技术壁垒：
1. **4 级异构任务域 + QNX APS 50 ms 滑动窗与 Bankruptcy 软熔断**：保留 Work-Conserving 高吞吐的同时，用带 Liveness Floor 的单域软熔断替代 Linux 全局 50 ms RT Throttling 锯齿停顿，并保证永不触发 SCX Watchdog 误杀；
2. **双模耦合的 LLM 推理阶段感知闭环**：结合 `< 100 ns` 零拷贝 Explicit Phase Hint 与内核态定点 EWMA 隐式画像，跨越传统进程/cgroup 静态 QoS 的语义鸿沟；
3. **有界链优先级继承（Bounded-Chain PIP，`D_max = 8`）+ 分区计费继承（Partition Inheritance）**：覆盖 KV-Cache / GPU Queue / IPC Ring 共享锁，配合栈上环路检测与定长 `held_locks[8]` 嵌套解锁恢复，在满足 BPF Verifier 静态校验的前提下截断无界优先级反转；
4. **每 LLC 域显存/Cache 带宽感知令牌桶 + SMT 物理核隔离 + 防乒乓负载均衡**：以压力标量 $P_{\text{load}} = 2 N_{\text{rt}} + N_{\text{dec}}$ 驱动全右移补充速率与 25% 迟滞水位（`8,192 / 24,576`），将节流态同 LLC 并发 Prefill 锁死在 $\le 1$ 核，抑制访存延迟膨胀 $\alpha_{\text{neuro}} \le 1.25\times$；同步协同 `idle_smtmask` 物理核隔离与 `scx_bpf_cpuperf_set()` 阶段拉频。

在理论侧，本文给出了 Tier-0/Tier-1 显式最坏响应时间（WCRT）不动点定理、零饥饿上界 $T_{\text{starve\_max}}$ 证明及 BPF Verifier $O(1)/O(D_{\max})$ 复杂度证明。在工程侧，构建了共享同一份 `neuro_abi.h`（编译期 `static_assert` 零隐式填充校验）的 **Linux 6.12+ eBPF 内核轨 + C++20 周期级仿真轨 + Rust 1:1 对等核心**。

> **核心实测收益摘要（高精度多核仿真引擎 `sim_core/cpp_engine` 5 组随机种子、214 次忠实公平基线实测）**：
> - **核心 AI+实时混部（`ai_rt_mixed`）**：相比忠实还原的 Linux 6.6+ EEVDF（含跨核 `vruntime/vlag` 重基址与唤醒抢占），`Tier-0 RT_CRITICAL` P99 从 `1.898 ms` 降至 **`1.247 ms`（↓ 34.3%）**、P99.9 从 `2.945 ms` 降至 **`1.450 ms`（↓ 50.8%）**；`Tier-1 AI_DECODE` P99 从 `4.233 ms` 降至 **`3.103 ms`（↓ 26.7%）**；综合 SLA 违约率从 `1.01%` 压缩至 **`0.03%`（↓ 97.5%）**，吞吐保持 `1189.2 tasks/s`（零损耗）。
> - **极端突发尖峰（`burst_spike`）**：在海量 Prefill 浪涌下，`AI_DECODE` P99 从忠实 EEVDF 的 `32.844 ms`（真实 950ms FIFO `40.882 ms`）骤降至 **`3.347 ms`（↓ 89.8%）**，P99.9 从 `49.296 ms` 锁死在 **`3.973 ms`（↓ 91.9%）**；`RT_CRITICAL` P99.9 从 `8.819 ms` 降至 **`1.463 ms`（↓ 83.4%）**；SLA 合规有效吞吐（Goodput）反超 EEVDF **+30.0%**（`1060.0` vs `815.3 tasks/s`）。
> - **纯批处理无损耗反超（`batch`）**：通过分级 APS Bankruptcy 防批作业误杀，Prefill P99 达到 **`21.657 ms`**（优于忠实 EEVDF `23.953 ms`），BE 最大等待 `12.19 ms`，**SLA 违约 `0.00%`**，吞吐 `589.9 tasks/s`。
> - **9 组 7 位开关消融与反 DVFS 偏袒核验**：`burst_spike` 剥离 PIP (`0x7D`) 使 Decode P99 暴涨 **`+877.6%`**（`3.347 -> 32.722 ms`）、P99.9 暴涨 **`+1362.2%`**；剥离带宽令牌桶 (`0x7B`) 使 Decode P99 退化 **`+21.7%`**、BE MaxWait 恶化 **3.0×**；`ai_rt_mixed` 剥离 SMT (`0x5F`) 使 Decode P99 退化 **`+18.9%`**、SLA 违约飙升 **11.7×**；**即使彻底关闭定向拉频（`no_cpuperf 0x3F`），`ai_rt_mixed` 与 `burst_spike` 仍全面胜出全部基线**。
> - **安全护栏与热路径开销**：全量 **`214` 次**串行仿真（含 `stress_10k` 10,800 任务极限压测）**死锁恒为 0**、4 大主场景全部种子 **未完成滞留恒为 0**；红队饥饿毒杀（`adversarial_starvation`）下守规 BE **168/168 零饿死（最大等待 `12.18 ms`）**，迁移率仅 `6.90%` 且总完成任务数（`1,417`）反超 EEVDF（`884`）与 Static-Prio（`1,382`）；单次调度决策平均开销仅 **`65.1 ~ 119.1 ns/op`**（P99 `120.0 ~ 240.0 ns/op`），仅占 RFC 定理 3 `2,000 ns` 硬上界的 12%。

---

## 第 1 章 引言与问题定义

### 1.1 异构 AI 推理混部的时代挑战

现代智能计算底座已从“单一批处理或单一在线 Web 服务”演进为“**实时控制 + 交互式 LLM 推理 + 高吞吐预填充 + 离线运维**”四态深度交织的混合关键级（Mixed-Criticality）形态。四种负载在 CPU 执行粒度、缓存局部性、内存带宽占用与 SLA 敏感维度上呈现剧烈冲突：

- **Tier-0 `RT_CRITICAL`（硬/软实时控制与感知）**：单次计算短、周期性强，要求亚毫秒至 $1\sim 2\text{ ms}$ 截止期零违约，单次超期即可引发机器人运控失稳或传感器丢帧。
- **Tier-1 `AI_DECODE`（LLM 自回归逐 Token 生成）**：单步 Host 侧调度、采样、KV-Cache 元数据更新与异步 Kernel Launch 仅持续 $0.3\sim 3\text{ ms}$，本质受限于 **Memory/LLC 带宽与唤醒抖动**，直接决定用户体验核心指标 **TPOT（Time Per Output Token）P99 / P99.9**。
- **Tier-2 `AI_PREFILL`（长上下文 Prompt 预填充）**：持续 $5\sim 50\text{ ms}$ 的高密度计算与大张量搬运，剧烈冲刷共享 L3 Cache（LLC）与 DDR/HBM 内存控制器带宽，追求首字延迟 **TTFT** 与多核吞吐最大化。
- **Tier-3 `BEST_EFFORT`（离线批处理与后台运维）**：模型 Checkpoint、日志压缩、数据预处理等，允许让渡优先级，但必须保证**零饥饿（Zero Starvation）**与最低持续进展。

### 1.2 现有五大调度体系的边界与四大结构性根因

我们在前期深度调研报告 [`TECH_BENCHMARK_AND_INNOVATION.md`](TECH_BENCHMARK_AND_INNOVATION.md) 中系统对标了 **Linux CFS/6.6+ EEVDF**、**Linux 6.12+ `sched_ext` 主流开源调度器**（`scx_rusty`/`scx_lavd`/`scx_bpfland`/`scx_layered`）、**QNX Neutrino 微内核 RTOS**、**国产服务器 OS openEuler 24.03 LTS** 与 **国产端侧 OS OpenHarmony (RTG + FFRT)**，提炼出通用调度器无法锁定 AI 混部 P99/P99.9 尾延迟的**四大结构性根因**：

1. **虚拟截止期与时间片漂移**：EEVDF 的虚拟截止期定义在虚拟时间轴 $\bar{V}(t)$ 上，当突发 Prefill 导致总权重和 $W_{\text{total}}$ 激增时，物理排队等待呈 $O((W_{\text{total}}/w_{\text{dec}})\cdot \text{base\_slice})$ 膨胀；配合默认 `3 ms` `base_slice` 与 `RUN_TO_PARITY` 保护，制造严重抢占盲区；而 `scx_lavd`/`scx_bpfland` 的自愿睡眠启发式易被 CUDA/NPU 短忙等欺骗。
2. **跨锁无界优先级反转与 50 ms RT Throttling 锯齿**：KV-Cache Allocator 锁、GPU Stream 提交锁与 IPC RingBuffer 锁多为非 PI 锁，低优持锁者被中优 Prefill 抢占引发无界阻塞；而原生 `SCHED_FIFO` 依赖全局 `950ms/1000ms` RT 限流，触顶时全机实时线程连坐挂起 `50 ms`，直接击穿 P99.9。
3. **微架构共享资源干扰盲区**：CPU 时间片公平不等于执行速度确定。多核 Prefill 并发冲刷 LLC 与内存总线、或落入与 Decode/RT 相同的物理核 SMT 兄弟线程，实测可将 Decode 执行耗时放大 $2\times\sim 5\times$。
4. **推理阶段动态跃迁的语义鸿沟**：Continuous Batching + Chunked Prefill 引擎中同一 Worker 线程在毫秒内完成 `Prefill <-> Decode` 切换，超越了 `cgroup`（如 openEuler `cpu.qos_level` 与 `scx_layered`）进程级静态分类的表达极限。

---

## 第 2 章 NeuroSched-RT 系统总体架构

### 2.1 全景架构与双轨 1:1 设计哲学

NeuroSched-RT 采用**控制面与数据面解耦**的架构（全景见 [`docs/diagrams/neurosched_architecture.svg`](diagrams/neurosched_architecture.svg)）：

![NeuroSched-RT 系统全景架构图](diagrams/neurosched_architecture.svg)

- **内核态数据面（`kernel_scx/scx_neurosched.bpf.c`）**：零内核补丁侵入，注册 Linux 6.12+ `struct sched_ext_ops`，全部热路径保持 $O(1)/O(D_{\max})$、纯 64 位整数零浮点、无全局自旋锁；通过 `include/scx_compat.bpf.h` 的 `bpf_ksym_exists()` CO-RE 封装无缝兼容 Linux 6.12 LTS、6.13 与 6.14+。
- **用户态控制面（`kernel_scx/scx_neurosched_user.c` / Rust Control Plane）**：负责加载 BPF Skeleton、下发 400 字节 `neuro_sched_cfg` 与 7 位消融开关 `flags`、接收 `< 100 ns` 推理阶段显式通告（`task_tier_map` / `cgroup_tier_map`），并以 $10\sim 50\text{ ms}$ 异步巡检遥测指标，杜绝冷路径逻辑污染内核热路径。
- **双轨 1:1 共享 ABI 与验证体系**：`kernel_scx/include/neuro_abi.h` 定义全部零隐式填充结构体，由 `kernel_scx/`、`sim_core/cpp_engine/` 与 `sim_core/rust_core/` 直接共享并经编译期 `static_assert` / `const_assert` 强校验尺寸与偏移完全一致；五大纯整数决策函数保持 bit-for-bit 等价。

### 2.2 4 级异构任务域与分层 DSQ 拓扑

系统内部采用 Higher-is-Better 的 10 位无符号整数优先级空间 $[0, 1023]$，通过严密的不等式划定隔离护城河：

| 层级 | 枚举标识 | 基础优先级 | 动态区间 | 基础时间片 | APS 保障占比 | 主目标 DSQ |
| :--- | :--- | :---: | :---: | :---: | :---: | :--- |
| **Tier-0** | `NEURO_TIER_RT_CRITICAL` | `900` | `[800, 999]` | `1 ms` | `250‰` | `SCX_DSQ_LOCAL` (`PREEMPT`) / `0x100` |
| **Tier-1** | `NEURO_TIER_AI_DECODE` | `650` | `[500, 849]` | `2 ms` | `400‰` | `DSQ_DECODE_SHARED(llc)` (`0x200+llc`) |
| **Tier-2** | `NEURO_TIER_AI_PREFILL` | `400` | `[250, 620]` | `4 ms` / 节流 `1.5 ms` | `250‰` | `0x300+llc` / `0x400+llc` |
| **Tier-3** | `NEURO_TIER_BEST_EFFORT` | `150` | `[50, 380]` | `2 ms` | `100‰` | `DSQ_BE_FALLBACK` (`0x500`) |

**关键隔离不变量**：防饥饿救济优先级 `rescue_prio = 880` 严格满足 `849 < 880 < 900`，确保进入 `DSQ_RESCUE (0x101)` 的低域救济任务既能快速超越常规 Decode/Prefill 获得 `1 ms` 救济片，又**绝对不可干扰处于保障预算内的 Tier-0 实时任务**。

所有自定义策略 DSQ 统一采用单调无损 `vtime_key` 编码（严禁与 FIFO 混用）：
$$\text{vtime\_key} = \big((1023 - \text{eff\_prio}) \ll 48\big)\ \big|\ \big((\text{enqueue\_ts\_ns} \gg 10)\ \&\ (2^{48}-1)\big)$$
该编码恒落在 $[0, 2^{58}) \subset [0, 2^{62})$，彻底规避 `sched_ext` 带符号 64 位 `vtime` 比较回绕，且在同优先级下维持连续运行约 **9.13 年**（$2^{48} \times 1.024\ \mu\text{s} \approx 2.882 \times 10^8\text{ s}$）不回绕的严格 FIFO 序。

---

## 第 3 章 四大核心技术创新与形式化确定性理论

### 3.1 协同抑制 Decode P99 尾延迟的时序机理

![APS + PIP + 带宽令牌桶抑制 Decode P99 尾延迟时序机理图](diagrams/neurosched_pipeline_pip_bw.svg)

如上图所示，当混合关键级负载面临“共享 KV-Cache 锁争用 + 4 核 Prefill 带宽冲击 + 周期性硬实时抢占”三重叠加时，传统 EEVDF 陷入无界优先级反转与 $3.5\times$ 总线膨胀；而 NeuroSched-RT 的三大微内核治理引擎严密咬合，将端到端尾延迟锁死在确定性包络之内。

### 3.2 零浮点整数定点老化与 QNX APS 域预算保护

1. **纯位移定点老化与债务半衰**：使用 `>> 20` 近似毫秒刻度、Q10 斜率（`>> 10`）合成老化增益 `age_boost` 与超支惩罚 `debt_pen`，非运行态每经历 $2^{24}\text{ ns} \approx 16.78\text{ ms}$ 对 `debt_ns` 执行一次右移半衰（`>> decay_steps`），全路径零浮点、零变量除法、静态无溢出。
2. **QNX APS 50 ms 滑动窗与 Bankruptcy 软熔断**：
   - 空闲期严格遵循 **Work-Conserving（法则 A）**，允许 Prefill/BE 自由借用全核空闲算力；
   - 拥塞期一旦高域耗尽窗口保障核时 `domain_budget_ns[d]`，立即放行具备 `APS_GUARANTEED` 的低域夺回保障份额（**法则 B**）；
   - 单任务超支 `task_quota_ns[d]` 且域超支时，触发 **APS Bankruptcy 软熔断（法则 C）**，累记 `debt_ns`、折半时间片并降级路由，同时保留 **Liveness Floor（法则 D）**，彻底替代 Linux 50 ms 全局 RT Throttling 并绝对避免触发 5 s SCX Watchdog。

### 3.3 Bounded-Chain PIP（`D_max = 8`）与 Partition Inheritance

针对 `NEURO_LOCK_KV_CACHE`、`NEURO_LOCK_GPU_QUEUE` 与 `NEURO_LOCK_IPC_RING` 等共享锁：
- **有界链传播与栈上检环**：`neuro_pip_boost_chain()` 使用 `#pragma unroll` 固定展开 `D_max = 8` 跳，利用 32 字节栈数组 `visited[8]` 完成 $O(D_{\max}^2)$ 环路检测（最多 36 次整型比较），发现死锁环路立即置位 `NEURO_LF_DEADLOCK_DETECTED` 并返回 `-EDEADLK`；触达 8 跳安全截断并遥测计数。
- **Partition Inheritance（分区计费继承）**：提权瞬间同步置位 `NEURO_TF_PIP_BILLING` 并将等待者所属域编码入 `owner->flags` 的 `bit 8..9`，在 `stopping()` 中将持锁者代理执行耗时精确计入高优等待者所在 APS 分区，防止低优持锁者因原域预算枯竭发生“预算反转”。
- **定长嵌套解锁与计费域精准回退**：`neuro_task_ctx` 内嵌定长 `held_locks[8]`，同时零破坏复用 `neuro_lock_ctx.flags` 空闲高位（`NEURO_LF_INHERITED_VALID` / `NEURO_LF_INHERITED_TIER_MASK`）记录每把锁最高优等待者所属域。解锁时固定 8 步重扫剩余持锁的 `(inherited_prio, inherited_tier)` 取最大值并精准覆写 `NEURO_TF_PIP_TIER_MASK`（释放 RT 锁后剩余 Decode 锁立刻从 Tier-0 回退至 Tier-1）；锁移交新 `owner` 时同步激活继承与计费域。

### 3.4 显存/Cache 带宽感知令牌桶与微架构协同

1. **压力驱动的纯右移令牌桶**：每 LLC 域维护 64 字节对齐的 `neuro_bw_bucket`（容量 `65,536`，无压补充 `16,384/ms`，兜底 `1,024/ms`）。根据实时压力标量 $P_{\text{load}} = 2 N_{\text{rt}} + N_{\text{dec}}$ 通过纯右移分四档降速（`R_base`, `>>1`, `>>2`, `>>4`）；采用下水位 `8,192`（12.5%）与上水位 `24,576`（37.5%）构成的 **25% 迟滞防抖带**，进入 `NEURO_BW_THROTTLED` 后将 Prefill 路由至 `DSQ_PREFILL_THROTTLED(llc)`（时间片缩至 `1.5 ms`）并锁死并发门控 `active_prefill_cnt < max_throttled_conc (1)`；一旦 $P_{\text{load}} == 0$ 或回充至上水位，立即主动 `SCX_KICK_IDLE` 唤醒空闲核满血恢复吞吐。
2. **SMT 隔离 + 阶段拉频 + 防乒乓**：在 `select_cpu()` 为 RT/Decode 优先通过 `scx_bpf_get_idle_smtmask()` 认领全空闲物理核（并严格配对 `scx_bpf_put_idle_cpumask()`）；在 `running()` 调用 `scx_bpf_cpuperf_set(cpu, SCX_CPUPERF_ONE)` 消除调频爬坡抖动；以 `cache_hot_ns`、`mig_cooldown_ns = 5 ms`（含 Tier-0 与防饥饿破窗例外）、`mig_imbalance_thresh = 2` 与 `steal_max_probes = 4`（最小间隔 `500 μs`）全面抑制跨核乒乓迁移。

### 3.5 核心形式化定理总结（完整闭合证明见 `RFC-001 v1.1` 第 2.3 / 3.3 节）

- **引理 1（带宽受控膨胀界，含过渡期）**：稳态节流下同 LLC 域访存膨胀系数严格受限于 $\alpha_{\text{neuro}} \le 1 + \kappa_{\text{bw}} \cdot K_{\text{pf}}^{\text{throt}} \le 1.25\times \ll \alpha_{\text{unbounded}}$，冷启动切换过渡膨胀严格受控于单次节流/tick 边界项 $\Delta_{\text{bw}}^{\text{trans}}$。
- **引理 2（有界 PIP 阻塞上界）**：在无环路、锁图链深 $\le D_{\max}=8$ 且计入同级等待队列数 $Q_L$ 与单作业获锁次数 $K_{\text{acq},i}$ 前提下，优先级反转阻塞时间严格有界。
- **定理 1 & 定理 2（Tier-0 / Tier-1 确定性 WCRT 不动点，含多核 Carry-in）**：区分 $m_0=1$ 精确 RTA 与 $m_0>1$ 经典 $(m_0-1)$-Carry-in 安全包络；在准入条件 $U_1^{\text{eff}} \le B_1$ 与收敛条件下，Tier-0 与 Tier-1 最坏响应时间收敛于有限正不动点，常规 Prefill/BE 对 Decode 排队时间零额外贡献。
- **定理 3（调度器静态复杂度上界）**：全部内核回调最坏复杂度 $O(1)/O(D_{\max})$，$C_{\text{bpf}}^{\max} < 2\ \mu\text{s}$，远低于 BPF Verifier 100 万条指令上限。
- **定理 4（显式闭式零饥饿上界 $T_{\text{starve\_max}}$）**：消去 $\Delta_{\text{res}}$ 循环依赖并纳入 $(1 - B_0)^{-1}$ 与并发救援批次效应，导出显式闭式零饥饿双上界（代入默认参数为 `119.83 ms` / `500 ms`，均远低于 `5,000 ms` Watchdog 阈值）。

---

## 第 4 章 双轨 1:1 工程实现与 BPF Verifier 安全审计

### 4.1 精确对齐的共享数据结构（ABI `0x00010000`）

| 结构体 | 精确尺寸 | 对齐要求 | 内核态映射 / 作用 |
| :--- | :---: | :---: | :--- |
| `neuro_task_ctx` | `128 B` | 8B (2 Cache Lines) | `BPF_MAP_TYPE_TASK_STORAGE`，零 Hash 锁争用，自动随任务回收 |
| `neuro_cpu_ctx` | `128 B` | `64 B` | `BPF_MAP_TYPE_PERCPU_ARRAY`，彻底消除多核 False Sharing |
| `neuro_bw_bucket` | `128 B` | `64 B` | 每 LLC 域独立带宽令牌桶状态与迟滞节流统计 |
| `neuro_lock_ctx` | `64 B` | `64 B` | 受管共享锁上下文（`owner_pid`, `inherited_prio`, `max_chain_depth_seen`） |
| `neuro_sched_cfg` | `400 B` | 8B | 全局超参数与 7 位消融开关 `flags (0x7F)` |
| `neuro_aps_domain_state` | `64 B` | `64 B` | 50 ms 滑动窗全局域账本（无锁 CAS 推进 `aps_epoch`） |

### 4.2 15 条 BPF Verifier 红线与跨内核 CO-RE 兼容

`kernel_scx/` 逐条兑现 `RFC-001 v1.1` 第 7.6 节冻结的 **`[V-01]`~`[V-15]`** 全部安全约束（含 `[V-15]` 选核与入队全路径强校验 `bpf_cpumask_test_cpu(cpu, p->cpus_ptr)`、`.runnable()` ↔ `.quiescent()` 精确成对快照记账、per-LLC `bpf_spin_lock` 仅包纯标量且锁外唤醒、`__noinline` 有界 PIP 子程序），并通过 `kernel_scx/BPF_VERIFIER_AUDIT.md` 实施行号级自审，同时提供宿主机 C11 严格告警测试套件（`make host-audit`，`gcc -O2 -Wall -Wextra -Werror -std=c11`）验证 ABI、逻辑桩与 kptr 0 泄漏。

针对 Linux 6.12 LTS 到 6.13/6.14+ 的上游演进，`include/scx_compat.bpf.h` 利用 `bpf_ksym_exists()` 自动适配 `scx_bpf_dsq_insert*` / `scx_bpf_dsq_move_to_local` / `scx_bpf_now`，确保同一编译产物跨内核版本无缝加载，并通过 `.timeout_ms = 5000` Watchdog 与 `SysRq-S` 保障生产安全零死机。

---

## 第 5 章 实验评估与深度定量分析

> **⚠️ 实验环境与数据口径严正声明**：本章所有定量数据与 300 DPI 实验图表，均 **100% 源自本机真实编译运行高精度多核周期级仿真引擎（`sim_core/cpp_engine/build/neurosched_sim.exe`）产生的真实输出**（每组配置均执行多随机种子独立运行取统计均值与极值），绝无任何硬编码或虚构成分。Linux 6.12+ / openEuler 真机实操验证方法详见 [`docs/LINUX_REAL_MACHINE_DEPLOYMENT.md`](LINUX_REAL_MACHINE_DEPLOYMENT.md)。

### 5.1 实验配置与对照基线

| 配置项 | 本机实测参数 |
| :--- | :--- |
| **仿真引擎与编译器** | `sim_core/cpp_engine/build/neurosched_sim.exe`（MinGW-W64 `g++ 16.2.0 -O3 -std=c++20 -Wall -Wextra -Werror`） |
| **宿主机环境** | Windows 11 (`AMD64 Family 25 Model 80`, Python `3.14.6`) |
| **模拟微架构拓扑** | **8 逻辑 CPU 核 / 2 个独立 LLC/NUMA 域**（含 SMT 兄弟干扰、`schedutil` 5 ms 降频滞回、非线性带宽争用建模） |
| **仿真窗口时长** | 各场景标准默认时长（常规 `2000 ms` / `adversarial_pingpong` `1500 ms` / `stress_10k` `3000 ms`） |
| **随机种子与运行总次** | 5 组独立确定性种子 `[42, 1337, 2025, 4096, 8192]` 统计稳健均值 ± 标准差（精确串行执行 **`214` 次** = 主场景 80 + 9 组消融 90 + 护栏 44，耗时 `10.35 s`） |

对照策略全部严格遵循基线公平原则，在同一周期级物理引擎下同台竞技：
- **`fifo`**：传统实时 FIFO 队列，严格执行 Linux 默认 **`950 ms / 1000 ms`**（95% 总核时）全局 RT Throttling 配额；
- **`eevdf`**：完整忠实还原 Linux 6.6+ EEVDF（`avg_vruntime` + `vlag` + `eligible` + `virtual deadline` + `base_slice = 3 ms` + **跨核迁移 `vruntime/vlag` 重基址归一化** + **`wakeup_preempt()` 唤醒抢占** + **`prev_cpu`/同 LLC 亲和**）；
- **`static_prio`**：传统静态优先级调度（无 PIP、无防饥饿老化、无带宽令牌桶）；
- **`neurosched_rt` (`0x7F`)**：完整 NeuroSched-RT 调度框架（并在消融中单列 **`no_cpuperf 0x3F`** 验证剥离拉频后的纯调度收益）。

### 5.2 四大工业级场景全量性能对比

| 场景 | 调度策略 | RT P99 / P99.9 (ms) | Decode P99 / P99.9 (ms) | Prefill P99 (ms) | BE MaxWait (ms) | 综合 SLA 违约率 | 吞吐 (tasks/s) | 迁移率 | 开销 Avg/P99 (ns) |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`batch`** | FIFO (950ms限流) | — | — | 17.680 | 32.61 | 0.00% | 590.2 | 81.60% | 51.6 / 140.0 |
| | Linux EEVDF | — | — | 23.953 | 17.24 | 0.00% | 590.0 | 13.90% | 76.0 / 200.0 |
| | Static-Prio | — | — | 56.494 | 1973.50 | 16.26% | 563.8 | 68.80% | 85.1 / 280.0 |
| | **NeuroSched-RT** | — | — | **21.657** | **12.19** | **0.00%** | **589.9** | 17.04% | 119.1 / 220.0 |
| **`chat_stream`** | FIFO (950ms限流) | — | 4.069 / 5.005 | 18.494 | 2.74 | 0.87% | 934.0 | 84.24% | 47.3 / 100.0 |
| | Linux EEVDF | — | 3.972 / 4.825 | 18.514 | 2.87 | 0.79% | 934.0 | 19.40% | 60.2 / 120.0 |
| | Static-Prio | — | 4.427 / 5.443 | 20.000 | 2.93 | 1.51% | 933.8 | 34.44% | 49.4 / 100.0 |
| | **NeuroSched-RT** | — | **2.872 / 3.561** | **18.104** | **2.11** | **0.04%** | **934.1** | 34.90% | 86.2 / 200.0 |
| **`ai_rt_mixed`** | FIFO (950ms限流) | 1.566 / 1.909 | 3.929 / 4.620 | 18.220 | 7.50 | 0.49% | 1189.1 | 84.57% | 44.1 / 100.0 |
| | Linux EEVDF | 1.898 / 2.945 | 4.233 / 5.537 | 18.198 | 3.08 | 1.01% | 1189.1 | 26.33% | 46.9 / 100.0 |
| | Static-Prio | 1.547 / 1.791 | 4.132 / 4.863 | 19.333 | 8.51 | 0.61% | 1189.1 | 38.96% | 44.4 / 100.0 |
| | **NeuroSched-RT** | **1.247 / 1.450** | **3.103 / 3.901** | 18.244 | 6.56 | **0.03%** | **1189.2** | 39.88% | 65.1 / 120.0 |
| **`burst_spike`** | FIFO (950ms限流) | 1.461 / 2.662 | 40.882 / 69.785 | 188.196 | 202.95 | 5.91% | 1102.8 | 78.63% | 41.2 / 120.0 |
| | Linux EEVDF | 4.451 / 8.819 | 32.844 / 49.296 | 204.383 | 168.45 | 26.08% | 1102.8 | 17.68% | 46.7 / 123.8 |
| | Static-Prio | 1.448 / 2.035 | 6.023 / 13.856 | 204.402 | 227.36 | 7.27% | 1102.8 | 65.75% | 44.8 / 120.0 |
| | **NeuroSched-RT** | **1.324 / 1.463** | **3.347 / 3.973** | 218.040 | **10.76** | **3.89%** | **1102.9** | 36.22% | 78.0 / 240.0 |

> **关键发现**：在全部 4 大主场景（所有 5 种子均 `unfin = 0, deadlocks = 0`）中，NeuroSched-RT 不仅在 `ai_rt_mixed`（RT P99 ↓34.3%、Decode P99 ↓26.7%、SLA 违约 ↓97.5%）和 `burst_spike`（Decode P99.9 从 `49.296 ms` 锁死至 `3.973 ms` ↓91.9%、Goodput +30.0%）大幅领先忠实 EEVDF 与真实 950ms FIFO，而且在纯批处理 `batch` 场景中实现了 **Prefill P99 `21.657 ms` 与 BE MaxWait `12.19 ms` 全面优于 EEVDF**、SLA 违约 `0.00%` 的无损耗表现！

![4 大场景 4 策略分位尾延迟对比](../benchmarks/figures/fig1_4scenarios_tail_latency.png)

![核心混部与突发场景响应延迟 CDF 曲线](../benchmarks/figures/fig2_latency_cdf_comparison.png)

### 5.3 多核调度真实甘特图与抢占/节流机理验证

![EEVDF vs NeuroSched-RT 真实轨迹多核甘特图](../benchmarks/figures/fig3_gantt_timeline_preemption.png)

从 `ai_rt_mixed` 真实微秒轨迹对照可见：在 **Linux EEVDF** 下，多核并行运行的 `Tier-2 AI_PREFILL` 长片同时冲刷共享 LLC/内存总线，且新到达的 `RT_CRITICAL` 与 `AI_DECODE` 受限于虚拟截止期与 `3 ms` 基础时间片被迫滞后排队；而在 **NeuroSched-RT** 下，`Tier-0` 命中 `SCX_DSQ_LOCAL + SCX_ENQ_PREEMPT` 实现微秒级即时打断，同 LLC 域令牌桶跌破下水位 `8,192` 后将 `AI_PREFILL` 精准转入 `DSQ_PREFILL_THROTTLED`（并发门控 `<=1` 核、时间片 `1.5 ms`），共享锁争用由 Bounded-Chain PIP 瞬间提权持锁者退出临界区，Decode 空隙一旦出现（$P_{\text{load}}=0$）即刻解流恢复全核吞吐。

### 5.4 系统化 7 位开关消融实验（Ablation Study）

利用 `neuro_sched_cfg.flags` 逐一剥离 PIP、带宽令牌桶、QNX APS、防饥饿老化、防乒乓与 SMT 物理核隔离，定量拆解各创新模块的独立贡献：

#### 核心突发场景（`burst_spike`）与常规混部场景（`ai_rt_mixed`）9 组消融实测表（5 种子均值）

| 消融配置 (`flags`) | `burst_spike`<br>Decode P99 (变化) | `burst_spike`<br>Decode P99.9 (变化) | `burst_spike`<br>BE MaxWait | `ai_rt_mixed`<br>Decode P99 (变化) | `ai_rt_mixed`<br>迁移率 | 揭示的底层机理贡献 |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **完整 `NeuroSched-RT` (`0x7F`)** | **3.347 ms** (基准) | **3.973 ms** (基准) | 10.76 ms | **3.103 ms** (基准) | 39.88% | 全机制协同最优平衡点 |
| 关闭 PIP (`0x7D`) | **32.722 ms (+877.6%)** | **58.095 ms (+1362.2%)** | 12.67 ms | 3.103 ms (+0.0%) | 39.82% | 高压锁竞争下 PIP 防止 14× 级长尾雪崩 |
| 关闭带宽令牌桶 (`0x7B`) | **4.072 ms (+21.7%)** | **4.991 ms (+25.6%)** | **32.06 ms** | 3.111 ms (+0.3%) | 39.84% | 令牌桶显著压制 Prefill 总线冲刷并保护 BE 3× |
| 关闭 QNX APS (`0x7E`) | 3.235 ms (-3.3%) | 3.926 ms (-1.2%) | **16.23 ms** | 3.084 ms (-0.6%) | 40.04% | APS 保障域底线（关后 BE 极等 +50.8%） |
| 关闭防饥饿老化 (`0x6F`) | 3.207 ms (-4.2%) | 3.874 ms (-2.5%) | **14.99 ms** | 3.091 ms (-0.4%) | 39.77% | 老化+救济锁死零饥饿（关后综合 SLA 违约 +20.7%） |
| 仅关闭 SMT 隔离 (`0x5F`) | 3.587 ms (+7.2%) | **4.530 ms (+14.0%)** | 8.37 ms | **3.689 ms (+18.9%)** | 26.62% | SMT 物理核驱逐消除 ~19% 膨胀，违约压低 11.7× |
| 仅关闭防乒乓 (`0x77`) | 3.194 ms (-4.6%) | 3.936 ms (-0.9%) | 15.20 ms | 2.949 ms (-5.0%) | **51.84% (+12.0pp)** | 5 ms 跨 LLC 冷却拦截高频跨核迁移风暴 |
| 同时关闭防乒乓+SMT (`0x57`) | 3.582 ms (+7.0%) | 4.221 ms (+6.2%) | 12.47 ms | **3.576 ms (+15.3%)** | **51.24% (+11.4pp)** | 缺失微架构防护导致尾延迟与迁移双恶化 |
| **仅关闭阶段拉频 (`0x3F`)** | **3.522 ms (+5.2%)** | **4.230 ms (+6.5%)** | 14.83 ms | **3.392 ms (+9.3%)** | 40.58% | **反 DVFS 偏袒铁证：去拉频后仍全面胜出全基线** |

![7 位开关消融实验定量对比图](../benchmarks/figures/fig4_ablation_study.png)

### 5.5 吞吐量 vs SLA 帕累托权衡与调度决策开销

![吞吐量 vs SLA 违约率与调度开销帕累托图](../benchmarks/figures/fig5_throughput_vs_sla_pareto.png)

实测表明，NeuroSched-RT 在 `ai_rt_mixed`（吞吐 `1189.2 tasks/s`，SLA 违约率 `0.03%` vs EEVDF `1.01%`）与 `burst_spike`（SLA 合规有效吞吐 Goodput `1060.0 tasks/s` vs EEVDF `815.3 tasks/s` **+30.0%**）上稳居 Pareto 支配前沿；全部主场景中平均单次调度决策耗时仅 **`65.1 ~ 119.1 ns/op`**，P99 决策耗时仅 **`120.0 ~ 240.0 ns/op`**，仅占 RFC 定理 3 设定 `2,000 ns (2 µs)` 硬上界的 **12%**，证明了零浮点整数状态机与静态有界循环的极低热路径成本。

### 5.6 红队对抗护栏（零饥饿 / 防乒乓）与 10,000+ 万级并发压力验证

![跨核迁移率与低优最大等待上界对比图](../benchmarks/figures/fig6_migration_and_starvation_guard.png)

| 专项验证场景 | 调度策略 | 总完成任务 | 跨核迁移次数 (冷却拦截) | 迁移率 | BE 完成/总数 | BE 最大等待 | BE 饿死数 | 死锁数 |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`adversarial_starvation`** | FIFO (950ms限流) | 1,686 | 1,335 (0) | 52.85% | 0 / 168 | 2,235.00 ms | 168 | 0 |
| *(红队流氓高优饥饿毒杀)* | Linux EEVDF | 884 | 828 (0) | 13.06% | 38 / 168 | 1,960.00 ms | 133 | 0 |
| | Static-Prio | 1,382 | 4,984 (0) | 49.40% | 0 / 168 | 2,235.00 ms | 168 | 0 |
| | **NeuroSched-RT** | **1,417** | **666 (`81`)** | **6.90%** | **168 / 168** | **12.18 ms** | **0** | **0** |
| **`adversarial_pingpong`** | FIFO (950ms限流) | 9,626 | 15,080 (0) | 87.62% | 244 / 244 | 1,478.94 ms | 0 | 0 |
| *(红队高频跨核迁移风暴)* | Linux EEVDF | 9,626 | 5,557 (0) | 53.40% | 244 / 244 | 4.50 ms | 0 | 0 |
| | Static-Prio | 9,626 | 15,341 (0) | 87.53% | 244 / 244 | 1,578.57 ms | 0 | 0 |
| | **NeuroSched-RT** | 9,626 | 7,530 (**`7,622`**) | **66.11%** | 244 / 244 | 6.81 ms | **0** | **0** |
| **`stress_10k`** | FIFO (950ms限流) | 10,800 | 10,575 (0) | 86.79% | 1266 / 1266 | 19.96 ms | 0 | 0 |
| *(10,800 并发任务极限验证)* | Linux EEVDF | 10,800 | 6,199 (0) | 50.89% | 1266 / 1266 | 4.01 ms | 0 | 0 |
| | Static-Prio | 10,800 | 11,244 (0) | 72.84% | 1266 / 1266 | 25.56 ms | 0 | 0 |
| | **NeuroSched-RT** | **10,800** | 7,587 (`135`) | 62.61% | **1266 / 1266** | **5.97 ms** | **0** | **0** |

> **深度解读**：在 `adversarial_starvation` 红队毒杀下，传统 FIFO 与 Static-Prio 将全部算力喂给恶意洪峰导致守规 BE **100% 饿死**，忠实 EEVDF 亦饿死 133/168（最大等待 `1,960 ms`）；NeuroSched-RT 通过分层 APS Bankruptcy 软熔断（11 次）+ 反流氓门控防饥饿救援（仅需 13 次），达成 **守规 BE 168/168 零饿死（最大等待 `12.18 ms`）、全场最低迁移率 `6.90%`（666 次）且总完成任务 `1,417` 反超 EEVDF (`884`) 与 Static-Prio (`1,382`)**！在 `adversarial_pingpong` 中，冷却期拦截 **`7,622` 次**无效迁移，较同属全局抢占类的 FIFO/Static-Prio 降低迁移率 **21.4 pp**。

---

## 第 6 章 国产开源操作系统生态融合与应用前景

1. **openEuler 服务器与智算底座协同**：openEuler 24.03 LTS 已在容器级混部（`cpu.qos_level -2~2` + Rubik + SMT 驱逐）处于国内领先水平。NeuroSched-RT 通过 `SCX_OPS_SWITCH_PARTIAL` 零侵入插件机制无缝对接 openEuler 可编程调度演进路线，将混部隔离粒度从“进程/容器静态 QoS”推进至“LLM `Prefill/Decode` 算子阶段级确定性隔离”，精准服务国产鲲鹏/昇腾大模型推理集群。
2. **OpenHarmony 具身智能与端侧协同**：借鉴 OpenHarmony RTG 关联线程组与定向调频精髓，同时补齐智能座舱与人形机器人异构 SoC 混部“端侧大模型 + 硬实时运控”时急需的 QNX 级 APS 硬预算与 Bankruptcy 故障隔离能力。
3. **未来演进（Roadmap）**：v1.1 对接硬件 PMU 与 Intel RDT MBA / ARM MPAM 实现软硬双闭环带宽治理；v1.2 引入 eBPF `fentry/futex` + `uprobe` 实现主流 AI 框架零代码修改透明 PIP；v1.3 开展 Linux 6.12+ / openEuler 多卡集群 7×24 真机端到端验证并反哺上游开源社区。

---

## 参考文献与权威文档索引

1. Linux Kernel Documentation: *Extensible Scheduler Class (`sched_ext`)*, Linux 6.12 / 6.13 / 6.14 Mainline (`kernel/sched/ext.c`, `include/linux/sched/ext.h`).
2. Peter Zijlstra et al., *EEVDF: Earliest Eligible Virtual Deadline First Scheduler in Linux 6.6+*, Linux Kernel Mailing List (LKML), 2023–2024.
3. QNX Software Systems, *QNX Neutrino RTOS Adaptive Partitioning User's Guide & System Architecture* (APS, Critical Threads, Bankruptcy, Priority & Partition Inheritance).
4. openEuler Community, *openEuler 24.03 LTS Cloud-Native Hybrid Deployment QoS (`cpu.qos_level`) & Rubik Technical Documentation*.
5. OpenHarmony Community, *Function Flow Runtime (FFRT) & Related Thread Group (RTG) Scheduling Architecture*.
6. 本项目冻结规范与配套报告：[`RFC_001_NeuroSched.md`](RFC_001_NeuroSched.md) · [`TECH_BENCHMARK_AND_INNOVATION.md`](TECH_BENCHMARK_AND_INNOVATION.md) · [`LINUX_REAL_MACHINE_DEPLOYMENT.md`](LINUX_REAL_MACHINE_DEPLOYMENT.md) · [`DEFENSE_QA_20.md`](DEFENSE_QA_20.md)。
