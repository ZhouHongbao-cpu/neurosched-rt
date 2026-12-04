# Linux 6.12+ / openEuler 真机部署实操手册

> **文档定位**：NeuroSched-RT 内核态 `sched_ext` (SCX) 调度器真机编译、验证、加载、灰度观测与紧急回退全流程实操指南  
> **适用范围**：Linux 6.12 LTS / 6.13 / 6.14+ Mainline 内核（x86_64 / ARM64）、openEuler 24.03 LTS 演进内核（启用 `CONFIG_SCHED_EXT=y`）  
> **重要边界声明**：本手册面向 **Linux 真机环境**的实操部署；仓库中 `benchmarks/results/` 发布的定量压测图表为 Windows 本机运行高精度周期级仿真引擎（`sim_core/cpp_engine`）的实测输出，二者在文档与报告中严格区分标注，绝不混标。

---

## 1. 硬件与内核前置环境核验

### 1.1 最低软硬件要求

| 组件 | 最低要求 | 推荐配置 |
| :--- | :--- | :--- |
| **Linux 内核** | Mainline `>= 6.12.0`（或合入 `sched_ext` 补丁集的 openEuler 演进内核） | Linux `6.12 LTS` / `6.14+` |
| **必选内核配置** | `CONFIG_SCHED_EXT=y`, `CONFIG_BPF_SYSCALL=y`, `CONFIG_DEBUG_INFO_BTF=y`, `CONFIG_BPF_JIT=y` | 同时开启 `CONFIG_CGROUPS=y`, `CONFIG_CPU_FREQ_GOV_SCHEDUTIL=y` |
| **编译工具链** | `clang >= 17`, `llvm >= 17`, `bpftool >= 7.4`, `libbpf-dev >= 1.4`, `libelf-dev`, `zlib1g-dev`, `gcc/make` | Clang 18+ + 内核同版本 `bpftool` |
| **CPU / 拓扑** | 多核 SMP (x86_64 / Kunpeng ARM64) | 8~64 核、多 LLC/NUMA 域、开启 SMT（用于验证物理核隔离收益） |
| **执行权限** | `root` 或具备 `CAP_BPF` + `CAP_SYS_ADMIN` + `CAP_PERFMON` | 建议在具备物理控制台或带外管理（IPMI/BMC）的测试机先行验证 |

### 1.2 一键核验内核 `sched_ext` 与 BTF 就绪状态

在目标 Linux 真机执行以下命令确认内核满足全部前置条件：

```bash
# 1. 检查内核版本（需 >= 6.12）
uname -r

# 2. 检查内核编译选项
zgrep -E 'CONFIG_SCHED_EXT|CONFIG_DEBUG_INFO_BTF|CONFIG_BPF_JIT|CONFIG_BPF_SYSCALL' /proc/config.gz 2>/dev/null \
  || grep -E 'CONFIG_SCHED_EXT|CONFIG_DEBUG_INFO_BTF|CONFIG_BPF_JIT|CONFIG_BPF_SYSCALL' /boot/config-$(uname -r)

# 3. 确认 BTF 符号文件存在（CO-RE 生成 vmlinux.h 必需）
ls -lh /sys/kernel/btf/vmlinux

# 4. 确认 sched_ext sysfs 挂载就绪（正常输出 disabled 或当前加载的调度器名）
cat /sys/kernel/sched_ext/state
ls -la /sys/kernel/sched_ext/
```

> **预期结果**：`/sys/kernel/btf/vmlinux` 存在且大小通常为数 MB；`/sys/kernel/sched_ext/state` 输出 `disabled`（表示未加载其他 SCX 调度器，可直接挂载 NeuroSched-RT）。

---

## 2. 安装依赖与编译 `kernel_scx/`

### 2.1 安装构建依赖

**Ubuntu 24.04 / Debian Testing（配合 6.12+ HWE 或主线内核）：**

```bash
sudo apt-get update
sudo apt-get install -y \
  clang llvm lld make pkg-config \
  libbpf-dev libelf-dev zlib1g-dev \
  linux-tools-common linux-tools-$(uname -r)
```

**openEuler 24.03 LTS / Fedora 41+（RHEL 系）：**

```bash
sudo dnf install -y \
  clang llvm lld make pkgconf-pkg-config \
  libbpf-devel elfutils-libelf-devel zlib-devel bpftool kernel-headers
```

### 2.2 导出目标机 `vmlinux.h` 并编译 BPF Skeleton 与用户态控制面

NeuroSched-RT 内核态代码通过 `kernel_scx/include/scx_compat.bpf.h` 采用 CO-RE `bpf_ksym_exists()` 自动适配 Linux **6.12 LTS**（`scx_bpf_dispatch` / `scx_bpf_consume` / `bpf_ktime_get_ns`）、**6.13**（`scx_bpf_dsq_insert` / `scx_bpf_dsq_move_to_local`）与 **6.14+**（`scx_bpf_now()`），无需手工修改源码：

```bash
cd kernel_scx/

# 步骤 1：一键完整构建（Makefile 自动从 /sys/kernel/btf/vmlinux 导出 build/vmlinux.h，
#         再依次执行 clang -O2 -g -target bpf -> bpftool gen skeleton -> gcc 编译控制面）
make clean && make

# （如需手动单独导出 BTF 头文件核验：）
mkdir -p build
bpftool btf dump file /sys/kernel/btf/vmlinux format c > build/vmlinux.h

# 步骤 2：核查 build/ 下编译产物
ls -lh build/vmlinux.h build/scx_neurosched.bpf.o build/scx_neurosched.skel.h build/scx_neurosched
```

### 2.3 宿主机静态 ABI 与纯算法逻辑自检（可选，无需 root）

在编译加载真机 BPF 前，可先运行宿主机 C11 严格警告测试套件，验证 `neuro_abi.h` 结构体零隐式填充及纯整数定价/PIP/令牌桶状态机：

```bash
make host-audit
# 或手动执行：
mkdir -p build
gcc -O2 -std=c11 -Wall -Wextra -Werror -Iinclude tests/bpf_host_audit.c -o build/bpf_host_audit && ./build/bpf_host_audit
```

---

## 3. 加载运行、灰度验证与动态 Phase Hint 注入

### 3.1 推荐第一步：开启 `SCX_OPS_SWITCH_PARTIAL` 灰度安全模式

在生产验证或初次上机时，**强烈建议先使用部分接管模式（Partial Switch）**：仅将显式调用 `sched_setscheduler(..., SCHED_EXT, ...)` 的实验负载交由 NeuroSched-RT 调度，宿主机 SSH、systemd、内核守护进程继续保留在原生 EEVDF 上，确保零业务风险：

```bash
# 灰度模式启动（-i/--interval 单位为秒，可用 --help 查看全部选项）
sudo ./build/scx_neurosched --partial --flags 0x7f --interval 1
```

另开终端确认调度器已成功挂载：

```bash
cat /sys/kernel/sched_ext/state
# 预期输出：enabled

cat /sys/kernel/sched_ext/root/ops
# 预期输出：neurosched_rt
```

使用 `chrt` 将待测 AI 推理或实时验证进程切入 `SCHED_EXT`（Linux 6.12+ 中策略号 `SCHED_EXT = 7`）：

```bash
# 将指定命令以 SCHED_EXT 策略启动（util-linux >= 2.40 支持 --ext，老版本可通过小 C 封装调用 sched_setscheduler(0, 7, &param)）
chrt -e 0 ./your_inference_worker
```

### 3.2 全节点接管模式（Full System Switch）

验证灰度模式稳定且无 Watchdog 异常后，可切换为全局模式，接管所有 `SCHED_NORMAL` / `SCHED_BATCH` / `SCHED_IDLE` 任务（Watchdog 阈值 `.timeout_ms = 5000` 已在内核态 `scx_neurosched.bpf.c` 默认固化为 5 秒）：

```bash
sudo ./build/scx_neurosched --flags 0x7f --llcs 2 --interval 1
```

**常用消融实验与调试掩码（对应 `neuro_sched_cfg.flags` 7 位开关）：**

| 掩码值 | 启用特性 | 典型用途 |
| :---: | :--- | :--- |
| `0x7F` | 全功能启用（APS + PIP + BW_TB + Anti-PingPong + Aging + SMT + CPUPerf） | **默认旗舰配置** |
| `0x7D` | 关闭 `NEURO_CFG_F_ENABLE_PIP` (`bit 1`) | 验证共享锁优先级反转消融退化 |
| `0x7B` | 关闭 `NEURO_CFG_F_ENABLE_BW_TB` (`bit 2`) | 验证带宽令牌桶对 Decode TPOT P99 的抑制贡献 |
| `0x7E` | 关闭 `NEURO_CFG_F_ENABLE_APS` (`bit 0`) | 验证 QNX APS 域预算保护与 Bankruptcy 熔断贡献 |
| `0x6F` | 关闭 `NEURO_CFG_F_ENABLE_AGING_RESCUE` (`bit 4`) | 验证零饥饿红线救济机制 |
| `0x5F` | 关闭 `NEURO_CFG_F_ENABLE_SMT_ISOLATION` (`bit 5`) | 验证 SMT 同物理核驱逐收益 |
| `0x77` | 关闭 `NEURO_CFG_F_ENABLE_ANTI_PINGPONG` (`bit 3`) | 验证防乒乓迁移冷却收益 |
| `0x3F` | 关闭 `NEURO_CFG_F_ENABLE_CPUPERF` (`bit 6`) | 剥离定向拉频，独立检验核心调度算法净收益 |

### 3.3 实时注入显式推理阶段通告（Explicit Phase Hint）

NeuroSched-RT 内核暴露 `task_tier_map`（Key: `u32` PID/TGID；Value: 精确 **16 字节** `struct neuro_tier_hint`）与 `cgroup_tier_map`（Key: `u64` `cgroup_id`；Value: 16 字节 `struct neuro_tier_hint`），支持在启动期或运行期 `< 100 ns` 零系统调用动态标注任务 Tier：

```bash
# 方式 A（推荐）：启动控制面时通过内置参数直接注入 PID 或 cgroup Phase Hint
# 格式：--task-tier <pid:tier[:bw_weight]>  /  --cgroup-tier <cgid:tier>
sudo ./build/scx_neurosched --partial --task-tier 12345:0 --task-tier 12346:1 --interval 1

# 方式 B：运行期通过 bpftool 热更新 BPF Map
# 1. 查看已加载的 NeuroSched-RT BPF Maps
sudo bpftool map list | grep -A 3 -E "task_tier|cgroup_tier|cfg_map|bw_bucket|aps_state"

# 2. 向 task_tier_map 写入精确 16 字节 struct neuro_tier_hint（小端序）：
#    Key (4B u32): PID 12345 (0x00003039) -> 39 30 00 00
#    Value (16B):  tier=0(00) | llc_pref=AUTO(ff) | flags=0(00 00) |
#                  bw_weight_per_ms=0(00 00 00 00) | updated_ns=0(00 00 00 00 00 00 00 00)
sudo bpftool map update name task_tier_map \
  key   hex 39 30 00 00 \
  value hex 00 ff 00 00 00 00 00 00 00 00 00 00 00 00 00 00
```

> **推理引擎零拷贝集成路径**：在 vLLM / SGLang / llama.cpp Worker 线程中，可通过 mmap BPF Array/Task Storage 或轻量级控制套接字，在 `Prefill -> Decode` 切换瞬间将本线程标记由 `NEURO_TIER_AI_PREFILL (2)` 更新为 `NEURO_TIER_AI_DECODE (1)`；未接入显式 SDK 的黑盒进程将自动由内核态定点 EWMA 突发时长画像兜底分级。

---

## 4. 真机运行监控与压测检验流程

### 4.1 观测内核态遥测与 DSQ 水位

```bash
# 1. 实时监控内核 dmesg 中的 sched_ext 加载/卸载/诊断日志
sudo dmesg -wT | grep -i -E "sched_ext|neurosched|scx"

# 2. 观测 BPF 程序运行时统计（需先开启 kernel.bpf_stats_enabled=1）
sudo sysctl -w kernel.bpf_stats_enabled=1
sudo bpftool prog list | grep -A 4 neuro_
# 关注 run_time_ns / run_cnt 比值，验证热路径平均单次开销 < 2 us (2000 ns)

# 3. 观测高频调度事件（结合 perf sched 或 trace-cmd）
sudo perf sched record -- sleep 10
sudo perf sched latency
```

### 4.2 真机混合关键级负载基准验证建议

推荐在 Linux 6.12+ 真机上构建与仿真核对称的三类负载同机压测：
1. **Tier-0 实时负载**：`cyclictest -p 80 -i 1000 -l 50000 -h 2000`（或在 `SCHED_EXT` 域内以 `NEURO_TIER_RT_CRITICAL` 跑微秒级周期唤醒探针），采集 P99 / P99.9 / Max 唤醒抖动；
2. **Tier-1 / Tier-2 LLM 负载**：运行 `llama.cpp` server 或 `vLLM` CPU-offload / GPU 异构混部实例，分别记录并发长 Prompt Prefill 冲击下的 **Decode TPOT P99/P99.9** 与 **Prefill TTFT**；
3. **Tier-3 后台压力**：并发运行 `stress-ng --cpu $(nproc) --vm 4 --vm-bytes 50% --memcpy 4` 制造共享 LLC 与内存带宽洪峰。

对比基线：依次在原生 **EEVDF**（卸载 SCX）、**`SCHED_FIFO` + RT Throttling**、开源 **`scx_lavd` / `scx_layered`** 与 **NeuroSched-RT (`0x7F`)** 下运行相同负载并保存指标。

---

## 5. 安全兜底与紧急回退机制

`sched_ext` 设计了多道硬件/内核级安全保险丝，确保任何策略实验都不会引发系统永久卡死：

1. **优雅卸载（常规退出）**：向 `./build/scx_neurosched` 发送 `SIGINT`（`Ctrl+C`）或 `SIGTERM`，触发 `.exit(struct scx_exit_info *ei)`，内核在毫秒内将全部任务无损切换回原生 EEVDF。
2. **Watchdog 自动熔断**：NeuroSched-RT 将 `.timeout_ms` 设为 `5000` ms（5 秒，远低于上限 30 秒）。若任何可运行任务滞留超过 5 秒，内核 Watchdog 立即强制卸载 SCX 并回退 EEVDF，并在 `dmesg` 打印精确退出原因（`ei->kind` / `ei->reason`）。
3. **SysRq 人工紧急撤回（最高优先级逃生门）**：
   ```bash
   # 启用 SysRq 调度回退功能（建议压测前预先开启）
   echo 1 | sudo tee /proc/sys/kernel/sysrq
   # 紧急一键卸载任何 sched_ext 调度器并恢复 EEVDF：
   echo S | sudo tee /proc/sysrq-trigger
   # 或在物理键盘按下：Alt + SysRq + S
   ```

---

## 6. BPF Verifier 常见排障手册

| 报错特征 | 根因定位 | 对应 NeuroSched-RT 工程解法 |
| :--- | :--- | :--- |
| `invalid mem access 'map_value_or_null'` | BPF Map / `bpf_task_storage_get` 返回指针未判空即解引用 | 对照红线 `[V-03]`，所有查询后必须显式 `if (!ctx)` 并回退 `SCX_DSQ_GLOBAL` |
| `unreleased reference id=...` | `scx_bpf_get_idle_smtmask()` / `get_idle_cpumask()` 在某早退分支遗漏释放 | 对照红线 `[V-13]`，所有出口路径统一调用 `scx_bpf_put_idle_cpumask()` |
| `BPF program is too large` / `processed 1000001 insns` | 循环未界定或过度 `#pragma unroll` 引起路径爆炸 | 对照红线 `[V-02]`，PIP 链深锁死 `D_max=8`，窃取探测锁死 `steal_max_probes=4` |
| `combined stack size of ... exceeds 512` | 在栈上定义了 `neuro_task_ctx` 等大结构体 | 对照红线 `[V-05]`，全部状态放 `BPF_MAP_TYPE_TASK_STORAGE` 与 `PERCPU_ARRAY` |
| `kfunc scx_bpf_dsq_insert not found` | 在 Linux 6.12 LTS 内核上直接调用了 6.13 重命名后的 kfunc | 确认全部调用均走 `include/scx_compat.bpf.h` 的 `bpf_ksym_exists()` 封装层 |
| `cannot mix FIFO and vtime dispatch on DSQ` | 对同一自定义 DSQ 同时调用了 FIFO 与 vtime 插入 | 对照红线 `[V-14]`，仅 `SCX_DSQ_LOCAL` 用 FIFO，所有自定义 DSQ 统一用 `vtime` |

---

## 7. 国产操作系统 openEuler 生态协同与迁移路径

针对国产服务器操作系统 **openEuler 24.03 LTS**（当前主线基于 Linux 6.6 LTS）及其向 6.12+ 可编程调度演进的部署路径：

1. **当前 openEuler 24.03 LTS 集群（6.6 内核）协同策略**：
   - 可先利用 openEuler 原生 `cpu.qos_level`（`-2 ~ 2`）+ Rubik 实现容器级静态 QoS 与 SMT 同核驱逐，同时在开发验证节点编译运行 NeuroSched-RT 的 **`sim_core/cpp_engine` 与 `sim_core/rust_core`** 进行参数标定（APS 保障配比与带宽水位阈值）。
2. **openEuler 6.12+ / 开启 `sched_ext` 特性的下一代算力节点**：
   - 直接按本手册第 2~3 节通过 `SCX_OPS_SWITCH_PARTIAL` 将 AI 推理容器（如昇腾 Ascend CANN / 鲲鹏推理引擎容器）的宿主调度域平滑接入 NeuroSched-RT，无需重新编译 openEuler 发行版内核即可获得微秒级 LLM `Prefill/Decode` 阶段感知、Bounded-Chain PIP 与带宽令牌桶能力，形成“openEuler 容器级混部基座 + NeuroSched-RT AI 算子级确定性插件”的自主可控组合方案。
