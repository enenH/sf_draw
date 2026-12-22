#include "driver.h"
#include "syscall_inline.h"

#include <cerrno>
#include <cstring>
#include <sys/ioctl.h>
#include <unistd.h>

namespace dfm {
namespace {

// ABI subset extracted from the source repository's user/include/abi.h.
constexpr long kInstallMagic1 = 0x44464D50;
constexpr long kInstallMagic2 = 0x504D4644;
constexpr uint32_t kAbiVersion = 1;
constexpr uint64_t kSfAvcCapability = 1ULL << 3;
constexpr size_t kMaxPids = 64;

struct Capabilities {
    uint32_t version, outVersion;
    uint64_t features, reserved[2];
};
struct ProcessIds {
    char name[256];
    uint32_t count, total;
    int pids[kMaxPids];
};
struct ModuleBase {
    int pid;
    char name[256];
    uint64_t base, size;
};
struct ClockTarget { int32_t pid; };
struct SfGroups {
    uint32_t version, reserved, present, added, count, outReserved[3];
};
static_assert(sizeof(SfGroups) == 32);
static_assert(sizeof(Capabilities) == 32);
static_assert(sizeof(ProcessIds) == 520);
static_assert(sizeof(ModuleBase) == 280);
static_assert(sizeof(ClockTarget) == 4);

constexpr unsigned long kCapabilities = _IOWR('D', 42, Capabilities);
constexpr unsigned long kProcessIds = _IOWR('D', 19, ProcessIds);
constexpr unsigned long kModuleBase = _IOWR('D', 2, ModuleBase);
constexpr unsigned long kClockTarget = _IOW('D', 38, ClockTarget);
constexpr unsigned long kSfGroups = _IOWR('D', 34, SfGroups);
int gFd = -1;

bool installFd(long syscallNumber, int& fd) {
    fd = -1;
    __syscall4(syscallNumber, kInstallMagic1, kInstallMagic2, 0,
               reinterpret_cast<long>(&fd));
    return fd >= 0;
}

bool openDriver(int& fd) {
    constexpr long candidates[] = {18, 38, 42, 163, 164};
    for (long number : candidates)
        if (installFd(number, fd))
            return true;
    for (long number = 244; number <= 259; ++number)
        if (installFd(number, fd))
            return true;
    for (long number = 295; number <= 423; ++number)
        if (installFd(number, fd))
            return true;
    return installFd(__NR_reboot, fd);
}

long request(unsigned long command, void* data) {
    if (gFd < 0)
        return -EBADF;
    return __syscall3(__NR_ioctl, gFd, command, reinterpret_cast<long>(data));
}

bool validName(const char* name) {
    return name && *name && strnlen(name, 256) < 256;
}
} // namespace

ModuleState probe_module(ModuleRequirement requirement) {
    if (gFd < 0 && !openDriver(gFd))
        return ModuleState::Unavailable;
    Capabilities caps{};
    caps.version = kAbiVersion;
    const long result = request(kCapabilities, &caps);
    if (result != 0 || caps.outVersion != kAbiVersion ||
        (requirement == ModuleRequirement::SurfaceFlinger &&
         !(caps.features & kSfAvcCapability))) {
        close();
        return result == 0 || result == -ENOTTY || result == -EINVAL
            ? ModuleState::Incompatible : ModuleState::ProbeFailed;
    }
    return ModuleState::Ready;
}

void close() {
    if (gFd >= 0) {
        ::close(gFd);
        gFd = -1;
    }
}

bool get_process_ids(const char* name, int* pids, size_t capacity,
                     size_t& count, bool& truncated) {
    count = 0;
    truncated = false;
    if (!validName(name) || !pids || capacity == 0)
        return false;
    ProcessIds query{};
    std::strcpy(query.name, name);
    if (request(kProcessIds, &query) != 0 || query.count > kMaxPids ||
        query.total < query.count)
        return false;
    count = query.count < capacity ? query.count : capacity;
    for (size_t i = 0; i < count; ++i)
        pids[i] = query.pids[i];
    truncated = query.total > count;
    return count > 0;
}

bool get_module_base(int pid, const char* name, uint64_t& base, uint64_t& size) {
    base = size = 0;
    if (pid <= 0 || !validName(name))
        return false;
    ModuleBase query{};
    query.pid = pid;
    std::strcpy(query.name, name);
    if (request(kModuleBase, &query) != 0)
        return false;
    base = query.base;
    size = query.size;
    return base != 0;
}

long set_cpu_clock_target(int pid) {
    if (pid < 0)
        return -EINVAL;
    ClockTarget target{pid};
    return request(kClockTarget, &target);
}

bool acquire_surfaceflinger_groups(long& result) {
    SfGroups groups{};
    groups.version = 1;
    result = request(kSfGroups, &groups);
    return result == 0 && (groups.present & 1u) != 0;
}
} // namespace dfm
