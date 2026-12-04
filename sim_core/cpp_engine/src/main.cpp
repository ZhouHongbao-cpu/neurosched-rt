#include "scheduler_engine.hpp"
#include "workloads.hpp"

#include <cctype>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <string>

namespace {

constexpr uint64_t kMinDurationMs = 200ULL;
constexpr uint64_t kMaxDurationMs = 600000ULL;

bool parse_u64_strict(const std::string& s, uint64_t& out, int base = 0) {
    if (s.empty()) return false;
    // 拒绝负号或前导/尾随空白与垃圾字符 [P1-QA-03]
    if (s[0] == '-' || s[0] == '+' || std::isspace(static_cast<unsigned char>(s[0]))) {
        return false;
    }
    try {
        size_t pos = 0;
        unsigned long long v = std::stoull(s, &pos, base);
        if (pos != s.size()) return false;
        out = static_cast<uint64_t>(v);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool parse_u32_strict(const std::string& s, uint32_t& out, int base = 0) {
    uint64_t v = 0;
    if (!parse_u64_strict(s, v, base)) return false;
    if (v > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

void print_usage(const char* prog) {
    std::cerr
        << "NeuroSched-RT Cycle-Accurate Multi-Core Scheduling Simulator (C++20)\n"
        << "Usage: " << prog << " [options]\n\n"
        << "Options:\n"
        << "  --scenario <name>       batch | chat_stream | ai_rt_mixed | burst_spike |\n"
        << "                          adversarial_starvation | adversarial_pingpong | stress_10k\n"
        << "                          (default: ai_rt_mixed)\n"
        << "  --policy <name>         fifo | eevdf | static_prio | neurosched_rt (default: neurosched_rt)\n"
        << "  --seed <uint64>         Deterministic PRNG seed (default: 42)\n"
        << "  --cpus <uint32>         Logical CPU count, 1..256 (default: 8)\n"
        << "  --llcs <uint32>         LLC/NUMA domain count, 1..16 (default: 2)\n"
        << "  --flags <hex|dec>       7-bit ablation mask (default: 0x7f)\n"
        << "                          bit0=APS bit1=PIP bit2=BW_TB bit3=ANTI_PP\n"
        << "                          bit4=AGING bit5=SMT bit6=CPUPERF\n"
        << "  --duration-ms <uint64>  Override scenario duration in ms (0=default, or 200..600000)\n"
        << "  --fifo-no-throttle      Disable Linux 950ms/1000ms RT throttling in fifo policy\n"
        << "  --out-json <path>       Write summary JSON to file (default: stdout)\n"
        << "  --out-tasks-csv <path>  Write per-task latency CSV\n"
        << "  --out-trace-csv <path>  Write multi-core scheduling timeline trace CSV\n"
        << "  --trace-window-ms <a:b> Filter trace CSV to [a, b] ms window (a <= b)\n"
        << "  --quiet                 Suppress stderr progress logs\n"
        << "  --help                  Show this help\n";
}

bool parse_policy(const std::string& s, neurosim::PolicyType& out) {
    if (s == "fifo") { out = neurosim::PolicyType::kFifo; return true; }
    if (s == "eevdf") { out = neurosim::PolicyType::kEevdf; return true; }
    if (s == "static_prio") { out = neurosim::PolicyType::kStaticPrio; return true; }
    if (s == "neurosched_rt") { out = neurosim::PolicyType::kNeuroSchedRt; return true; }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    neurosim::SimConfig cfg;
    std::string out_json_path;
    std::string out_tasks_csv_path;
    std::string out_trace_csv_path;
    bool quiet = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_val = [&](const char* opt) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << opt << "\n";
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--scenario") {
            cfg.scenario = need_val("--scenario");
        } else if (arg == "--policy") {
            std::string ps = need_val("--policy");
            if (!parse_policy(ps, cfg.policy)) {
                std::cerr << "Invalid policy: " << ps << "\n";
                return 2;
            }
        } else if (arg == "--seed") {
            std::string raw = need_val("--seed");
            if (!parse_u64_strict(raw, cfg.seed, 0)) {
                std::cerr << "Invalid --seed (expected unsigned integer): " << raw << "\n";
                return 2;
            }
        } else if (arg == "--cpus") {
            std::string raw = need_val("--cpus");
            if (!parse_u32_strict(raw, cfg.nr_cpus, 0)) {
                std::cerr << "Invalid --cpus (expected unsigned integer): " << raw << "\n";
                return 2;
            }
        } else if (arg == "--llcs") {
            std::string raw = need_val("--llcs");
            if (!parse_u32_strict(raw, cfg.nr_llcs, 0)) {
                std::cerr << "Invalid --llcs (expected unsigned integer): " << raw << "\n";
                return 2;
            }
        } else if (arg == "--flags") {
            std::string raw = need_val("--flags");
            if (!parse_u32_strict(raw, cfg.neuro_flags, 0)) {
                std::cerr << "Invalid --flags (expected hex/dec unsigned integer): " << raw << "\n";
                return 2;
            }
        } else if (arg == "--duration-ms") {
            std::string raw = need_val("--duration-ms");
            if (!parse_u64_strict(raw, cfg.duration_ms, 0)) {
                std::cerr << "Invalid --duration-ms (expected unsigned integer): " << raw << "\n";
                return 2;
            }
        } else if (arg == "--fifo-no-throttle") {
            cfg.fifo_rt_throttling = false;
        } else if (arg == "--out-json") {
            out_json_path = need_val("--out-json");
        } else if (arg == "--out-tasks-csv") {
            out_tasks_csv_path = need_val("--out-tasks-csv");
        } else if (arg == "--out-trace-csv") {
            out_trace_csv_path = need_val("--out-trace-csv");
            cfg.record_trace = true;
        } else if (arg == "--trace-window-ms") {
            std::string w = need_val("--trace-window-ms");
            size_t pos = w.find(':');
            if (pos == std::string::npos || w.find(':', pos + 1) != std::string::npos) {
                std::cerr << "Invalid --trace-window-ms format (expected start:end): " << w << "\n";
                return 2;
            }
            uint64_t start_ms = 0;
            uint64_t end_ms = 0;
            if (!parse_u64_strict(w.substr(0, pos), start_ms, 10) ||
                !parse_u64_strict(w.substr(pos + 1), end_ms, 10)) {
                std::cerr << "Invalid --trace-window-ms bounds (expected unsigned integers): " << w << "\n";
                return 2;
            }
            if (start_ms > end_ms) {
                std::cerr << "Invalid --trace-window-ms (start > end): " << w << "\n";
                return 2;
            }
            if (end_ms > std::numeric_limits<uint64_t>::max() / 1000000ULL) {
                std::cerr << "Invalid --trace-window-ms (overflow): " << w << "\n";
                return 2;
            }
            cfg.trace_start_ns = start_ms * 1000000ULL;
            cfg.trace_end_ns = end_ms * 1000000ULL;
        } else if (arg == "--quiet") {
            quiet = true;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (!neurosim::is_valid_scenario(cfg.scenario)) {
        std::cerr << "Invalid scenario: " << cfg.scenario << "\n";
        return 2;
    }
    if (cfg.nr_cpus < 1 || cfg.nr_cpus > NEURO_MAX_CPUS) {
        std::cerr << "--cpus must be in [1, " << NEURO_MAX_CPUS << "]\n";
        return 2;
    }
    if (cfg.nr_llcs < 1 || cfg.nr_llcs > NEURO_MAX_LLC_DOMAINS || cfg.nr_llcs > cfg.nr_cpus) {
        std::cerr << "--llcs must be in [1, min(cpus, " << NEURO_MAX_LLC_DOMAINS << ")]\n";
        return 2;
    }
    if (cfg.duration_ms != 0 && (cfg.duration_ms < kMinDurationMs || cfg.duration_ms > kMaxDurationMs)) {
        std::cerr << "--duration-ms must be 0 (scenario default) or in ["
                  << kMinDurationMs << ", " << kMaxDurationMs << "]\n";
        return 2;
    }

    neurosim::SchedulerEngine engine(cfg);
    auto result = engine.run();

    if (!out_json_path.empty()) {
        if (!neurosim::SchedulerEngine::write_json(result, out_json_path)) {
            std::cerr << "Failed to write JSON: " << out_json_path << "\n";
            return 1;
        }
    } else {
        std::cout << neurosim::SchedulerEngine::to_json_string(result);
    }

    if (!out_tasks_csv_path.empty()) {
        if (!neurosim::SchedulerEngine::write_tasks_csv(result, out_tasks_csv_path)) {
            std::cerr << "Failed to write tasks CSV: " << out_tasks_csv_path << "\n";
            return 1;
        }
    }

    if (!out_trace_csv_path.empty()) {
        if (!neurosim::SchedulerEngine::write_trace_csv(result, out_trace_csv_path)) {
            std::cerr << "Failed to write trace CSV: " << out_trace_csv_path << "\n";
            return 1;
        }
    }

    if (!quiet && !out_json_path.empty()) {
        std::cerr << "[neurosched_sim] scenario=" << result.config.scenario
                  << " policy=" << neurosim::policy_name_str(result.config.policy)
                  << " flags=0x" << std::hex << (result.config.neuro_flags & NEURO_CFG_F_ALL) << std::dec
                  << " tasks=" << result.total_tasks_completed << "/" << result.total_tasks_generated
                  << " rt_p99=" << result.tiers[0].response.p99_ms << "ms"
                  << " dec_p99=" << result.tiers[1].response.p99_ms << "ms"
                  << " max_wait=" << result.max_wait_ms << "ms"
                  << " wall=" << result.wall_time_ms << "ms\n";
    }

    return 0;
}
