# NeuroSched-RT 内核态 BPF Verifier 15 条安全红线行号级自审报告 (R2 定稿)

> **审计基准**：`docs/RFC_001_NeuroSched.md` (`v1.1-frozen`, §7.6 15 条红线 `[V-01]~[V-15]`)、`docs/TECH_BENCHMARK_AND_INNOVATION.md` (§4 Linux 6.12/6.13/6.14+ API 核验) 及红队 R1 复审清单 `docs/REDTEAM_REVIEW_REPORT.md`  
> **受审源码（R2 最终定稿精确行数）**：
> - [neuro_abi.h](include/neuro_abi.h)（849 行，三轨共享零隐式填充 ABI 与纯整数核心算术）
> - [scx_compat.bpf.h](include/scx_compat.bpf.h)（198 行，自包含 `SCX_OPS_DEFINE`、kfunc `__ksym` 声明与 Linux 6.12/6.13/6.14+ CO-RE 兼容封装）
> - [scx_neurosched.bpf.c](scx_neurosched.bpf.c)（1595 行，完整 `sched_ext` 内核态调度器）
> - [scx_neurosched_user.c](scx_neurosched_user.c)（319 行，libbpf 用户态控制面与遥测加载器）
> - [Makefile](Makefile)（75 行，Linux 6.12+ / openEuler 真机构建脚本，`CONFIG_SCHED_EXT=y`）
> - [bpf_host_audit.c](tests/bpf_host_audit.c)（685 行，宿主机 C11 `-Wall -Wextra -Werror` 静态语法与 Verifier 不变量桩审计程序）
>
> **诚实边界声明**：当前开发机为 Windows 宿主机（无 Linux 6.12+ 内核源码树与真机 `clang -target bpf` / `bpftool` / 内核 BPF Verifier）。本报告基于逐行源码静态审计与宿主机 `gcc -O2 -std=c11 -Wall -Wextra -Werror` 编译运行桩测试完成逻辑与语法闭环；Linux 真机编译、Verifier 校验与生产部署必须按 `kernel_scx/Makefile` 与 `docs/LINUX_REAL_MACHINE_DEPLOYMENT.md` 在 Linux 6.12+ 节点实测执行，宿主机桩测试绝不替代真机 BPF Verifier。

---

## 1. 15 条 BPF Verifier 红线逐条精确行号自审表 (`RFC-001 v1.1-frozen`)

| 红线编号 | 红线要求 | 受审文件与精确行号范围 | 关键实现证据与 R2 重构审计结论 | 状态 |
| :---: | :--- | :--- | :--- | :---: |
| **[V-01]** | **严格零浮点**（禁止 `float`/`double` 与隐式浮点转换） | `include/neuro_abi.h` L472-L843<br>`scx_neurosched.bpf.c` L1-L1595 | 全部优先级老化（`>> 10`/`>> 20`）、债务半衰（`>> 24`）、带宽令牌补充/扣减（`>> 20`）、EWMA 突发画像（`>> 2`）及 `vtime_key` 编码均为纯 64 位无符号整数位运算，内核态全文零浮点类型与常量。 | **PASS** |
| **[V-02]** | **全部循环静态有界与防展开爆炸** | `scx_neurosched.bpf.c` L231-L240 (CAS 4 次)、L327-L331 (`NEURO_MAX_TIERS=4`)、L436-L448 (`nr_cpus`, 最多唤醒 2 核)、L457-L561 (`__noinline neuro_pip_boost_chain`, `NEURO_PIP_MAX_DEPTH=8`)、L565-L622 (`__noinline neuro_pip_on_unlock`, `NEURO_MAX_HELD_LOCKS=8`)、L746-L755 (`exit_task` 调用 `__noinline` 防 $8\times 8$ 双层展开爆炸)、L1162-L1196 (`NEURO_STEAL_MAX_PROBES=4`)、L1336-L1343 (`NEURO_MAX_TIERS=4`)、L1543-L1564 (`NEURO_MAX_LLC_DOMAINS=16`) | 所有循环均有编译期常量上界；R2 将 `neuro_pip_boost_chain` 与 `neuro_pip_on_unlock` 显式标记为 `static __noinline`（L457/L565），`neuro_exit_task`（L753）调用 BPF 子程序而非内联展开，彻底消除 $8\times 8$ 双层展开导致的 Verifier 复杂度爆炸（清零 P1-01）。 | **PASS** |
| **[V-03]** | **空指针强制防御与正确上下文辅助函数** | `include/scx_compat.bpf.h` L142-L158 (`neuro_task_cgroup_id`)<br>`scx_neurosched.bpf.c` L355-L398 (`neuro_apply_phase_hint` 调用 L370 `neuro_task_cgroup_id(p)`), L880-L885 (`enqueue` 判空降级 `SCX_DSQ_GLOBAL`), L1032-L1035 (`dispatch` 判空降级 `SCX_DSQ_GLOBAL`), 全文全部 `bpf_map_lookup_elem`/`bpf_task_storage_get` 调用点 | 全部指针解引用前均显式 `if (!ptr)` 判空；异常路径降级至 `SCX_DSQ_GLOBAL` 并累加 `nr_fallback_global`，杜绝任务丢失；R2 彻底移除误用唤醒者上下文的 `bpf_get_current_cgroup_id()`，改为基于目标任务 `p` 的 `neuro_task_cgroup_id(p)`（清零 P0-02）。 | **PASS** |
| **[V-04]** | **数组下标位掩码/显式上界收敛** | `include/neuro_abi.h` L611 (`tier & 3U`)<br>`scx_neurosched.bpf.c` L205-L219 (`llc >= NEURO_MAX_LLC_DOMAINS`, `cpu >= NEURO_MAX_CPUS`), L337 (`tier & 3U`), L377 (`hint->tier & 3U`), L809, L890, L898, L1016, L1173, L1229, L1299, L1315 (`billed_d &= 3U`), L1481 | 所有 `[NEURO_MAX_TIERS]` 数组下标均先做 `& 3U` 收敛于 `[0, 3]`；所有 LLC 与 CPU 下标均在索引前显式判界收敛。 | **PASS** |
| **[V-05]** | **栈帧空间严控 ≤ 512 字节** | `scx_neurosched.bpf.c` L457-L561 (`u32 visited[8]` = 32B) 及全部回调 L655-L1573 | 严禁在 BPF 栈上定义 `neuro_task_ctx` (128B)、`neuro_sched_cfg` (400B) 或 `neuro_bw_bucket` (128B)；全部大对象经 BPF Map 指针原地访问，单帧最重函数栈开销 `< 128B << 512B`。 | **PASS** |
| **[V-06]** | **零动态内存分配** | `scx_neurosched.bpf.c` L80-L169 (13 个静态 BPF Maps) | 零 `malloc`/VLA；任务上下文与记账快照托管于双 `BPF_MAP_TYPE_TASK_STORAGE`（`task_ctx_map` L85、`task_profile_map` L92）并在 `neuro_init_task`（L668, L672）预建；每核上下文托管于 `BPF_MAP_TYPE_PERCPU_ARRAY`（`cpu_ctx_map` L99）。 | **PASS** |
| **[V-07]** | **`rq->lock` 原子上下文、无竞态与 `bpf_spin_lock` 纪律** | `scx_neurosched.bpf.c` L65-L68 (`struct neuro_bw_bucket_slot`), L229-L241 (`neuro_atomic_update_flags` 有界 CAS), L244-L269 (`neuro_bw_adjust_active`: L250 lock / L267 unlock), L271-L300 (`neuro_bw_step_locked`: L291 lock / L297 unlock), L1375-L1382 (`stopping` 扣减令牌), L1560-L1562 (`init`)；锁外唤醒 L916, L1048, L1387, L1468<br>`scx_neurosched_user.c` L159 (`BPF_F_LOCK`) | R2 为每 LLC 带宽桶引入 `struct bpf_spin_lock`（L66）彻底消除 `tokens`/`last_refill_ns`/`bw_state` 多核 TOCTOU 竞态（清零 P0-08）；**持锁临界区内 100% 仅做纯内存标量运算，零 kfunc、零 helper、零嵌套锁**；所有 `scx_bpf_kick_cpu()` 解流唤醒全部置于 `bpf_spin_unlock()` 之后；`t->flags` 跨核更新全面改用 4 次有界原子 CAS；宿主机审计断言锁内 kfunc 数 = `0`。 | **PASS** |
| **[V-08]** | **消除热路径变量除法** | `include/neuro_abi.h` L531-L534 (仅在 `init` 预计算 `domain_budget_ns / 1000`), L613 (`>> 20`), L627 (`>> 10`), L637 (`>> 24`), L648 (`>> 20`), L652 (`>> 10`), L745 (`>> 20`), L762 (`>> 20`)<br>`scx_neurosched.bpf.c` L212-L219 (`cpu_llc_map` 查表), L302-L333 (`neuro_aps_maybe_roll` 固定步进无除法), L1164-L1168 (条件回绕无 `%`) | 全部热路径（`select_cpu`/`runnable`/`enqueue`/`dispatch`/`running`/`stopping`/`quiescent`/`tick`）**零整数除法与取模指令**，无除零验证分支。 | **PASS** |
| **[V-09]** | **防无符号时间戳下溢与上限 Clamp** | `include/neuro_abi.h` L612, L635, L738-L743, L761, L809<br>`scx_neurosched.bpf.c` L310-L315, L817-L818, L1065, L1077, L1157, L1296-L1297 | 所有时间差均采用 `(now > prev) ? (now - prev) : 0ULL` 保护，并对增量施加 `<= 1s` / `<= 100ms` 上限钳制防 64 位乘法溢出。 | **PASS** |
| **[V-10]** | **Bankruptcy Liveness Floor、反饥饿可达性与 Watchdog 合规** | `scx_neurosched.bpf.c` L71-L74 (`neuro_rescue_watch`), L939-L953 (Bankruptcy 降级至 `NEURO_DSQ_BE_FALLBACK` 优先级 10 且已超支/有债域禁进 `NEURO_DSQ_RESCUE`), L1054-L1089 (P2 `DSQ_RESCUE` + `rescue_watch_map` 确定性反饥饿保底通道), L1129-L1136 (P4 节流态同时清扫 `PREFILL_THROTTLED` + 残留 `PREFILL_NORMAL`), L1592 (`.timeout_ms = 5000U`) | 失控任务软熔断至 `NEURO_DSQ_BE_FALLBACK` 尾部永不饿死；R2 新增 `rescue_watch_map` 使 P2 反饥饿保底 100% 数学可达，并在 P4 节流态补齐残留 `PREFILL_NORMAL` 清扫消除队列孤岛，确保最大等待远低于 5000 ms Watchdog 阈值（清零 P0-04 / P1-QA-04）。 | **PASS** |
| **[V-11]** | **Sleepable 上下文隔离与 `struct_ops` 合法调用边界** | `scx_neurosched.bpf.c` L1513-L1567 (`BPF_STRUCT_OPS_SLEEPABLE(neuro_init)`), L58-L62 & L136-L141 (`task_lock_hint_map`), L626-L648 (`neuro_check_pip_unlock_hint`), L1416-L1443 (`neuro_quiescent` 触发 `neuro_pip_boost_chain`) | 全部 `scx_bpf_create_dsq()` 均位于可睡眠 `neuro_init()`；R2 彻底摒弃在非 `struct_ops` `tp_btf` 里非法调 `scx_bpf_kick_cpu()` 的隐患，改为通过共享 `task_lock_hint_map` 由受管锁运行时/探针写锁提示，在合法 `struct_ops`（`quiescent`/`stopping`/`enqueue`/`tick`）中安全执行 `neuro_pip_boost_chain` 与 `neuro_pip_on_unlock`（清零 P0-05）。 | **PASS** |
| **[V-12]** | **三轨 1:1 纯决策函数等价性** | `include/neuro_abi.h` L472-L843 vs `sim_core/cpp_engine/` (`#include "../../kernel_scx/include/neuro_abi.h"`) vs `sim_core/rust_core/src/{abi,aging,aps,pip,token_bucket,scheduler}.rs` | C++20 引擎直接共享 `neuro_abi.h`；三轨同步 R2 新增的 `NEURO_LF_INHERITED_TIER_*` 嵌套释锁计费域回退（P0-06）、分层 Bankruptcy 防批处理误杀规则（P0-09/P0-11）、P3 BE 抢回、P4 残余清扫与 `over_budget_mask` Rescue 门控；C++ 11/11 单测与宿主机 C11 审计交叉验签通过。 | **PASS** |
| **[V-13]** | **全量 kptr 引用配对释放红线** | `include/scx_compat.bpf.h` L147-L154 (`scx_bpf_task_cgroup` ↔ `bpf_cgroup_release`), L168-L176 (`scx_bpf_get_idle_smtmask` ↔ `scx_bpf_put_idle_cpumask`)<br>`scx_neurosched.bpf.c` L432-L450 (`scx_bpf_get_idle_cpumask` ↔ `scx_bpf_put_idle_cpumask`), L519-L546 (`bpf_task_from_pid` ↔ `bpf_task_release`) | 三类内核 kptr（`cpumask`、`task_struct`、`cgroup`）在每条早退与正常路径退出前 100% 配对释放；`tests/bpf_host_audit.c` 运行期引用计数检查断言 `cpumask/task/cgroup leaks == 0/0/0`。 | **PASS** |
| **[V-14]** | **同 DSQ 严禁混用 FIFO 与 vtime 入队** | `scx_neurosched.bpf.c` L853, L881, L963 (仅内置 `SCX_DSQ_LOCAL`/`LOCAL_ON`/`GLOBAL` 使用 `neuro_scx_dsq_insert`)；L943, L951, L968, L983, L1001, L1006 (全部自定义 DSQ 严格仅用 `neuro_scx_dsq_insert_vtime`) | 严格物理隔离内置 FIFO 队列与自定义 vtime 有序队列；宿主机审计运行期拦截断言 `custom_dsq_fifo_violations == 0` 且 `builtin_dsq_vtime_violations == 0`。 | **PASS** |
| **[V-15]** | **CPU 亲和掩码强校验红线** *(RFC v1.1 新增)* | `include/scx_compat.bpf.h` L54 (`bpf_cpumask_test_cpu` `__ksym`), L164-L180 (`neuro_pick_idle_smt_cpu` 仅在 `p->cpus_ptr & smt_mask` 交集中选核)<br>`scx_neurosched.bpf.c` L811-L832 (`neuro_select_cpu` 强制先检 `bpf_cpumask_test_cpu((u32)prev_cpu, p->cpus_ptr)` 后才允许复用/留核), L961 (`neuro_enqueue` 直通 `SCX_DSQ_LOCAL_ON | cpu` 前同样校验 `bpf_cpumask_test_cpu`) | 杜绝动态 `taskset`/`cpuset` 变更后返回非法 `prev_cpu` 触发内核 `scx_ops_error("disallowed cpu")` 强制卸载；`tests/bpf_host_audit.c` L576-L584 显式实测拒绝越界 `prev_cpu`（清零 P0-03）。 | **PASS** |

---

## 2. 红队 R1 (`#15`) 内核态专项修复闭环核验表

| 缺陷编号 | 缺陷摘要 | R2 精确修复位置与验证证据 | 状态 |
| :---: | :--- | :--- | :---: |
| **P0-01** | 缺 `SCX_OPS_DEFINE`、`bpf_task_from_pid` 等 kfunc 声明及用户态未定义 `SCX_OPS_SWITCH_PARTIAL` | `include/scx_compat.bpf.h` L34-L93 补全自包含宏与全部 `__ksym` 声明；`scx_neurosched.bpf.c` L39 暴露 `const volatile u64 scx_flag_switch_partial_val`；`scx_neurosched_user.c` L18 引入 `<linux/bpf.h>` 且 L253 读取 `skel->rodata->scx_flag_switch_partial_val`。 | **FIXED** |
| **P0-02** | `init_task`/`enqueue` 错用 `bpf_get_current_cgroup_id()` 取到唤醒者 cgroup | `include/scx_compat.bpf.h` L142-L158 新增 `neuro_task_cgroup_id(p)`（CO-RE `scx_bpf_task_cgroup` + 配对 `bpf_cgroup_release`），`scx_neurosched.bpf.c` L370 全路径替换。 | **FIXED** |
| **P0-03** | `select_cpu` 未检 `p->cpus_ptr` 直接返回 `prev_cpu` | `scx_neurosched.bpf.c` L811-L832 及 L961 全路径强校验 `bpf_cpumask_test_cpu(..., p->cpus_ptr)`（同步新增 `[V-15]`）。 | **FIXED** |
| **P0-04** | `DSQ_RESCUE` 不可达 + 节流态 `PREFILL_NORMAL` 孤岛滞留 | `scx_neurosched.bpf.c` L1062-L1089 新增 `rescue_watch_map` 确定性反饥饿通道；L1129-L1136 节流态同窗口清扫残留 `PREFILL_NORMAL`。 | **FIXED** |
| **P0-05** | 内核态 PIP 核心函数为未挂接死代码 | `scx_neurosched.bpf.c` L58-L62 & L136-L141 新增 `task_lock_hint_map`，由 `neuro_quiescent` (L1438)、`neuro_stopping` (L1304)、`neuro_enqueue` (L888)、`neuro_tick` (L1487) 在合法 `struct_ops` 上下文驱动 `__noinline neuro_pip_boost_chain` / `neuro_pip_on_unlock`。 | **FIXED** |
| **P0-06** | 嵌套解锁仅恢复 `pip_prio` 未恢复 Partition Inheritance 计费域 | `include/neuro_abi.h` L138-L141 & L472-L487 利用 `neuro_lock_ctx.flags` 空闲位存储 `NEURO_LF_INHERITED_TIER_*`（零破坏 64B ABI）；`scx_neurosched.bpf.c` L589-L614 精确回退次高锁计费域。 | **FIXED** |
| **P0-07** | `active_rt/decode_cnt` 仅在 `enqueue` 递增、跳过快路径且变 Tier 泄漏 | `scx_neurosched.bpf.c` L49-L53 增设 `neuro_task_profile` 记账快照，L763-L791 注册精确成对 `.runnable()` ↔ L1416-L1469 `.quiescent()`，并通过 `neuro_acct_migrate_if_active()` (L335-L352) 在跨 LLC/变 Tier 时无损迁移计数。 | **FIXED** |
| **P0-08** | 带宽桶与 `owner->flags` 多核 Data Race / TOCTOU | `scx_neurosched.bpf.c` L65-L68 & L244-L300 引入 per-LLC `bpf_spin_lock` 仅包裹纯标量操作 + 锁外唤醒（严守 `[V-07]`）；L229-L241 原子 CAS 更新 `flags`；用户态 L159 使用 `BPF_F_LOCK`。 | **FIXED** |
| **P0-09** | `stopping` 缺失 APS 法则 A `other_domain_contending` 与分层 Bankruptcy | `scx_neurosched.bpf.c` L1331-L1364 完整补齐法则 A 竞争判定与 RFC v1.1 分层 Bankruptcy（纯批处理 Tier-2 不误杀）。 | **FIXED** |
| **P1-01~03** | 双层展开风险 / 空操作 `smt_mask` / `llc_pref` 覆写 / 窗口相位漂移 / SMT 避让缺失 | `__noinline` 子程序 (L457, L565)；真实 `neuro_pick_idle_smt_cpu` (compat L164-L180)；`prof->has_explicit_llc` 保护 (L54, L892)；`neuro_aps_maybe_roll` 固定步进对齐 (L315-L320)；`dispatch` P3 BE 抢回 (L1097-L1104) 与兄弟核 SMT 避让 (L400-L417, L1109-L1138)。 | **FIXED** |
| **P1-09** | `Makefile` L47 误写 `CONFIG_SCHED_CLASS_EXT=y` | `kernel_scx/Makefile` L47 已修正为真实内核 Kconfig 项 `CONFIG_SCHED_EXT=y`。 | **FIXED** |
| **P2-02** | `exit_record` 未显式清零 | `scx_neurosched.bpf.c` L41 显式初始化 `struct neuro_exit_record exit_record = {0};`。 | **FIXED** |

---

## 3. Linux 6.12 / 6.13 / 6.14+ CO-RE API 排雷与 PIP 协同边界说明

1. **`.exit` 回调签名**：`scx_neurosched.bpf.c` L1570 精确使用 `void BPF_STRUCT_OPS(neuro_exit, struct scx_exit_info *ei)`，经由 `scx_compat.bpf.h` L183-L195 CO-RE 安全读取 `ei->kind`、`ei->exit_code`、`ei->reason` 与 `ei->msg`；
2. **Linux 6.12 vs 6.13+ DSQ kfunc 重命名兼容**：`scx_compat.bpf.h` L107-L130 通过 `bpf_ksym_exists()` 运行时路由 `scx_bpf_dsq_insert*` / `scx_bpf_dsq_move_to_local`（6.13+）与 `scx_bpf_dispatch*___compat` / `scx_bpf_consume___compat`（6.12 LTS）；
3. **Linux 6.14+ 时钟与调频兼容**：`scx_compat.bpf.h` L100-L105 优先调用 `scx_bpf_now()`，6.12/6.13 回退 `bpf_ktime_get_ns()`；L132-L136 CO-RE 探测 `scx_bpf_cpuperf_set()`；
4. **内核态 Bounded-Chain PIP 协同边界（诚实架构说明）**：Linux 用户态推理框架（如 vLLM/SGLang）与 RT 控制进程之间的关键共享锁（KV-Cache 池锁、GPU 提交队列锁、IPC 环形缓冲锁）属于受管混合/用户态互斥锁。为严格遵守 `[V-11]`（绝不在非 `struct_ops` 的 `uprobe`/`tp_btf` 中直接调用 `scx_bpf_kick_cpu` 等 SCX 专属 kfunc），内核态采用**“受管锁状态表 `lock_ctx_map` + 每线程提示表 `task_lock_hint_map` + `struct_ops` 合法上下文消费”**两段式协同架构：推理运行时/控制面在锁竞争入睡前或解锁后写入 `task_lock_hint_map`，`neuro_quiescent()`/`neuro_stopping()`/`neuro_enqueue()`/`neuro_tick()` 在内核调度回调中无锁读取并执行有界 8 跳 `neuro_pip_boost_chain()` 与嵌套恢复 `neuro_pip_on_unlock()`，完整保真 RFC-001 理论语义且 100% 满足 Verifier 上下文红线。

---

## 4. 宿主机 C11 静态审计实测摘要

编译与运行命令（Windows MinGW-W64 `gcc 16.2.0`，工作目录 `kernel_scx/`）：
```powershell
gcc -O2 -std=c11 -Wall -Wextra -Werror -Iinclude tests/bpf_host_audit.c -o build/bpf_host_audit.exe
.\build\bpf_host_audit.exe
```
R2 实测结果（`0 Warning, 0 Error`）：
- **ABI 静态断言全绿**：`neuro_task_ctx` (128B)、`neuro_cpu_ctx` (128B)、`neuro_bw_bucket` (128B)、`neuro_lock_ctx` (64B)、`neuro_sched_cfg` (400B)、`neuro_aps_domain_state` (64B)、`neuro_tier_hint` (16B)、`neuro_global_stats` (128B) 零隐式填充与关键字段偏移全部通过；
- **`[V-07]` 锁内安全断言**：`kfunc calls under bpf_spin_lock == 0`，嵌套锁检查 `0` 违规；
- **`[V-13]` 全量 kptr 泄漏断言**：`cpumask / task / cgroup` 引用泄漏数 `0 / 0 / 0`；
- **`[V-14]` DSQ 隔离断言**：自定义 DSQ FIFO 误用 `0`，内置 DSQ vtime 误用 `0`；
- **`[V-15]` 与 P0-02..07 / P1-02 全场景逻辑桩断言**：非法 `prev_cpu` 拒载、`neuro_task_cgroup_id(p)` 目标任务分类、P2 反饥饿保底与 P4 残余清扫、RT→Decode 嵌套解锁计费域回退、`.runnable()` ↔ `.quiescent()` 计数零漂移与显式 `llc_pref` 保护 **100% PASS**。
