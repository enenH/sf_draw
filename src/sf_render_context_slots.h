#ifndef SF_DRAW_SF_RENDER_CONTEXT_SLOTS_H
#define SF_DRAW_SF_RENDER_CONTEXT_SLOTS_H

#include <cstddef>
#include <sys/stat.h>

namespace sf_render_context_slots {

inline constexpr std::size_t kMaxSlots = 16;

inline std::size_t detect() noexcept {
    struct stat info{};
    if (stat("/dev/kgsl-3d0", &info) == 0 && S_ISCHR(info.st_mode))
        return kMaxSlots;

    // The driver can still be visible in sysfs if the device node is restricted.
    if (stat("/sys/class/kgsl/kgsl-3d0", &info) == 0 && S_ISDIR(info.st_mode))
        return kMaxSlots;

    return 1;
}

} // namespace sf_render_context_slots

#endif
