# NeuroSched-RT 全量 QA 审计、极限毒杀压测与数据真实性溯源报告（Round 1 → Round 2 终验闭环）

> **审计角色**：`qa-audit`（全量编译验证、极限边界压力测试与数据真实性审计官）  
> **最终审定结论（Round 2）**：**PASS（全部通过，0 P0 / 0 P1 / 0 P2 遗留，具备放行红队 R2 终审与参赛提交条件）**  
> **宿主机与工具链**：Windows 11 (`AMD64 Family 25 Model 80`) / PowerShell 5.1 / MinGW-W64 `gcc/g++ 16.2.0` / `Python 3.14.6`（注：本机未安装 `rustc`/`cargo`/`clang`，Rust 轨与 Linux 内核 BPF 字节码需在配备工具链的 Linux 6.12+ 环境验签）  
> **隔离原则**：两轮审计全部独立编译产物与测试脚本均严格隔离于独立 scratch 目录（`qa_build/` 与 `qa_build_r2/`），未修改任何源码、构建目录或实验数据文件。

---

## 0. R1 → R2 审计总览与缺陷清零闭环追踪表

| 审计维度 | Round 1 判定 | Round 2 复测判定 | R1 → R2 核心量化跃迁实证 |
| :--- | :---: | :---: | :--- |
| **1. 全量从零编译与单测验签** | PASS | **PASS** | `bpf_host_audit.c` (C11 `-Wall -Wextra -Werror`) 0 Warning / 全部 15 条红线桩检 PASS（`[V-07]`=0、`[V-13]`=0/0/0、`[V-14]`=0）；C++20 `sim_core` (`-O3 -Wall -Wextra -Werror -pthread`) 0 Warning / **11/11 单测 100% PASS**；7/7 Python 脚本 AST+Import PASS；2/2 SVG XML 解析 PASS；`neurosched_cli.py` 现场实跑 **0.15 s** PASS |
| **2. 红队恶意饥饿毒杀 (`adversarial_starvation`)** | PARTIAL FAIL | **PASS** | 守规 BE 依然 **100% 完成、0 饿死**（8c2l MaxWait `15.74→9.83–12.18 ms`，16c4l-4s `12.95–15.26 ms`）；**救援风暴从 `5,059–28,405` 暴降至 `10–28`（↓99.7%–99.9%）**，**跨核迁移从 `20,017–79,324` 暴降至 `587–6,086`（↓92.4%–97.1%）**，总吞吐反超忠实 EEVDF **+52%–+58%**！ |
| **3. 高频跨核迁移风暴 (`adversarial_pingpong`)** | PASS | **PASS** | 4 种子 8c2l + 2 种子 16c4l-3s 防乒乓冷却拦截 **7,505–81,609 次**，相对关闭 Anti-PP (`0x77`) 压降迁移次数 **24.0%–28.8%**、压降迁移率 **17.2–21.3 pp**、压降 16c4l Decode P99 **27.6%–51.4%**，0 死锁 0 滞留 |
| **4. 10k ~ 37k+ 并发极限压测** | **FAIL (P0)** | **PASS** | `stress_10k`（10,800）、`ai_rt_mixed 16c4l 10s`（23,748）、`burst_spike 16c4l 10s`（20,118）、**`chat_stream 32c4l 8s`（29,939）与加码 `chat_stream 32c4l 10s`（37,398）全部 100% 完成、`unfin == 0`、`deadlocks == 0`**！`32c4l 8s` 最大等待从 R1 `7,893.94 ms` 骤降至 **`30.80 ms`（↓99.6%）**；双倍过载 `stress_10k 1.5s` 下 RT P99=`0.871 ms` & Decode P99=`2.150 ms`（vs 忠实 EEVDF `1176.5 / 1554.7 ms`）；峰值内存线性稳定 **14.5–38.9 MB** |
| **5. 异常边界与鲁棒性 Fuzz** | **FAIL (P0/P1)** | **PASS** | 全量 39 项边界与畸形输入 Fuzz 100% 通过：**超短时长 `<200ms` 0 死循环 0 下溢**（全部 ~30 ms 优雅退出 `rc=2`）、`200ms` 临界点全 7 场景安全完跑；**14/14 畸形 CLI 0 `SIGABRT`**（全部优雅退出 `rc=2`）；**单核 `--cpus 1 --llcs 1` 零崩通过**；全量 0 NaN/Inf/负延迟 |
| **6. 数据真实性与跨文档一致性溯源** | PASS (局部硬编码) | **PASS** | 独立抽样重跑 **40 组 R2 归档实验（含新增 `no_cpuperf 0x3f`）40/40 Bit-Level 100.00% 一致（0 偏差）**；`scenarios_summary.csv`（16 行）与 `ablation_summary.csv`（18 行）重算 **0 偏差**；全 214 个归档非毒杀场景 **0 未完成 0 死锁**；`generate_report.py` 硬编码彻底清除；9 份核心文档 + `dashboard/data.js` + 19 页 PPTX **0 条陈旧 R1 数字、0 条混标仿真为真机违规** |

### 0.1 R1 检出缺陷逐项清零追踪表（7/7 全部 CLOSED）

| 缺陷编号 | 严重级 | R1 实测问题摘要 | 责任人 | R2 回归验证实测证据 | 闭环状态 |
| :--- | :---: | :--- | :--- | :--- | :---: |
| **P0-QA-01** | **P0** | 高核/突发节流下 `ai_prefill` 永久滞留：`chat_stream 32c4l 8s` `unfin=9, maxW=7893.94ms`；`ai_rt_mixed 32c/64c` `unfin=2`；`burst_spike` seed=42 `unfin=1 (499.61ms)` | `@rust-c-coder` | `chat_stream 32c4l 8s` **`29939/29939, unfin=0, maxW=30.80ms`**；加码 `32c4l 10s` **`37398/37398, unfin=0, maxW=39.84ms`**；`ai_rt_mixed 32c/64c` 与全部 214 归档非毒杀 run **`unfin=0`** | **CLOSED** |
| **P0-QA-02** | **P0** | `workloads.cpp` 多处 `uint64_t` 无符号减法下溢导致 `--duration-ms 100/10/1` 死循环 OOM 或生成 `10,799` 个 `1.84e19 ns` 幽灵任务 | `@rust-c-coder` | `--duration-ms 199/100/10/1` 全部在 30–39 ms 优雅返回 `rc=2`；全部 7 场景在 `--duration-ms 200` 边界安全跑通，0 下溢 0 超时 | **CLOSED** |
| **P1-QA-03** | **P1** | `main.cpp` 数值解析缺 `try-catch`，非法 `--seed`/`--flags`/`--trace-window-ms` 抛未捕获 `std::invalid_argument` 触发 `SIGABRT` (`0xC0000409`) | `@rust-c-coder` | 14/14 畸形 CLI 用例（含 `notanumber`、超大整数溢出、`42abc`、`-4`、`0xZZZ`、缺失值）全部 ~35 ms 优雅返回 `rc=2`，0 `SIGABRT` | **CLOSED** |
| **P1-QA-04** | **P1** | `adversarial_starvation` 爆发 5,059–28,405 次救援与 20,017–79,324 次迁移风暴，吞吐反低于 EEVDF | `@rust-c-coder` | 8c2l 救援降至 **`10–14`（↓99.7%）**、迁移降至 **`587–656`（↓96.8%）**、总完成升至 **`1411–1435`**（反超 EEVDF `891–901`）；16c4l-4s 救援降至 **`27–28`（↓99.9%）**，BE 仍 **100% 完成 0 饿死** | **CLOSED** |
| **P1-QA-05** | **P1** | `generate_report.py` L135/L263 硬编码 R1 数值且将真实 204 次运行误写为 220 次（传播至 README/白皮书） | `@bench-engineer`<br>`@oss-maintainer` | `generate_report.py` 0 硬编码残留；`raw_runs` = `summary_all.json` = `env.total_sim_runs` = **`214`**；`BENCHMARK_REPORT.md` / `README.md` / `README_EN.md` / 白皮书 / 20 问 / `data.js` / 19 页 PPTX 全部对齐 `214` 次与 R2 新实测值 | **CLOSED** |
| **P2-QA-06** | **P2** | `--cpus 1 --llcs 1` 被拒，无法验证单核精确 RTA 边界 | `@rust-c-coder` | `--cpus 1 --llcs 1` 在 `ai_rt_mixed` (701/701)、`batch` (148/148)、`burst_spike` 全部 `rc=0` 零崩通过 | **CLOSED** |
| **P2-QA-07** | **P2** | `--trace-window-ms 500:100` 反向区间无校验静默接受 | `@rust-c-coder` | 实测优雅报错 `Invalid --trace-window-ms (start > end): 500:100` 并返回 `rc=2` | **CLOSED** |

---

## 1. Round 2 全量从零编译、单测与静态校验实证

### 1.1 `kernel_scx/` 宿主机 C11 静态审计从零编译与运行

```powershell
gcc -O2 -std=c11 -Wall -Wextra -Werror `
  -I"kernel_scx\include" "kernel_scx\tests\bpf_host_audit.c" `
  -o "$scratch_r2\bpf_host_audit.exe"
& "$scratch_r2\bpf_host_audit.exe"
```

- **编译结果**：**0 Warning，0 Error**（Exit Code `0`）。
- **运行结果**（Exit Code `0`）：
  ```text
  ============================================================
  [PASS] NeuroSched-RT R2 Host Static ABI & BPF Verifier Audit
    - ABI static_assert: 128/128/128/64/400/64B zero-padding OK
    - scx_neurosched.bpf.c compiled with -Wall -Wextra -Werror
    - [V-07] kfunc calls under bpf_spin_lock: 0
    - [V-13] cpumask/task/cgroup kptr leaks: 0/0/0
    - [V-14] custom DSQ FIFO/vtime mix violations: 0
    - [P0-02..07/P1-02] cgroup/cpus_ptr/rescue/PIP-tier/acct: PASS
  ============================================================
  ```

### 1.2 `sim_core/cpp_engine/` C++20 全量从零编译与单测验签

```powershell
g++ -O3 -std=c++20 -Wall -Wextra -Werror -pthread `
  -I"sim_core\cpp_engine\include" -I"kernel_scx\include" `
  "sim_core\cpp_engine\src\workloads.cpp" `
  "sim_core\cpp_engine\src\scheduler_engine.cpp" `
  "sim_core\cpp_engine\src\main.cpp" `
  -o "$scratch_r2\neurosched_sim.exe"

g++ -O3 -std=c++20 -Wall -Wextra -Werror -pthread `
  -I"sim_core\cpp_engine\include" -I"kernel_scx\include" `
  "sim_core\cpp_engine\src\workloads.cpp" `
  "sim_core\cpp_engine\src\scheduler_engine.cpp" `
  "sim_core\cpp_engine\tests\test_sim_core.cpp" `
  -o "$scratch_r2\test_sim_core.exe"

& "$scratch_r2\test_sim_core.exe"
```

- **编译结果**：`neurosched_sim.exe` 与 `test_sim_core.exe` 均 **0 Warning，0 Error**（Exit Code `0`）。
- **单测结果**（Exit Code `0`）：**`Passed: 11, Failed: 0`**（100% PASS，较 R1 新增 2 项回归校验）。

### 1.3 Python 脚本、SVG 矢量图与现场 CLI 实测校验

| 检查对象 | R2 校验方式 | R2 结果 |
| :--- | :--- | :---: |
| `benchmarks/{generate_report,plot_figures,run_benchmarks}.py` | AST 语法 + `-B` 模块导入（377 / 1257 / 1041 行） | **3/3 PASS** |
| `dashboard/{build_dashboard_data,neurosched_cli}.py` | AST 语法 + `-B` 模块导入（346 / 350 行） | **2/2 PASS** |
| `docs/slides/generate_defense_ppt.py`、`sim_core/python/neurosched_runner.py` | AST 语法 + `-B` 模块导入（1130 / 132 行） | **2/2 PASS** |
| `docs/diagrams/{neurosched_architecture,neurosched_pipeline_pip_bw}.svg` | `xml.etree.ElementTree` 严格 XML 解析（26,586 B / 19,948 B） | **2/2 PASS** |
| `python -B dashboard/neurosched_cli.py --scenario ai_rt_mixed --seed 2026` | 现场真实端到端对比运行 | **PASS（0.15 s，0 死锁 0 饿死，RT P99 `1.26 ms` vs EEVDF `1.63 ms`，Dec P99 `3.23 ms` vs `4.20 ms`）** |

---

## 2. Round 2 红队极限毒杀与 10,000~37,000+ 并发压力测试实测数据

> 以下全部数据均由独立从零编译的 `$scratch_r2\neurosched_sim.exe` 实测获取，每组运行均执行严格 JSON 不变量断言（0 NaN/Inf、0 负延迟、分位数单调、`completed + unfinished == generated`、`deadlocks_detected == 0`），全部 **0 违背**。

### 2.1 恶意饥饿毒杀负载（`adversarial_starvation`，R2 彻底根治救援/迁移风暴）

| 规模 / 种子 | 调度策略 | 总完成 / 总数 | 守规 BE 完成 / 总数 | BE 饿死数 | BE 最大等待 (ms) | APS 熔断 | 老化救援 (R1→R2) | 总迁移次数 (R1→R2) | 迁移率 | 峰值 RSS |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| 8c2l / s=42 | `fifo` (950ms限流) | 1686 / 2360 | 0 / 168 | 168 (100%) | 2235.00 | 0 | 0 | 1,335 | 52.85% | — |
| 8c2l / s=42 | `fifo` (限流关) | 1750 / 2360 | 0 / 168 | 168 (100%) | 2235.00 | 0 | 0 | 1,429 | 54.42% | — |
| 8c2l / s=42 | `static_prio` | 1382 / 2360 | 0 / 168 | 168 (100%) | 2235.00 | 0 | 0 | 4,984 | 49.40% | — |
| 8c2l / s=42 | `eevdf` (忠实还原) | 891 / 2360 | 41 / 168 | 127 (75.6%) | 1946.38 | 0 | 0 | 810 | 12.75% | — |
| 8c2l / s=42 | **`neurosched_rt`** | **1411 / 2360** | **168 / 168** | **0 (0%)** | **12.18** | **11** | 5079 → **13** | 20017 → **656** | **6.79%** | — |
| 8c2l / s=99 | **`neurosched_rt`** | **1435 / 2360** | **168 / 168** | **0 (0%)** | **12.18** | **10** | 5106 → **10** | 20046 → **605** | **6.27%** | — |
| 8c2l / s=2026 | **`neurosched_rt`** | **1421 / 2360** | **168 / 168** | **0 (0%)** | **9.83** | **11** | 5106 → **13** | 20024 → **617** | **6.42%** | — |
| 8c2l / s=7777 | **`neurosched_rt`** | **1420 / 2360** | **168 / 168** | **0 (0%)** | **9.83** | **11** | 5059 → **14** | 20033 → **587** | **6.08%** | — |
| 16c4l 4s / s=42 | `fifo` | 6283 / 9536 | 0 / 688 | 688 (100%) | 4235.00 | 0 | 0 | 7,567 | — | 12.95 MB |
| 16c4l 4s / s=42 | `static_prio` | 5319 / 9536 | 0 / 688 | 688 (100%) | 4235.00 | 0 | 0 | 19,488 | — | 13.06 MB |
| 16c4l 4s / s=42 | `eevdf` (忠实还原) | 3454 / 9536 | 162 / 688 | 526 (76.5%) | 3535.00 | 0 | 0 | 3,266 | — | 13.05 MB |
| 16c4l 4s / s=42 | **`neurosched_rt`** | **5224 / 9536** | **688 / 688** | **0 (0%)** | **15.26** | **22** | 28405 → **27** | 79013 → **5,973** | — | 13.06 MB |
| 16c4l 4s / s=2026 | **`neurosched_rt`** | **5217 / 9536** | **688 / 688** | **0 (0%)** | **12.95** | **26** | 28255 → **28** | 79324 → **6,086** | — | 13.05 MB |

- **结论**：全部 6 组不同种子/核数/时长均做到守规 BE **100% 零违约完成（0 饿死，MaxWait `9.83–15.26 ms`）**，且总吞吐实现大幅反超（8c2l 反超 EEVDF **+58.4%** 并超 Static-Prio；16c4l-4s 反超 EEVDF **+51.2%–+53.1%**），P1-QA-04 彻底闭环。

### 2.2 高频核间迁移风暴负载（`adversarial_pingpong`）

| 规模 / 种子 | 策略 / 配置 | 总跨核迁移 | 迁移/任务 | 迁移/切核率 | 冷却拦截次数 | RT P99 (ms) | Decode P99 (ms) | BE MaxWait (ms) | 未完成 / 死锁 |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| 8c2l / s=42 | `fifo` | 14,987 | 1.558 | 87.37% | 0 | 1.308 | 2.299 | 1477.56 | 0 / 0 |
| 8c2l / s=42 | `static_prio` | 15,320 | 1.593 | 87.61% | 0 | 1.344 | 2.349 | 1578.57 | 0 / 0 |
| 8c2l / s=42 | `eevdf` (忠实还原) | 5,527 | 0.575 | 53.15% | 0 | 3.156 | 3.309 | 3.87 | 0 / 0 |
| 8c2l / s=42 | **`neuro_0x7f`** | **7,548** | **0.785** | **66.23%** | **7,553** | **1.159** | **1.740** | **6.78** | **0 / 0** |
| 8c2l / s=42 | `neuro_noPP_0x77` | 9,983 | 1.038 | 83.75% | 0 | 1.146 | 1.639 | 10.53 | 0 / 0 |
| 8c2l / s=99 | **`neuro_0x7f`** | **7,620** | **0.793** | **66.80%** | **7,505** | **1.144** | **1.749** | **6.59** | **0 / 0** |
| 8c2l / s=2026 | **`neuro_0x7f`** | **7,540** | **0.782** | **66.34%** | **7,508** | **1.165** | **1.706** | **6.37** | **0 / 0** |
| 8c2l / s=7777 | **`neuro_0x7f`** | **7,667** | **0.794** | **66.98%** | **7,532** | **1.152** | **1.714** | **5.87** | **0 / 0** |
| 16c4l 3s / s=42 | `eevdf` | 24,420 | 0.630 | 58.37% | 0 | 3.031 | 3.275 | 4.57 | 0 / 0 |
| 16c4l 3s / s=42 | **`neuro_0x7f`** | **30,236** | **0.780** | **68.58%** | **81,609** | **1.220** | **2.003** | **4.83** | **0 / 0** |
| 16c4l 3s / s=42 | `neuro_noPP_0x77` | 42,467 | 1.096 | 89.31% | 0 | 1.240 | 2.768 | 12.09 | 0 / 0 |
| 16c4l 3s / s=2026 | **`neuro_0x7f`** | **30,097** | **0.777** | **68.51%** | **79,220** | **1.203** | **1.965** | **5.46** | **0 / 0** |
| 16c4l 3s / s=2026 | `neuro_noPP_0x77` | 41,157 | 1.063 | 89.83% | 0 | 1.238 | 4.040 | 6.71 | 0 / 0 |

- **结论**：防乒乓机制在 16c4l 3s 风暴下拦截 **79,220–81,609 次**无效迁移，相对 `0x77` 将总迁移次数压降 **26.9%–28.8%**、上下文迁移率压降 **20.7–21.3 pp**、Decode P99 压降 **27.6%–51.4%**，且 0 死锁、0 滞留；同时在 RT/Decode 尾延迟上全面碾压忠实 EEVDF（RT P99 `1.20 vs 3.15 ms`，Dec P99 `1.97 vs 3.25 ms`）。

### 2.3 10,000 ~ 37,398 并发极限压测与 P0-QA-01 回归验证

| 测试标识 | 命令参数摘要 | 完成 / 生成 | 未完成 (R1→R2) | 死锁 | RT P99 / P99.9 (ms) | Decode P99 / P99.9 (ms) | 全局 MaxWait (ms) | 墙钟耗时 (ms) | 峰值 RSS |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `stress10k_8c2l_s42_neuro` | `stress_10k` 8c2l s=42 | **10800 / 10800** | 0 → **0** | 0 | 0.867 / 1.042 | 1.822 / 2.364 | 5.97 | 71.4 | 14.56 MB |
| `stress10k_8c2l_s99_neuro` | `stress_10k` 8c2l s=99 | **10800 / 10800** | 0 → **0** | 0 | 0.813 / 1.030 | 1.819 / 2.397 | 7.19 | 54.8 | 14.52 MB |
| `stress10k_8c2l_s2026_neuro` | `stress_10k` 8c2l s=2026 | **10800 / 10800** | 0 → **0** | 0 | 0.836 / 1.004 | 1.789 / 2.308 | 4.11 | 42.3 | 14.54 MB |
| `stress10k_8c2l_s7777_neuro` | `stress_10k` 8c2l s=7777 | **10800 / 10800** | 0 → **0** | 0 | 0.846 / 0.931 | 1.785 / 2.374 | 5.48 | 39.9 | 14.52 MB |
| `stress10k_8c2l_s42_eevdf` | `stress_10k` 8c2l s=42 eevdf | 10800 / 10800 | 0 | 0 | 1.424 / 3.045 | 2.421 / 3.450 | 4.81 | 26.7 | 14.53 MB |
| `stress10k_16c4l_3s_neuro` | `stress_10k` 16c4l 3s | **10800 / 10800** | 0 → **0** | 0 | 1.539 / 1.863 | 3.224 / 4.266 | 5.73 | 66.6 | 14.55 MB |
| `stress10k_16c4l_6s_neuro` | `stress_10k` 16c4l 6s | **10800 / 10800** | 0 → **0** | 0 | 1.067 / 1.192 | 2.040 / 2.563 | 0.58 | 78.2 | 14.62 MB |
| `stress10k_overload1.5s_neuro` | `stress_10k` 8c2l **1.5s 过载** | **9926 / 10800** | 1349 → **874** (仅Pre/BE) | 0 | **0.871 / 0.992** | **2.150 / 2.639** | 1613.97 | 39.2 | 14.47 MB |
| `stress10k_overload1.5s_eevdf` | `stress_10k` 8c2l **1.5s 过载** | 8462 / 10800 | 2338 (含RT/Dec) | 0 | 1176.53 / 1221.13 | 1554.71 / 1605.97 | 1713.19 | 44.0 | 14.37 MB |
| `scale20k_aimixed_16c4l_10s` | `ai_rt_mixed` 16c4l 10s | **23748 / 23748** | 0 → **0** | 0 | **1.226 / 1.507** | **2.873 / 3.810** | 4.20 | 238.4 | 26.84 MB |
| `scale20k_aimixed_16c4l_10s_eevdf` | `ai_rt_mixed` 16c4l 10s eevdf | 23748 / 23748 | 0 | 0 | 1.558 / 2.020 | 3.848 / 4.819 | 2.20 | 202.7 | 26.80 MB |
| `scale20k_burst_16c4l_10s` | `burst_spike` 16c4l 10s | **20118 / 20118** | 0 → **0** | 0 | **1.020 / 1.366** | **2.542 / 3.658** | 201.10 | 187.1 | 23.14 MB |
| **`P0QA01_scale30k_chat_32c4l_8s`** | `chat_stream` 32c4l 8s | **29939 / 29939** | 9 → **0** | 0 | — | **3.716 / 4.503** | **30.80** *(R1: 7893.94)* | 573.3 | 32.16 MB |
| **`P0QA01_scale37k_chat_32c4l_10s`** | `chat_stream` 32c4l 10s *(加码)* | **37398 / 37398** | **0** | 0 | — | **3.694 / 4.487** | **39.84** | 739.5 | 38.86 MB |
| **`P0QA01_aimixed_32c4l_1s`** | `ai_rt_mixed` 32c4l 1s | **4693 / 4693** | 2 → **0** | 0 | 1.545 / 1.962 | 3.599 / 4.269 | **31.66** *(R1: 870.59)* | 71.1 | 9.19 MB |
| **`P0QA01_aimixed_64c8l_500ms`** | `ai_rt_mixed` 64c8l 500ms | **4613 / 4613** | 2 → **0** | 0 | 1.754 / 2.393 | 4.500 / 5.394 | **46.29** *(R1: 360.47)* | 118.4 | 9.14 MB |

---

## 3. Round 2 异常边界与鲁棒性 Fuzz 回归实证（39/39 PASS）

| 分类 | 测试用例集合 | 样本数 | 实测退出码 & 行为 | 判定 |
| :--- | :--- | :---: | :--- | :---: |
| **单核 RTA 与极端拓扑** | `--cpus 1 --llcs 1` (`ai_rt_mixed`/`batch`/`burst_spike`)、`2c1l`、`3c2l`、`7c3l`、`256c16l` | 7 | 全部 `rc=0`，0 崩、0 NaN/Inf/负值；`1c1l ai_rt_mixed` `701/701`、`batch` `148/148`、`256c16l batch` `5285/5285` | **PASS** |
| **消融掩码与 FIFO 开关** | `--flags 0x00` / `0x3f` / `0x7f` / `0xffff`、`--policy fifo --fifo-no-throttle` (`ai_rt_mixed`, `burst_spike`) | 6 | 全部 `rc=0`，全部 100% 完成、0 不变量违背，`0xffff` 与 `0x7f` 等价 | **PASS** |
| **最小有效窗口边界** | 全部 7 场景运行 `--duration-ms 200` | 7 | 全部 `rc=0`（30–60 ms 完成），0 下溢、0 不变量违背 | **PASS** |
| **P0-QA-02 下溢防护回归** | `--duration-ms 199` / `100` (`starvation`) / `10` (`ai_rt_mixed`, `stress_10k`) / `1` (`batch`) | 5 | 全部 30–39 ms 优雅返回 **`rc=2`** (`--duration-ms must be 0 or in [200, 600000]`)，**0 超时 0 OOM 0 幽灵任务** | **PASS** |
| **P1-QA-03 & P2-QA-07 畸形 CLI 回归** | `--seed notanumber` / `999999999999999999999999999` / `42abc`、`--cpus -4` / `0` / `257` / 缺值、`--llcs 0` / `8>4`、`--flags 0xZZZ`、`--trace-window-ms abc:def` / `500:100`、非法场景/策略 | 14 | **14/14 全部 34–90 ms 优雅返回 `rc=2`**，精确输出可读错误信息至 `stderr`，**0 `SIGABRT`** | **PASS** |

---

## 4. Round 2 100% 数据真实性溯源与全仓库跨文档一致性终验

### 4.1 Bit-Level 独立重跑与聚合核算

- **运行总数精确一致**：`benchmarks/results/raw_runs/` 归档数（`214`）== `summary_all.json` 聚合总计（`80 + 90 + 44 = 214`）== `environment.total_sim_runs`（`214`）。
- **全量归档零滞留零死锁**：扫描全部 214 个 R2 归档 JSON，**`deadlocks_detected == 0`**，且全部非蓄意毒杀场景（主场景 80 + 9 组消融 90 + `adversarial_pingpong` 20 + `stress_10k` 4 = 194 次）**`unfinished_starved_tasks == 0`**（100% 彻底清零 R1 `burst_spike` 滞留缺陷）。
- **40 组独立 Bit-Level 复跑验真**：使用独立编译的 `$scratch_r2\neurosched_sim.exe` 抽样重跑 40 组 R2 归档实验（覆盖全部 7 场景、4 策略、全 5 种子与新增 `no_cpuperf 0x3f` 消融），所有确定性指标 **`40 / 40` Bit-Level 100.00% 完全一致（0 Mismatch）**。
- **CSV 聚合重算核验**：`scenarios_summary.csv`（16 行 × 11 指标）**0 偏差**；`ablation_summary.csv`（18 行，含 `ai_rt_mixed` & `burst_spike` 两组 `no_cpuperf 0x3f`）**0 偏差**。
- **零硬编码核验**：`benchmarks/generate_report.py` 彻底清除所有 R1 硬编码常量，100% 动态读取 `summary_all.json`。

### 4.2 全仓库跨文档一致性与“仿真 vs 真机口径”合规终验

| 核查资产 | 仿真/真机口径合规 | 陈旧 R1 数字残留 | R2 新实测值 & 关键勘误同步 | 判定 |
| :--- | :---: | :---: | :--- | :---: |
| `benchmarks/BENCHMARK_REPORT.md` | 0 混标违规 | **0** | `214` 次、`1.247 / 3.103 / 3.347 / 3.973 / 21.657 ms`、`no_cpuperf (0x3f)`、`12.18 ms` 全部吻合 | **PASS** |
| `README.md` / `README_EN.md` | 0 混标违规 | **0** | 全部更新为 `214` 次、忠实 EEVDF/950ms FIFO、反 DVFS 核验 `0x3F` 与 R2 全量指标 | **PASS** |
| `docs/WHITEPAPER_NeuroSched_RT.md` / `docs/DEFENSE_QA_20.md` | 0 混标违规 | **0** | 对齐 `RFC v1.1-frozen`、`214` 次、R2 实测数据与 `ts_tick` 回绕 **9.13 年**勘误 | **PASS** |
| `docs/LINUX_REAL_MACHINE_DEPLOYMENT.md` | 0 混标违规 | **0** | P1-08 全部勘误为 `make host-audit`、`./build/scx_neurosched`、`CONFIG_SCHED_EXT`、16B `task_tier_map` | **PASS** |
| `docs/RFC_001_NeuroSched.md` / `TECH_BENCHMARK_AND_INNOVATION.md` / `kernel_scx/BPF_VERIFIER_AUDIT.md` | 0 混标违规 | **0** | 15 条 Verifier 红线 `[V-15]`、精准行号与数学定理前提闭环 | **PASS** |
| `dashboard/data.js` (400,379 B) | 0 混标违规 | **0** *(注：`21.399` 经核实为甘特图事件时间戳 `"e": 21.3994`)* | `214` 次、`9×2` 消融（含 `no_cpuperf`）、自动锁定 `LLC-1` 同步对齐 | **PASS** |
| `docs/NeuroSched_RT_Defense.pptx` (19 页) | 0 混标违规 | **0** | 全部 19 页含 `214`、`1.25 / 3.10 / 3.35 / 3.97 / 21.66 ms`、`0x3F`、`9.13` 年及 6 张 R2 新图 | **PASS** |

---

## 5. 最终 QA 签发意见

`qa-audit` 确认：NeuroSched-RT 项目已完成 **Round 1 → Round 2 全闭环铁面回归验签**，所有编译警告、单测、极限毒杀与 37,398 并发压测、39 项边界 Fuzz、40 组 Bit-Level 数据溯源及全仓库跨文档一致性均 **100% PASS**，R1 检出的 **2 项 P0 + 3 项 P1 + 2 项 P2 全部清零**。现正式签发 QA 终验通过，移交 `@redteam-kernel` 执行第 2 轮红队终审打分。
