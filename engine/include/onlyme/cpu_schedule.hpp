#pragma once
#include "onlyme/types.hpp"

namespace onlyme {
// Applied to the calling worker only. No change to the game or system settings.
void apply_worker_cpu_affinity(CpuAffinityMode mode, bool single_thread_per_core);
}
