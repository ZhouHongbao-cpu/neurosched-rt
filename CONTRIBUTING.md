# 参与贡献 NeuroSched-RT (Contributing Guide)

感谢您关注 **NeuroSched-RT**！本项目致力于在 Linux 6.12+ `sched_ext` 生态与国产操作系统（openEuler / OpenHarmony）演进方向上，打造面向异构 AI 推理混部负载的确定性低抖动调度框架。欢迎操作系统内核开发者、AI 推理系统工程师与高校研究者提交 Issue、RFC 讨论与 Pull Request。

---

## 1. 仓库模块化边界

提交代码前，请先阅读冻结架构契约 [`docs/RFC_001_NeuroSched.md`](docs/RFC_001_NeuroSched.md) 与技术对标报告 [`docs/TECH_BENCHMARK_AND_INNOVATION.md`](docs/TECH_BENCHMARK_AND_INNOVATION.md)，并遵循以下目录职责划分：

| 目录 | 定位与职责 | 许可证 |
| :--- | :--- | :--- |
| `kernel_scx/` | Linux 6.12+ `sched_ext` eBPF 内核态调度器（`.bpf.c`）、跨版本 CO-RE 兼容层、libbpf 用户态加载器与宿主机静态审计桩 | `GPL-2.0-only`（共享 ABI 头文件双许可） |
| `sim_core/` | 高精度多核周期级 C++20 调度仿真引擎（`cpp_engine/`）与算法 1:1 对等 Rust 核心（`rust_core/`） | `Apache-2.0` |
| `benchmarks/` | 自动化多场景/消融基准压测总控、科研级 300 DPI 绘图脚本与实验报告 | `Apache-2.0` |
| `dashboard/` | 单文件零外网依赖交互式演示看板与终端 3 秒实时对比 CLI | `Apache-2.0` |
| `docs/` | 冻结 RFC、技术对标报告、国赛白皮书、真机部署手册、答辩材料与 SVG 架构图 | `Apache-2.0` |

---

## 2. 双轨 1:1 一致性铁律（必须遵守）

NeuroSched-RT 采用 **内核 eBPF 轨 (`kernel_scx/`) 与 仿真/控制面轨 (`sim_core/`) 1:1 算法对等设计**。任何涉及核心调度策略的修改，必须同时满足：

1. **ABI 零隐式填充校验**：修改 `kernel_scx/include/neuro_abi.h` 中任一核心结构体（`neuro_task_ctx` 128B、`neuro_cpu_ctx` 128B、`neuro_bw_bucket` 128B、`neuro_lock_ctx` 64B、`neuro_sched_cfg` 400B、`neuro_aps_domain_state` 64B）后，必须同步更新 `sim_core/rust_core/src/abi.rs` 并确保 C `_Static_assert`、C++ `static_assert` 与 Rust `const_assert` 全部通过。
2. **纯算法函数 bit-for-bit 等价**：核心纯整数决策函数（`neuro_calc_eff_prio`、`neuro_encode_vtime_key`、`neuro_bw_calc_refill_rate`、`neuro_bw_step_state`、`neuro_pip_boost_chain`）在 eBPF C、C++20 与 Rust 三端必须保持逐比特完全一致。
3. **禁止在调度热路径引入浮点与变量除法**：统一使用 Q10 定点（`>> 10`）、纳秒转毫秒位移（`>> 20`）与债务半衰位移（`>> 24`）。

---

## 3. BPF Verifier 15 条红线提交前自检

修改 `kernel_scx/*.bpf.c` 前，请对照 `docs/RFC_001_NeuroSched.md` (`v1.1-frozen`) 第 7.6 节与 `kernel_scx/BPF_VERIFIER_AUDIT.md` 完成全部自检：

- [ ] **[V-01]** 严格零浮点（无 `float` / `double`）
- [ ] **[V-02]** 全部循环具备编译期小常数上界（`NEURO_MAX_TIERS=4`, `NEURO_PIP_MAX_DEPTH=8`, `NEURO_MAX_HELD_LOCKS=8`, `NEURO_STEAL_MAX_PROBES=4`）
- [ ] **[V-03]** 所有 `bpf_task_storage_get` / `bpf_map_lookup_elem` 返回值均显式判空且具备 `SCX_DSQ_GLOBAL` 安全兜底
- [ ] **[V-04]** 数组下标均经位掩码或显式边界收敛（如 `tier & 3U`）
- [ ] **[V-05]** 栈帧空间严控 $\le 512$ 字节（避免在栈上声明大结构体）
- [ ] **[V-06]** 零动态内存分配，每任务状态放 `BPF_MAP_TYPE_TASK_STORAGE`，每核状态放 `BPF_MAP_TYPE_PERCPU_ARRAY`
- [ ] **[V-07]** 严禁在持有 `bpf_spin_lock` 时调用 `scx_bpf_consume` / `scx_bpf_dsq_move_to_local` / `scx_bpf_kick_cpu`
- [ ] **[V-08]** 热路径无变量除法（`u64 / var`）
- [ ] **[V-09]** 所有时间戳差值均防御无符号下溢与上限 clamp
- [ ] **[V-10]** Bankruptcy 软熔断与带宽节流均保留 Liveness Floor，满足 $T_{\text{starve\_max}} \ll \text{timeout\_ms}$ 防 Watchdog 卸载
- [ ] **[V-11]** `scx_bpf_create_dsq()` 仅在 `BPF_STRUCT_OPS_SLEEPABLE(neuro_init)` 中调用
- [ ] **[V-12]** 双轨纯决策函数交叉测试通过
- [ ] **[V-13]** `scx_bpf_get_idle_cpumask()` / `scx_bpf_get_idle_smtmask()` 在每条控制流分支均严格配对 `scx_bpf_put_idle_cpumask()`
- [ ] **[V-14]** 严禁在同一自定义 DSQ 上混用 FIFO 插入与 `vtime` 插入
- [ ] **[V-15]** 选核与派发前强制校验 `bpf_cpumask_test_cpu(cpu, p->cpus_ptr)` 防亲和变更触发 `scx_ops_error`

---

## 4. 本地验证流程

提交 PR 前请在本地执行以下检查并确保零警告、零失败：

1. **宿主机内核态逻辑与 ABI 静态审计**：
   ```bash
   cd kernel_scx && make host-audit
   # 或手动执行：
   gcc -O2 -Wall -Wextra -Werror -std=c11 -Ikernel_scx/include kernel_scx/tests/bpf_host_audit.c -o kernel_scx/build/bpf_host_audit
   ./kernel_scx/build/bpf_host_audit
   ```
2. **C++20 仿真引擎编译与全套单元测试**：
   - Windows PowerShell：运行 `sim_core/cpp_engine/build.ps1` 并执行 `test_sim_core.exe`
   - Linux / WSL：进入 `sim_core/cpp_engine/` 执行 `make test`
3. **Linux 6.12+ 真机 eBPF 编译与加载验证（具备 Linux 真机环境时）**：
   - 进入 `kernel_scx/` 执行 `make`，并按 [`docs/LINUX_REAL_MACHINE_DEPLOYMENT.md`](docs/LINUX_REAL_MACHINE_DEPLOYMENT.md) 验证 `bpftool` 校验器日志无错误。
4. **实验复现一致性（严禁伪造数据）**：
   - 任何修改调度参数或算法的 PR，须重新运行 `python benchmarks/run_benchmarks.py` 与 `python benchmarks/plot_figures.py`，如实附上真实运行前后对比结果。

---

## 5. Commit 规范与协作礼仪

- 推荐遵循 Conventional Commits 格式，例如：
  - `feat(kernel_scx): add CO-RE fallback for scx_bpf_now on Linux 6.12`
  - `fix(sim_core): clamp bandwidth token refill delta against TSC skew`
  - `docs(whitepaper): sync ablation latency numbers from benchmark run`
- 请确保每个新增源文件顶部均包含正确的 `SPDX-License-Identifier` 声明。
- 社区奉行开放、尊重、以数据和内核实证为准则的技术讨论文化。
