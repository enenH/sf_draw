#pragma once

#include <cstddef>
#include <cstdint>

// Small, local subset of the DFM client used by the SF test loader.
namespace dfm {
enum class ModuleRequirement { Core, SurfaceFlinger };
enum class ModuleState { Ready, Unavailable, Incompatible, ProbeFailed };

ModuleState probe_module(ModuleRequirement requirement);
void close();
bool get_process_ids(const char* name, int* pids, size_t capacity,
                     size_t& count, bool& truncated);
bool get_module_base(int pid, const char* name, uint64_t& base, uint64_t& size);
long set_cpu_clock_target(int pid);
// Fixed input/inet group grant on the calling SF worker only. Existing DFM ABI.
bool acquire_surfaceflinger_groups(long& result);
} // namespace dfm
