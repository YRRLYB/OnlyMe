#pragma once

#include "onlyme/types.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace onlyme::win {

struct CpuTopologyInfo {
    uint32_t total_logical = 0;
    uint32_t p_core_logical = 0;
    uint32_t e_core_logical = 0;
    bool is_hybrid = false;
    std::vector<unsigned long> p_core_set_ids;
    std::vector<unsigned long> e_core_set_ids;
};

CpuTopologyInfo query_cpu_topology();

// Applies CPU Set affinity to the current thread (Windows 10/11).
// SystemDefault clears thread CPU set restriction.
bool apply_current_thread_affinity(CpuAffinityMode mode, std::string& info_out);

}  // namespace onlyme::win
