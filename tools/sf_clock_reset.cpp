#include "driver.h"

#include <cstdio>

int main() {
    if (dfm::probe_module(dfm::ModuleRequirement::Core) !=
        dfm::ModuleState::Ready) {
        std::fprintf(stderr, "DFM core driver is unavailable or incompatible\n");
        return 1;
    }

    const long result = dfm::set_cpu_clock_target(0);
    dfm::close();
    if (result != 0) {
        std::fprintf(stderr, "CPU clock mitigation reset failed: %ld\n", result);
        return 2;
    }

    std::puts("CPU clock mitigation reset to disabled");
    return 0;
}
