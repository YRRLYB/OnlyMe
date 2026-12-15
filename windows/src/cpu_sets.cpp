#include "onlyme/win/cpu_sets.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <limits>
#include <vector>

namespace onlyme::win {

CpuTopologyInfo query_cpu_topology() {
    CpuTopologyInfo info;
    ULONG needed = 0;
    GetSystemCpuSetInformation(nullptr, 0, &needed, GetCurrentProcess(), 0);
    if (needed == 0) return info;

    std::vector<uint8_t> buf(needed);
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()),
                                    needed,
                                    &needed,
                                    GetCurrentProcess(),
                                    0)) {
        return info;
    }

    uint8_t min_eff = 255;
    uint8_t max_eff = 0;
    struct Entry {
        ULONG id;
        uint8_t eff;
    };
    std::vector<Entry> entries;

    size_t offset = 0;
    while (offset < needed) {
        auto* rec = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + offset);
        if (rec->Size == 0) break;
        if (rec->Type == CpuSetInformation) {
            const uint8_t eff = rec->CpuSet.EfficiencyClass;
            min_eff = std::min(min_eff, eff);
            max_eff = std::max(max_eff, eff);
            entries.push_back(Entry{rec->CpuSet.Id, eff});
        }
        offset += rec->Size;
    }

    info.total_logical = static_cast<uint32_t>(entries.size());
    info.is_hybrid = (max_eff > min_eff);
    for (const auto& e : entries) {
        if (!info.is_hybrid || e.eff > min_eff) {
            info.p_core_set_ids.push_back(e.id);
        } else {
            info.e_core_set_ids.push_back(e.id);
        }
    }
    info.p_core_logical = static_cast<uint32_t>(info.p_core_set_ids.size());
    info.e_core_logical = static_cast<uint32_t>(info.e_core_set_ids.size());
    return info;
}

bool apply_current_thread_affinity(CpuAffinityMode mode, std::string& info_out) {
    if (mode == CpuAffinityMode::SystemDefault) {
        SetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
        info_out = "SystemDefault (Windows scheduler)";
        return true;
    }

    const CpuTopologyInfo topo = query_cpu_topology();
    if (!topo.is_hybrid) {
        SetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
        info_out = "Non-hybrid CPU detected; using SystemDefault";
        return true;
    }

    const auto& ids = (mode == CpuAffinityMode::EfficiencyCore) ? topo.e_core_set_ids : topo.p_core_set_ids;
    if (ids.empty()) {
        info_out = "No matching CPU sets found; kept SystemDefault";
        return false;
    }
    if (!SetThreadSelectedCpuSets(GetCurrentThread(), ids.data(), static_cast<ULONG>(ids.size()))) {
        info_out = "SetThreadSelectedCpuSets failed (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    info_out = (mode != CpuAffinityMode::EfficiencyCore)
                   ? ("Pinned to P-cores (" + std::to_string(ids.size()) + " logical threads)")
                   : ("Pinned to E-cores (" + std::to_string(ids.size()) + " logical threads)");
    return true;
}

}  // namespace onlyme::win
