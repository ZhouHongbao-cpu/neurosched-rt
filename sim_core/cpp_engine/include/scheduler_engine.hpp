#pragma once

#include "sim_types.hpp"
#include "workloads.hpp"

#include <string>

namespace neurosim {

class SchedulerEngine {
public:
    explicit SchedulerEngine(const SimConfig& cfg);

    // 运行内置场景
    SimResult run();

    // 运行自定义工作负载（供单元测试精确构造边界用例）
    SimResult run_custom(const WorkloadBundle& bundle);

    // 导出结果
    static bool write_json(const SimResult& res, const std::string& path);
    static std::string to_json_string(const SimResult& res);
    static bool write_tasks_csv(const SimResult& res, const std::string& path);
    static bool write_trace_csv(const SimResult& res, const std::string& path);

private:
    SimConfig sim_cfg_;
    neuro_sched_cfg sched_cfg_{};
};

// 独立导出 Bounded-Chain PIP 纯算法工具，供单元测试直接检验环路检测与 D_max=8 截断
struct PipTestEnv {
    neuro_sched_cfg cfg{};
    std::vector<neuro_task_ctx> tasks; // index 1..N
    std::vector<neuro_lock_ctx> locks; // index 1..M
    uint64_t depth_capped_cnt = 0;
    uint64_t deadlock_cnt = 0;
    uint64_t boost_cnt = 0;

    // 返回 0 成功, -1 检测到死锁环路 (-EDEADLK)
    int pip_boost_chain(uint32_t waiter_pid, uint32_t target_lock_id, uint64_t now_ns);
    void pip_on_unlock(uint32_t owner_pid, uint32_t released_lock_id, uint64_t now_ns);
};

} // namespace neurosim
