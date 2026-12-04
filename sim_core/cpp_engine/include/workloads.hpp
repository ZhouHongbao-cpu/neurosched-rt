#pragma once

#include "sim_types.hpp"

#include <string>
#include <vector>

namespace neurosim {

struct WorkloadBundle {
    uint64_t default_duration_ms = 2000;
    uint32_t nr_locks = 4;
    std::vector<uint8_t> lock_classes; // index 1..nr_locks
    std::vector<SimTaskSpec> tasks;
};

// 根据场景名、核数、LLC 数、种子和仿真时长生成确定性工作负载
WorkloadBundle generate_workload(
    const std::string& scenario,
    uint32_t nr_cpus,
    uint32_t nr_llcs,
    uint64_t seed,
    uint64_t duration_ms_override = 0);

bool is_valid_scenario(const std::string& scenario);
uint64_t default_scenario_duration_ms(const std::string& scenario);

} // namespace neurosim
