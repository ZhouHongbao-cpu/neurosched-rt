# NeuroSched-RT 操作系统底层答辩：20 个致命拷问与硬核应答手册

> **适用场合**：中国研究生操作系统开源创新大赛（最高荣誉奖 / 一等奖）决赛现场答辩、OSDI/SOSP 系统评审级深度质询  
> **回答原则**：**机理直击内核源码 + 数学定理支撑 + 代码文件/数据结构实证 + 真实可核查实测数据佐证 + 坦诚划清边界（不夸大、不造假）**  
> **数据口径声明**：本文档所有定量基准数字均严格标明来源为本机实测的高精度周期级多核仿真引擎（`sim_core/cpp_engine`）输出，与 Linux 6.12+ 真机代码审计/部署路径清晰区隔。

---

## 目录索引（五大拷问维度 × 20 问）

- **一、选题必要性与底层调度机理（Q1 ~ Q4）**
- **二、数学模型、确定性证明与定点算法（Q5 ~ Q8）**
- **三、微内核机制重构：APS、PIP 与带宽令牌桶（Q9 ~ Q13）**
- **四、Linux 6.12+ `sched_ext` 内核实现、BPF Verifier 与安全边界（Q14 ~ Q17）**
- **五、仿真可信度、竞品对比、国产 OS 生态与边界局限（Q18 ~ Q20）**

---

## 一、选题必要性与底层调度机理

### Q1：Linux 6.6 已经用 EEVDF 替换了 CFS，而且 Linux 本身有 `SCHED_FIFO`、`SCHED_DEADLINE` 和 `cgroups`，为什么还要做 NeuroSched-RT？难道调参数不够吗？

**核心结论**：调参数**无法突破调度器数学模型与语义边界的先天上限**。我们在 `docs/TECH_BENCHMARK_AND_INNOVATION.md` 与 `docs/RFC_001_NeuroSched.md` 第 2.1 节将其归纳为**四大结构性根因**：

1. **EEVDF 是虚拟时间轴上的比例公平，不是物理截止期**：其虚拟截止期 $v_{d,i} = v_{e,i} + r_i W_0 / w_i$ 随系统总权重 $W_{\text{total}} = \sum w_k$ 线性膨胀。当多核 Prefill 突发涌入，加之默认 `sysctl_sched_base_slice = 3 ms` 与 `RUN_TO_PARITY` 保护，原本仅需 $0.3\sim 2\text{ ms}$ 的 Decode/RT 线程被轻松拖入 $10\sim 30\text{ ms}$ 长尾。
2. **`SCHED_FIFO` 存在双死穴**：关闭 RT Throttling 会因单个异常死循环锁死整机 `kworker`/软中断；开启默认 RT Throttling（`950ms / 1000ms`）则会在配额触顶时**全局连坐挂起所有实时线程整整 $50\text{ ms}$**，直接造出灾难性 P99.9 毛刺。而 `SCHED_DEADLINE`（CBS）要求静态精确申报 WCET 与周期，无法适配请求长度毫秒级剧烈波动的 LLM Continuous Batching 推理流，且极难与共享锁 PIP 协同。
3. **跨锁无界优先级反转**：KV-Cache Block Allocator 锁、GPU Stream 提交锁、用户态共享内存 IPC 锁多为非 PI 锁，通用调度器无法阻止中优先级 Prefill 抢占低优先级持锁者。
4. **微架构与推理阶段双盲区**：静态 `cgroup` 无法感知同一推理进程内毫秒级 `Prefill <-> Decode` 状态跃迁，也无法在 CPU 调度层主动节流 Prefill 对共享 LLC 和 DDR/HBM 内存总线的饱和冲刷。

> **实测数据举证（`sim_core/cpp_engine` 5 组种子忠实基线实测）**：在核心混部 `ai_rt_mixed` 下，相比忠实还原的 Linux 6.6+ EEVDF，NeuroSched-RT 将 `RT_CRITICAL` P99/P99.9 从 `1.898 / 2.945 ms` 降至 **`1.247 / 1.450 ms`（↓ 34.3% / ↓ 50.8%）**，`AI_DECODE` P99 从 `4.233 ms` 降至 **`3.103 ms`（↓ 26.7%）**，综合 SLA 违约率从 `1.01%` 压缩至 **`0.03%`（↓ 97.5%）**；在极端突发 `burst_spike` 下，更将 `AI_DECODE` P99.9 从 EEVDF 的 `49.296 ms`（真实 950ms FIFO `69.785 ms`）锁死在 **`3.973 ms`（↓ 91.9%）**，即使关闭阶段拉频（`0x3F`）仍全面胜出全部基线。

---

### Q2：开源社区已经有 `scx_lavd`、`scx_layered`、`scx_rusty`、`scx_bpfland` 等成熟的 `sched_ext` 调度器，NeuroSched-RT 与它们的本质区别在哪里？

**核心结论**：现有主流开源 SCX 均属于**通用负载均衡或黑盒启发式交互调度器**，缺乏面向“混合关键级实时 + AI 推理”的**确定性数学上界与三项微内核硬隔离机制**：

| 维度 | `scx_rusty` | `scx_lavd` | `scx_bpfland` | `scx_layered` | **NeuroSched-RT** |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **定位** | 通用多域负载均衡 | 游戏/桌面延迟启发式 | 桌面交互/大小核 | 静态容器分层隔离 | **AI 推理+实时确定性底座** |
| **LLM 阶段毫秒级感知** | 无 | 易被 CUDA 忙等误判 | 易被 I/O 线程误判 | 静态 cgroup/comm | **双模耦合（显式 `<100ns` Hint + 隐式 EWMA）** |
| **硬预算隔离与软熔断** | 无 | 无 | 无 | 静态权重/独占核 | **QNX APS 50ms 滑动窗 + Bankruptcy Liveness** |
| **跨锁优先级反转防护** | 无 | 无 | 无 | 无 | **Bounded-Chain PIP (`D_max=8`) + 分区计费继承** |
| **共享内存/LLC 带宽控制** | 仅缓存亲和 | Core Compaction | 仅拓扑优选 | 仅核集合隔离 | **每 LLC 域动态带宽令牌桶（并发门控锁死 $\alpha$）** |

- **最致命的差异点**：在 LLM 推理中，高性能 Runtime 常采用短时忙等（busy-polling GPU completion），导致 `scx_lavd`/`scx_bpfland` 基于“高自愿睡眠率 = 高延迟敏感”的启发式判断直接失效；而 `scx_layered` 面对同进程内共享线程池与共享 KV-Cache 锁的 `Prefill/Decode` 混合任务时，既做不到毫秒级阶段切换，也解不了跨 Layer 的优先级反转。

---

### Q3：为什么 LLM Decode 在 CPU 调度层也会对内存/LLC 带宽这么敏感？推理计算不是都在 GPU/NPU 上吗？

**核心结论**：这是生产级 AI 系统最常被忽视的“Host-Device 协同瓶颈”与边缘异构现实，分两类场景看：

1. **云端 GPU/NPU 推理的 Host 关键路径**：Decode 每生成一个 Token 仅耗时 $5\sim 30\text{ ms}$，但每一轮迭代都依赖 Host CPU 执行请求调度、Sampler 采样、PagedAttention KV-Cache 元数据/页表更新、Token Detokenizer 以及数十个微小 CUDA/ACL Kernel 的异步发射（Kernel Launch）。一旦 Host 侧 Prefill 预处理、Tokenizer 或离线任务把共享 LLC 和内存总线打满、或挤占同物理核 SMT 兄弟线程，Host 发射延迟与访存延迟即膨胀 $2\times\sim 4\times$，直接引起 GPU Bubble（算力空转）并拉爆整条链路的 ITL/TPOT P99.9。
2. **端侧/边缘/MoE Offload 与 CPU 混部推理**：在具身智能域控、工业边缘盒子或大模型 CPU-MoE Offload（如 `llama.cpp` / KTransformers 架构）中，Decode 的权重读取与 KV-Cache 访存直接压在主机 DDR/LPDDR 通道与共享 L3 Cache 上，是纯粹的 **Memory-Bandwidth Bound** 负载。此时放任多核 Prefill 满速并发，Decode 延迟会呈现剧烈的非线性雪崩。

---

### Q4：你们引入了这么多机制（APS + PIP + 带宽令牌桶 + SMT 隔离 + 防乒乓），会不会带来巨大的调度器自身开销，反而拖慢系统吞吐？

**核心结论**：**不会。** 我们在设计之初就严格按照 OSDI/SOSP 生产内核热路径标准执行“**热路径常量级 + 零浮点 + 零除法 + 零全局锁**”约束：

1. **时间复杂度静态 $O(1)/O(D_{\max})$**：`select_cpu()` 与 `enqueue()` 无任何变长循环；`dispatch()` 最多探测 5 个固定 DSQ + 至多 `steal_max_probes = 4` 个邻居 LLC；PIP 仅在发生真实锁争用时触发且硬限定 `D_max = 8`。由 `RFC-001` 定理 3，内核热路径最坏开销 $C_{\text{bpf}}^{\max} < 2\ \mu\text{s}$。
2. **零伪共享与惰性计算**：`neuro_cpu_ctx`（128B）与 `neuro_bw_bucket`（128B）均强制 `64B` Cache-Line 对齐；令牌桶采用**惰性补充（Lazy Refill）**，无需引入额外高频硬件定时器中断；APS 窗口滚动采用单次原子 CAS 推进 `aps_epoch`，任务局部账本惰性清零。
3. **Work-Conserving 保吞吐**：当无 RT/Decode 活跃时（$P_{\text{load}} = 0$），令牌桶瞬间回到满速并解除节流，APS 允许 Prefill/BE 自由借用全核空闲算力。
4. **实测开销举证（`sim_core/cpp_engine` 5 种子实测）**：4 大主场景平均单次调度决策开销仅 **`65.1 ~ 119.1 ns/op`**，P99 仅 **`120.0 ~ 240.0 ns/op`**（仅占 `2,000 ns` 硬上界的 12%）；同时 `ai_rt_mixed` 吞吐 `1189.2 tasks/s`（EEVDF `1189.1/s`），`chat_stream` 吞吐 `934.1/s`（EEVDF `934.0/s`），纯 `batch` 不仅吞吐 `589.9/s` 与 EEVDF（`590.0/s`）持平，且 Prefill P99（`21.657 ms`）与 BE MaxWait（`12.19 ms`）全面反超 EEVDF（`23.953 ms` / `17.24 ms`），SLA 违约 **`0.00%`**。

---

## 二、数学模型、确定性证明与定点算法

### Q5：你们声称给出了“确定性最坏响应时间（WCRT）数学证明”，但 Linux 不是硬实时微内核，你们的定理 1 / 定理 2 在什么前提下成立？有没有隐含假设？

**核心结论**：我们严格遵循学术严谨性，在 `docs/RFC_001_NeuroSched.md` 第 2.3 节显式列出了定理 1（Tier-0）与定理 2（Tier-1）的全部前提边界：

1. **显式前提条件**：
   - 准入控制条件：Tier-0 总有效利用率满足 $\sum_{j \in \Gamma_0} (C_j^{\text{eff}} + 2 C_{\text{ctx}})/T_j \le B_0 \cdot M$（不超支 APS 域预算）；Tier-1 满足 $B_0 + U_1^{\text{eff}} + \mathcal{Q}_{\text{res}}/(M \cdot W_{\text{aps}}) < 1$；
   - 受管共享锁单次临界区有界（$L_{\text{cs}}^{\max}$ 已知）且通过环路检测保证无死锁；
   - 抢占建立延迟 $\Delta_{\text{preempt}} = \Delta_{\text{ipi}} + \Delta_{\text{kern\_np}} + C_{\text{bpf}}^{\max}$ 为有界常数。
2. **坦诚说明 Linux 内核物理边界**：在标准 Linux 内核（非 `PREEMPT_RT`）上，$\Delta_{\text{kern\_np}}$ 受内核自旋锁非抢占段和硬中断底半部影响，因此标准 Linux 上的确定性属于**强软实时 / 确定性调度域上界（Bounded Tail Latency）**；若将 NeuroSched-RT 部署在开启 `CONFIG_PREEMPT_RT=y`（Linux 6.12 已正式合入主线！）的内核上，$\Delta_{\text{kern\_np}}$ 亦收敛至微秒级，即可逼近微内核级的硬实时上界。

---

### Q6：为什么防饥饿救济优先级设为 `rescue_prio = 880`，而不是直接提到最高 `1023`？这会不会导致低优任务依然饿死？

**核心结论**：`880` 是一个经过严密不等式设计的**优先级隔离护城河（Priority Separation Invariant）**：

1. **保护 Tier-0 硬实时不变量**：`RFC-001` 冻结四级优先级区间为 Tier-0 `[800, 999]`（base `900`）、Tier-1 `[500, 849]`（base `650`）、Tier-2 `[250, 620]`（base `400`）、Tier-3 `[50, 380]`（base `150`）。因为严格满足 **`849 < 880 < 900`**，触发救济的 BE/Prefill 任务可以立即超越所有常规 Decode/Prefill 任务进入 `DSQ_RESCUE (0x101)`（P2 消费序位），**但绝不能抢占处于保障预算内的 Tier-0 实时任务（P0/P1）**，从而保住定理 1 的严密性。
2. **为何依然绝对零饥饿（定理 4 证明）**：
   - 即使 Tier-0 持续高并发，APS 保障占比默认限制 Tier-0 为 `250‰`（25%），剩余 75% 核时足够 `DSQ_RESCUE` 在 `rescue_slice_ns = 1 ms` 粒度下快速消化；
   - 更进一步，定理 4 给出双重上界：即便防饥饿通道繁忙，Tier-3 自身也享有 `100‰`（10%）的 APS 保障底线，其他域耗尽 90% 核时进入 `APS_OVER_BUDGET` 后，Tier-3 将凭借 `APS_GUARANTEED` 强制夺回算力，彻底锁死最坏等待时间 $T_{\text{starve\_max}}$。
3. **实测红队验证（`sim_core/cpp_engine` 5 种子实测）**：在恶意高优洪峰毒杀场景 `adversarial_starvation` 中，FIFO 与 Static-Prio 导致 168 个守规 BE 任务 **100% 饿死（最大等待 2,235 ms）**，忠实 EEVDF 亦饿死 133/168（最大等待 1,960 ms）；而 NeuroSched-RT 通过分层 APS Bankruptcy（11 次）+ 反流氓门控防饥饿救援（仅 13 次），达成 **168/168 守规 BE 零饿死完成、最大等待仅 `12.18 ms`**、总完成数 `1,417` 反超 EEVDF（`884`）与 Static-Prio（`1,382`）；在 `burst_spike` 下亦将 BE 最大等待从 EEVDF 的 `168.45 ms` 压至 **`10.76 ms`**。

---

### Q7：你们全部使用整数定点运算和右移（`>> 10`、`>> 20`、`>> 24`），用 $2^{20}\text{ ns} = 1.048576\text{ ms}$ 近似 $1\text{ ms}$ 带来的 ~4.86% 误差会不会破坏调度精度？还会不会有整数溢出或下溢风险？

**核心结论**：不会破坏调度精度，且我们对所有中间乘积与减法做了**静态溢出上界证明**：

1. **4.86% 线性尺度缩放对调度单调性零影响**：老化增益 `age_boost` 与债务惩罚 `debt_pen` 本质是相对排序权重斜率（而非物理墙钟计时），全系统统一使用 `>> 20` 作为时间刻度基准，等价于将斜率参数微调 4.86%，完全不改变任意两任务的偏序关系，却**彻底消除了热路径 64 位整数除法指令（x86 `divq` 耗时 35~90 cycles，且 BPF Verifier 需额外除零路径校验）**；而真实的物理时间判定（如 `starve_thresh_ns`、`aps_window_ns`、`cache_hot_ns`）依然直接使用原始纳秒 `u64` 精确比较，**零近似误差**。
2. **零溢出/零下溢静态边界**：
   - 时间差保护：`wait_ns = (now_ns > ready_since_ns) ? (now_ns - ready_since_ns) : 0`，完全抵御多核 TSC 微小回退；
   - 乘积钳位：`w_ms = min(wait_ns >> 20, 65535ULL)`，`age_rate_q10 <= 65535`，乘积上限 $< 2^{32} \ll 2^{64}$；
   - 令牌桶：`delta_ns` 钳位至 $10^9\text{ ns}$，$10^9 \times 16384 \approx 1.6 \times 10^{13} \ll 2^{64}$；
   - 减法保护：合成 `eff_base` 前显式判定 `raw > debt_pen`，杜绝无符号回绕为极大优先级。

---

### Q8：`vtime_key` 编码 `((1023 - eff_prio) << 48) | ((ts_ns >> 10) & 0xFFFFFFFFFFFF)` 会不会触发 Linux `sched_ext` 的 `vtime` 回绕 bug？

**核心结论**：**数学上绝对不可能回绕。**

1. Linux `sched_ext` 内部使用带符号 64 位差值 `(s64)(a - b) < 0` 判定 `vtime` 先后（与内核 `time_before64` 类似），要求同一 DSQ 内任意两个有效键值的差值严格小于 $2^{63}$。
2. 我们的 `inv_prio` 占 10 bits（`[0, 1023]`），左移 48 位后，整个 `vtime_key` 的高位 `bit 58..63` **恒为 0**，全部键值严格落在 $[0, 2^{58}) \subset [0, 2^{62})$ 区间内。任意两键值差值的绝对值最大不超过 $2^{58} \ll 2^{63}$，因此 `(s64)(a - b) < 0` 严格等价于无符号比较 `a < b`，永不反转。
3. 低 48 位采用 `enqueue_ts_ns >> 10`（约 `1.024 μs` 粒度），连续运行周期为 $2^{48} \times 1.024\ \mu\text{s} \approx 2.882 \times 10^{8}\text{ 秒} \approx \mathbf{9.13\ 年}$ 才会回绕一次，确保同优先级严格 FIFO。

---

## 三、微内核机制重构：APS、PIP 与带宽令牌桶

### Q9：你们借鉴 QNX APS 引入了 Bankruptcy（预算破产）熔断，但 Linux `sched_ext` 有 5 秒 Watchdog；如果一个关键任务破产了被你压制，会不会触发 Watchdog 直接把整个调度器强行卸载掉？

**核心结论**：这是我们在 `RFC-001` 与 `TECH_BENCHMARK_AND_INNOVATION.md` 铁律四（`[V-10]`）中专门攻克的核心工程难点——**Bankruptcy 软熔断 + Liveness Floor（活性底线）机制**：

1. **绝不做“硬挂起”**：与 Linux 原生 RT Throttling 将所有实时线程硬挂起 50ms 不同，NeuroSched-RT 对触发 Bankruptcy 的超支任务执行的是**软降级而非停止调度**：
   - 置位 `NEURO_TF_APS_PENALIZED | NEURO_TF_BANKRUPT`；
   - 累加债务 `debt_ns`，将其优先级线性压低至本域 `prio_floor` 并剥夺饥饿救济资格；
   - 时间片折半至 `max(slice >> 1, min_granularity_ns)`；
   - 对极端越界的高域流氓任务降级路由至 `DSQ_BE_FALLBACK (0x500)`。
2. **Watchdog 绝对合规保证**：只要任务仍在 `DSQ_BE_FALLBACK` 中有序推进（享受最低 1%~2% 的 Liveness Floor，且每 `50 ms` APS 窗口滚动清零域超支标志、每 `16.78 ms` 债务指数半衰），其最长单次停滞时间远小于 `timeout_ms = 5000 ms`，既精准惩戒了单一流氓任务、保护了其他正常域的 SLA，又 100% 杜绝了 SCX Watchdog 误杀卸载。

---

### Q10：Bounded-Chain PIP 硬限制了最大链深 `D_max = 8` 和单任务最多持锁 `held_locks[8]`，如果真实业务锁链超过 8 层怎么办？另外，你们的 Partition Inheritance（分区计费继承）是怎么工作的？

**核心结论**：

1. **为什么必须限定 `D_max = 8`？**
   - 首先是 **BPF Verifier 硬约束**：内核态绝不允许无界指针链遍历，定长 8 层配合 `#pragma unroll` 既能 100% 通过静态校验，又能将栈上 $O(D_{\max}^2)$ 环路检测控制在最多 36 次整型比较内（耗时 $< 200\text{ ns}$），同时直接服务于引理 2 的显式 WCRT 上界。
   - 其次，在真实 OS 与 AI 推理运行时中，正常互斥锁嵌套深度几乎全在 $1\sim 4$ 层以内；若遇到异常超过 8 层的极端锁链，协议**安全截断**并置位 `NEURO_LF_DEPTH_CAPPED` + 上报遥测计数器 `stat_inc_pip_depth_capped()` 给用户态告警，同时前 8 跳依然全部获得完整提权与加速，绝不会崩溃或死循环。
2. **Partition Inheritance 解决的核心隐患**：
   - 在 APS 域预算保护下，如果仅提升低优持锁者（例如 Tier-3 BE）的 `pip_prio` 而不转移计费，一旦 Tier-3 域处于 `APS_OVER_BUDGET` 状态，该持锁者可能仍受限于原域预算无法及时运行，造成“**隐式预算反转（Budget Inversion）**”。
   - 因此我们在 `neuro_pip_boost_chain()` 中同步置位 `NEURO_TF_PIP_BILLING` 并将等待者所属域编码入 `owner->flags` 的 `bit 8..9`，同时在 `neuro_lock_ctx.flags` 空闲高位（`NEURO_LF_INHERITED_VALID / NEURO_LF_INHERITED_TIER_MASK`）零破坏记录每把锁的最高优等待者所属域。在嵌套解锁重扫 `held_locks[8]` 时同步重算次高锁的目标计费域（例如释放 RT 锁后若仍持 Decode 锁，计费域立刻精准从 Tier-0 回退至 Tier-1），锁移交新 `owner` 时同步激活计费继承，绝不发生预算盗刷。

---

### Q11：如何证明你们的显存/Cache 带宽令牌桶不是凭空拍脑袋的参数？而且如果在没有 Decode 任务时还节流 Prefill，岂不是白白损失吞吐？

**核心结论**：令牌桶的设计严格基于**物理带宽量纲 + 双重 Work-Conserving 防护 + 迟滞防抖**：

1. **明确的物理量纲映射**：$1\text{ Token} \equiv 1\text{ KB}$ 等效内存/LLC 访存信用（$= 1\text{ MB/s}\cdot\text{ms}$）。默认每 LLC 域容量 `65,536`（64 MB 突发缓冲）、无压补充 `16,384/ms`（16 GB/s）、单核满载 Prefill 默认消耗 `4,096/ms`（4 GB/s/核）。
2. **无压期 0% 吞吐损失**：令牌桶动态补充速率由实时压力标量 $P_{\text{load}} = 2 N_{\text{rt}} + N_{\text{dec}}$ 驱动。当 $P_{\text{load}} == 0$（如纯批处理或 Decode 间隙），**无需等待令牌缓慢爬坡，状态机立即强制转回 `NEURO_BW_NORMAL`**，并主动调用 `scx_bpf_kick_cpu(idle_cpu, SCX_KICK_IDLE)` 唤醒空闲核恢复全速并行，保证零吞吐浪费。
3. **25% 迟滞带（Hysteresis）彻底消抖**：下水位 `throttle_low_wm = 8,192`（12.5%），上水位 `unthrottle_high_wm = 24,576`（37.5%），中间留出 `16,384` tokens（25%）的迟滞缓冲区，避免 Prefill 在临界点毫秒级高频反复切入/切出节流队列造成调度抖动。
4. **消融实验定量举证（`sim_core/cpp_engine` 5 种子实测）**：在 `burst_spike` 场景关闭带宽令牌桶（`flags = 0x7B`）后，`AI_DECODE` P99 立刻从 `3.347 ms` 恶化至 **`4.072 ms`（+21.7%）**，P99.9 从 `3.973 ms` 退化至 **`4.991 ms`（+25.6%）**，`BEST_EFFORT` 最大等待从 `10.76 ms` 暴涨 3 倍至 **`32.06 ms`**；同时关闭 PIP（`0x7D`）使 Decode P99 飙升至 **`32.722 ms`（+877.6%）**、P99.9 飙升至 **`58.095 ms`（+1362.2%）**；而关闭定向拉频（`0x3F`）后 Decode P99 仍为 `3.522 ms` 碾压 EEVDF（`32.844 ms`），铁证核心增益来自微架构带宽与锁治理而非 DVFS 偏袒。

---

### Q12：你们的防乒乓机制设置了 `mig_cooldown_ns = 5 ms` 迁移冷却期，如果一个实时任务刚迁到某核，1 ms 后该核又来了更高优任务，你们死守 5 ms 冷却期岂不是直接把实时任务饿超时了？

**核心结论**：绝对不会！我们在 `RFC-001` 第 6.4 节第 4 条专门设计了**两类“安全破窗例外（Override）”**：

1. **Tier-0 硬实时即刻破窗**：当任务属于 Tier-0 `RT_CRITICAL` 且当前原核已被同级更高优 Tier-0 任务占据时，直接绕过 `mig_cooldown_ns` 冷却期，在同 LLC 域优先抢占空闲物理核或低优运行核，确保硬实时零延迟迁移。
2. **防核饥饿超时破窗**：对任意域任务，一旦连续就绪等待时长超过 `3 * cache_hot_ns[d]`（例如 Decode 为 6 ms），同样允许打破冷却期进行跨核调度，避免因单核突发长负载导致局部假死。
3. **正常场景下的收益**：对于常规高频唤醒的 RPC/Decode 线程，冷却期配合滞回负载差阈值 `mig_imbalance_thresh = 2` 及最小窃取间隔 `500 μs`，精准拦截了 `1 vs 0` 的无效核间乒乓，大幅保全了 L2/L3 缓存热度。
4. **实测迁移率举证（`sim_core/cpp_engine` 5 种子实测）**：在红队迁移风暴 `adversarial_pingpong` 中，冷却期直接拦截 **`7,622` 次**无效跨核迁移，将迁移率压至 **`66.11%`**（较同属全局抢占类的 FIFO `87.62%` 与 Static-Prio `87.53%` 降低 **21.4 pp**）；在 `ai_rt_mixed` 与 `burst_spike` 中关闭防乒乓冷却（`0x77`）后，迁移率分别从 `39.88% / 36.22%` 飙升至 **`51.84% / 55.85%`**；在 `adversarial_starvation` 更取得全场最低迁移率 **`6.90%`**（仅 666 次）。

---

### Q13：双模推理阶段感知中，如果用户态不改代码（不发 Explicit Phase Hint），你们的隐式画像会不会像 `scx_lavd` 一样被误判？如果恶意进程伪造自己为 Tier-0 实时任务怎么办？

**核心结论**：这是权限边界与兜底设计的双层防线：

1. **安全权限防伪造**：`task_tier_map` 与 `cgroup_tier_map` 的写权限严格受限于具备 `CAP_BPF` / `CAP_SYS_ADMIN` 的可信控制面进程（`scx_neurosched_user`），普通非特权用户进程**无法**越权将自己标注为 `Tier-0 RT_CRITICAL`；且即便合法的 Tier-0 进程发生异常死循环，也会在 50 ms 窗口内被 **APS `task_quota_ns` + Bankruptcy 软熔断**自动压制，不可能拖垮整机。
2. **隐式兜底不提升至 Tier-0**：隐式定点 EWMA 行为画像仅负责在 **Tier-1（短突发 `<2 ms`）与 Tier-2/3（长突发打满时间片）**之间做温和降噪分类，**永不自动提拔黑盒进程进入 Tier-0**；若黑盒推理线程采用短时忙等导致被临时归类为 Tier-2，依然享有 25% APS 保障与带宽下限，不会饿死，同时建议生产级推理引擎（vLLM/SGLang/llama.cpp）通过极轻量的显式 Phase Hint 钩子获得完整确定性收益。

---

## 四、Linux 6.12+ `sched_ext` 内核实现、BPF Verifier 与安全边界

### Q14：Linux 6.12 才合入 `sched_ext`，而且 6.13 和 6.14 对 kfunc 做了破坏性重命名，你们的内核代码怎么保证在不同内核版本上都能编译通过？

**核心结论**：我们在调研阶段（`docs/TECH_BENCHMARK_AND_INNOVATION.md` 第 4.2 节）就精确核验了 Linux 6.12 / 6.13 / 6.14+ 上游源码演进，并在 `kernel_scx/include/scx_compat.bpf.h` 实现了 **CO-RE `bpf_ksym_exists()` 运行时自适应封装层**：

1. **DSQ 接口跨 6.12/6.13+ 兼容**：封装 `neuro_scx_dsq_insert()`、`neuro_scx_dsq_insert_vtime()`、`neuro_scx_dsq_move_to_local()`，加载期经 `bpf_ksym_exists(scx_bpf_dsq_insert)` 自动探测内核符号：6.13+ 直接走新接口，6.12 LTS 自动回退至 `scx_bpf_dispatch___compat` / `scx_bpf_consume___compat`。
2. **时钟接口跨 6.12~6.14+ 兼容**：封装 `neuro_scx_now_ns()`，在 Linux 6.14+ 上优先调用低开销缓存时钟 `scx_bpf_now()`，在 6.12/6.13 上自动平滑回退 `bpf_ktime_get_ns()`。
3. **精准回调签名核验**：针对网上部分陈旧资料将 `.exit` 参数误写为 `scx_exit_details` 的坑，我们已核对 Linux 6.12 主线源码确认精确签名为 `void (*exit)(struct scx_exit_info *ei)`（字段为 `ei->kind` 与 `ei->reason`），并在 `kernel_scx/scx_neurosched.bpf.c` 严格对齐。

---

### Q15：eBPF 调度器最容易踩坑的就是 BPF Verifier 拒绝加载，你们在工程上如何系统化保证 `scx_neurosched.bpf.c` 符合 Verifier 约束？

**核心结论**：我们在 `RFC-001 v1.1` 第 7.6 节冻结了 **15 条 BPF Verifier 工程红线（`[V-01]`~`[V-15]`）**，并在 `kernel_scx/BPF_VERIFIER_AUDIT.md` 提供了**逐条行号级代码审计表**，重点消除六类最高发拒载点：

1. **kptr 引用泄漏（`[V-13]`）**：在 `select_cpu()`、`neuro_task_cgroup_id()` 与 PIP 查找路径中调用 `scx_bpf_get_idle_smtmask()`、`scx_bpf_task_cgroup()`、`bpf_task_from_pid()` 获取的 kptr，严格保证每条分支退出前配对释放（宿主机静态审计桩实测泄漏均为 `0/0/0`）。
2. **锁上下文与 kfunc 冲突（`[V-07]`）**：热路径 per-LLC `bpf_spin_lock` 仅包裹纯内存标量带宽桶更新，唤醒与 `kick_cpu` 一律移出临界区后执行（宿主机审计锁内 kfunc 调用 = `0`）。
3. **512B 栈限制与有界子程序（`[V-02]`/`[V-05]`/`[V-06]`）**：大结构体全放 `BPF_MAP_TYPE_TASK_STORAGE` 与 `BPF_MAP_TYPE_PERCPU_ARRAY`，PIP 传播改为 `__noinline` 有界子程序规避双层展开指令爆炸。
4. **选核亲和强校验（`[V-15]`）**：`select_cpu()` 与 `enqueue()` 全部候选核落位前强校验 `bpf_cpumask_test_cpu(cpu, p->cpus_ptr)`，杜绝线程绑核变更触发 `scx_ops_error`。
5. **同 DSQ 混用禁令（`[V-14]`）**：内置 `SCX_DSQ_LOCAL` 专供 Tier-0 FIFO 直通抢占，全部 6 类自定义策略 DSQ 严格统一仅用 `vtime` 插入。
6. **全路径空指针兜底（`[V-03]`）**：任何 `bpf_task_storage_get()` 失败路径均安全降级派发至 `SCX_DSQ_GLOBAL`，绝不丢弃任务。

---

### Q16：`ops.dispatch()` 持 `rq->lock` 运行，你们在里面查多个 DSQ 又做跨 LLC Work-Stealing，会不会引发严重的多核锁竞争和 Cache-Line 乒乓？

**核心结论**：我们在微观数据结构与探测策略上做了三层去锁优化：

1. **Per-CPU 64 字节隔离消除伪共享**：`neuro_cpu_ctx`（128B）、`neuro_bw_bucket`（128B）、`neuro_aps_domain_state`（64B）均显式 `__attribute__((aligned(64)))`，核心本地读写的统计指标全部放 Per-CPU Map，不跨核争抢同一 Cache Line。
2. **先读后偷 + 双重门控防风暴**：
   - 本 LLC 域消费优先（P1~P5 绝大多数情况直接命中本地/本 LLC 队列并返回）；
   - 进入 P6 跨 LLC 窃取前，先检查本核最小窃取冷却间隔 `now_ns - last_steal_ns >= 500 us`；
   - 探测时先以只读 O(1) 的 `scx_bpf_dsq_nr_queued(target_dsq) >= mig_imbalance_thresh (2)` 过滤，只有邻居确实积压才发起一次 `move_to_local`，且硬上限 `steal_max_probes = 4`，彻底避免大量空闲核蜂拥争抢单一邻居 DSQ 锁。

---

### Q17：如果你们在生产服务器上部署 NeuroSched-RT，万一代码里存在未预料到的逻辑 Bug，最坏会导致整台服务器 Kernel Panic 宕机吗？

**核心结论**：**绝不会导致 Kernel Panic 或永久死锁。** 这正是基于 Linux 6.12+ `sched_ext` 而非直接打内核补丁（Patch）的核心安全红利：

1. **静态内存安全**：所有指针解引用、数组边界与指令路径均在加载前由内核 BPF Verifier 数学级静态验证，杜绝越界读写与空指针 Panic；
2. **5 秒自动熔断**：`.timeout_ms = 5000` 由内核独立 Watchdog 监控，一旦任意任务卡死超 5 秒，内核自动热卸载 NeuroSched-RT 并在毫秒内无损切回原生 EEVDF；
3. **物理一键逃生**：运维随时可通过 `Alt + SysRq + S`（或 `echo S > /proc/sysrq-trigger`）在任何状态下瞬时卸载调度器；
4. **灰度验证模式**：支持 `SCX_OPS_SWITCH_PARTIAL` 仅接管显式标记为 `SCHED_EXT` 的 AI 容器进程，核心系统服务全程不受影响。

---

## 五、仿真可信度、竞品对比、国产 OS 生态与边界局限

### Q18：你们目前的定量基准图表主要是在 Windows 上用 C++20 仿真引擎跑出来的，而非 Linux 6.12 真机实测——评委如何相信你们的仿真结果不是“自导自演”？

**核心结论**：我们**完全坦诚并醒目标注**所有定量数据的来源边界（绝不把仿真数据包装成真机数据），同时通过**四重工程机制**保障仿真结果的客观可信与高保真度：

1. **双轨共享同一份 ABI 与纯算法逻辑**：`sim_core/cpp_engine` 直接 `#include "../../kernel_scx/include/neuro_abi.h"`，与 `kernel_scx/scx_neurosched.bpf.c` 及 `sim_core/rust_core` 共享完全一致的数据结构（编译期 `static_assert` 尺寸与对齐验签）和 5 大纯整数核心决策函数（bit-for-bit 一致）。
2. **物理现象机理保真，不偏向己方**：仿真引擎如实建模了多核/多 LLC 拓扑、SMT 兄弟核冲突、微秒级上下文切换开销、缓存冷迁移惩罚、Prefill 并发冲刷导致 Decode 访存非线性膨胀（$\alpha(\beta)$）、共享锁优先级反转，以及 Linux `SCHED_FIFO` 默认 950ms/1000ms 的 50ms RT Throttling 锯齿与 EEVDF `avg_vruntime + lag + eligible + base_slice=3ms` 完整算法；同时把 **NeuroSched-RT 自身决策开销与跨核抢占 IPI 延迟** 如实计入总延迟。
3. **系统化消融实验反向证伪**：如果仿真器是“写死偏袒”，关闭某个开关不会呈现符合物理预期的精准退化。我们利用 7 位消融开关 `flags` 逐一关闭 PIP、带宽令牌桶、APS、防饥饿老化与 SMT/防乒乓，结果清晰定量地分离了每个模块对 P99/P99.9、SLA 与最大等待时间的独立贡献。
4. **完全开源、多随机种子一键复现**：所有源码、压测总控脚本、原始 JSON/CSV 数据与 300DPI 绘图脚本全部开源，支持评委在现场用 `dashboard/neurosched_cli.py` 3 秒换种子实时重跑验真；并且已备齐完整的 `kernel_scx/` 真机代码、Makefile、`BPF_VERIFIER_AUDIT.md` 及《Linux 6.12+ 真机部署手册》，在任意 Linux 6.12+ 环境即可直接 `make` 加载验证。

---

### Q19：本项目和中国国产操作系统生态（openEuler、OpenHarmony）有什么实质结合，而不是泛泛贴标签？

**核心结论**：NeuroSched-RT 在架构设计层面**深度吸收并互补了两大国产 OS 的调度路线**：

1. **与 openEuler（服务器/算力底座）的互补与演进协同**：
   - openEuler 24.03 LTS 已构建了业界领先的 `cpu.qos_level`（`-2~2`）+ Rubik 混部体系与 SMT 同核驱逐机制，但面对昇腾/鲲鹏大模型推理集群，静态 cgroup 级 QoS 无法感知同进程内毫秒级 `Prefill <-> Decode` 状态跃迁，也缺乏跨锁 PIP 与带宽令牌桶；
   - NeuroSched-RT 的 `SCX_OPS_SWITCH_PARTIAL` 零侵入插件模式，天然契合 openEuler 社区面向 6.12+ 的**可编程调度（Programmable Scheduling）**演进方向，可直接作为大模型推理容器的确定性低抖动调度插件平滑落地。
2. **与 OpenHarmony（端侧/具身智能）的机理互鉴**：
   - 吸收 OpenHarmony **RTG（关联线程组）+ 定向 OPP 拉频**理念，在 `sched_ext` 回调中通过 `scx_bpf_cpuperf_set(cpu, SCX_CPUPERF_ONE)` 实现 Decode/RT 切入瞬间零滞后拉频；同时补齐了端侧具身机器人 SoC 运行“端侧大模型 + 硬实时运控”混合关键级场景时最急需的 **QNX 级 APS 硬预算与 Bankruptcy 故障隔离能力**。

---

### Q20：任何系统都有局限性，请坦诚说明 NeuroSched-RT 当前版本（v1.0）的局限以及下一步演进计划（Roadmap）？

**核心结论**：我们清晰识别了当前 `v1.0` 的三大技术边界，并规划了明确的可落地演进路线：

1. **局限一：硬件微架构带宽观测目前依赖权重配置与压力模型估算，尚未直连硬件 PMU / Intel RDT (MBA/CAT) / ARM MPAM**：
   - *v1.1 路线*：在 Rust 控制面接入 `perf_event` PMU（采集实时 LLC Miss Rate 与 DDR 访存带宽）及 Intel RDT MBA / 鲲鹏 ARM MPAM 硬件带宽配额寄存器，实现“CPU 调度层令牌桶 + 硬件内存控制器带宽限速”的软硬双闭环。
2. **局限二：内核态 PIP 目前依赖受管锁钩子/显式标注，尚未对内核全量任意普通用户态 `futex` 透明无感拦截**：
   - *v1.2 路线*：结合 eBPF `fentry/futex_wait` / `uprobe` 对主流推理运行时（PyTorch / vLLM / llama.cpp）的关键互斥锁地址进行自动符号识别与挂载，实现零业务代码改动的透明 PIP。
3. **局限三：当前完整多场景定量压测依托双轨 1:1 仿真引擎在 Windows 开发机完成，Linux 6.12+ 真机端到端 LLM（vLLM + 实车/机器人控制环路）大规模集群压测待上机补齐**：
   - *v1.3 路线*：在具备 Linux 6.12+ / openEuler 演进内核与多卡 GPU/昇腾 NPU 的物理机集群上，执行真实 `cyclictest` + `vLLM Continuous Batching` 7×24 小时压力验证，并向 `sched-ext/scx` 及 openEuler 社区提交上游 PR。
