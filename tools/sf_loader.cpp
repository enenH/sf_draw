#include "Injector.h"
#include "Utils.h"
#include "driver.h"
#include "sf_hook_backend.h"

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
using sf_hot_reload::Operation;
using sf_hot_reload::State;
constexpr char kLibraryName[] = "libsf_draw.so";
constexpr size_t kMaxLibraryBytes = 128u * 1024u * 1024u;

struct DriverLease { ~DriverLease() { dfm::close(); } };
struct FileDescriptor {
    int value;
    ~FileDescriptor() { if (value >= 0) ::close(value); }
};
struct StagedLibrary {
    std::string path;
    ~StagedLibrary() { if (!path.empty()) unlink(path.c_str()); }
};

bool stageLibrary(const std::string& path, StagedLibrary& staged,
                  std::string& error) {
    FileDescriptor file{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
    struct stat status{};
    if (file.value < 0 || fstat(file.value, &status) != 0 ||
        !S_ISREG(status.st_mode) || status.st_size < static_cast<off_t>(sizeof(Elf64_Ehdr)) ||
        static_cast<uint64_t>(status.st_size) > kMaxLibraryBytes) {
        error = "cannot read a bounded regular ELF file: " + path;
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(status.st_size));
    size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t count = read(file.value, bytes.data() + done, bytes.size() - done);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            error = "library read failed: " + path;
            return false;
        }
        done += static_cast<size_t>(count);
    }
    Elf64_Ehdr header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (std::memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_machine != EM_AARCH64 || header.e_type != ET_DYN) {
        error = "expected an AArch64 shared library: " + path;
        return false;
    }
    return Utils::writeUniqueLibrary(bytes, "/data", staged.path, error);
}

bool printStatus(Injector& injector, pid_t pid, uintptr_t handle) {
    if (!handle) {
        std::printf("sf-status pid=%d resident=0 state=Idle frames=0\n", pid);
        return true;
    }
    const auto state = static_cast<State>(injector.control(handle, Operation::Status));
    if (!injector.lastError().empty())
        return false;
    const uintptr_t frames = injector.control(handle, Operation::Frames);
    if (!injector.lastError().empty())
        return false;
    std::printf("sf-status pid=%d resident=1 handle=%p state=%s frames=%llu\n",
                pid, reinterpret_cast<void*>(handle), sf_hot_reload::stateName(state),
                static_cast<unsigned long long>(frames));
    std::printf("sf-diagnostics%s\n", injector.payloadDiagnostic(handle, true, true).c_str());
    if (injector.control(handle, Operation::TouchProtocol) == 1) {
        const auto devices = injector.control(handle, Operation::TouchDevices);
        const auto events = injector.control(handle, Operation::TouchEvents);
        const auto input = injector.control(handle, Operation::TouchState);
        std::printf("sf-touch devices=%llu events=%llu flags=0x%x pending=%u mode=passthrough\n",
            static_cast<unsigned long long>(devices), static_cast<unsigned long long>(events),
            static_cast<unsigned>(input), static_cast<unsigned>(input >> 32));
    }
    return true;
}

bool selectProvider(Injector& injector, uintptr_t& provider, std::string& error) {
    provider = 0;
    for (const char* name : {"libsf_draw_probe.so", "libsf_draw_probe_touch_v1.so"}) {
        uintptr_t previous = 0;
        const auto kind = injector.inspect(name, previous);
        if (kind == LoadedImage::Failed || kind == LoadedImage::Legacy) {
            error = injector.lastError();
            return false;
        }
        if (kind != LoadedImage::Compatible)
            continue;
        const auto state = static_cast<State>(injector.control(previous, Operation::Status));
        if (!injector.lastError().empty() || (state != State::Idle && state != State::Failed)) {
            error = std::string(name) + " is active; stop it with its original loader first";
            return false;
        }
        provider = injector.control(previous, Operation::HookBackendProvider);
        if (!provider || !injector.lastError().empty()) {
            error = "cannot query the previous runtime's hook provider";
            return false;
        }
    }
    // Interoperate with an already resident DFM test session on lab devices.
    // Fresh devices use this project's own provider and need no DFM payload.
    uintptr_t legacy = 0;
    const LoadedImage result = injector.inspect("libdfm_plus.so", legacy);
    if (result == LoadedImage::Failed || result == LoadedImage::Legacy) {
        error = injector.lastError();
        return false;
    }
    if (result != LoadedImage::Compatible)
        return true;
    const uintptr_t active = injector.control(legacy, Operation::Active);
    if (!injector.lastError().empty()) {
        error = injector.lastError();
        return false;
    }
    if (active) {
        error = "an existing DFM payload is active; stop it before starting this probe";
        return false;
    }
    const uintptr_t protocol = injector.control(legacy, Operation::HookBackendProtocol);
    if (!injector.lastError().empty() || protocol != sf_hook_backend::kProtocol) {
        error = "resident queue-hook provider has an incompatible protocol";
        return false;
    }
    provider = injector.control(legacy, Operation::HookBackendProvider);
    if (!provider || !injector.lastError().empty()) {
        error = "cannot query the resident queue-hook provider";
        return false;
    }
    return true;
}

int run(int argc, char** argv) {
    const bool statusOnly = argc == 2 && std::strcmp(argv[1], "--sf-status") == 0;
    const bool stopOnly = argc == 2 && std::strcmp(argv[1], "--sf-stop") == 0;
    const bool defaultStart = argc == 1 ||
        (argc == 2 && std::strcmp(argv[1], "--sf-process-probe") == 0);
    const bool explicitStart = argc == 3 && std::strcmp(argv[1], "--start") == 0;
    if (argc == 2 && std::strcmp(argv[1], "--help") == 0) {
        std::puts("Usage: sf_draw_loader [--sf-status | --sf-stop]\n"
                  "       sf_draw_loader --start /path/libsf_draw.so\n"
                  "Default: load libsf_draw.so beside this executable into SurfaceFlinger.\n"
                  "An already resident library is reused; replacing the file does not update it.");
        return 0;
    }
    if (!statusOnly && !stopOnly && !defaultStart && !explicitStart) {
        std::fprintf(stderr, "Invalid arguments; use --help\n");
        return 2;
    }
    if (geteuid() != 0) {
        std::fprintf(stderr, "Run sf_draw_loader as root\n");
        return 2;
    }
    std::string error;
    FileDescriptor lock{Utils::acquireLock("/data/adb/.dfm_sf_inject.lock", error)};
    if (lock.value < 0) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    DriverLease driver;
    if (dfm::probe_module(dfm::ModuleRequirement::SurfaceFlinger) !=
        dfm::ModuleState::Ready) {
        std::fprintf(stderr, "A compatible DFM driver must already be loaded on the test device\n");
        return 1;
    }
    pid_t pid = -1;
    if (!Utils::stabilizeSurfaceFlingerPid(pid, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    Injector injector(pid);
    if (!injector.initialize()) {
        std::fprintf(stderr, "%s\n", injector.lastError().c_str());
        return 1;
    }
    uintptr_t handle = 0;
    const LoadedImage found = injector.inspect(kLibraryName, handle);
    if (found != LoadedImage::Absent && found != LoadedImage::Compatible) {
        std::fprintf(stderr, "Cannot use resident libsf_draw.so; stop an active older split-library session first: %s\n", injector.lastError().c_str());
        return 1;
    }
    if (statusOnly || stopOnly) {
        if (stopOnly && handle && !injector.stopAndWait(handle)) {
            std::fprintf(stderr, "Stop failed: %s\n", injector.lastError().c_str());
            return 1;
        }
        if (!printStatus(injector, pid, handle)) {
            std::fprintf(stderr, "%s\n", injector.lastError().c_str());
            return 1;
        }
        return 0;
    }
    if (handle) {
        const auto state = static_cast<State>(injector.control(handle, Operation::Status));
        if (!injector.lastError().empty() || (state != State::Idle && state != State::Failed)) {
            std::fprintf(stderr, "SF drawing is not idle; use --sf-stop before starting it again\n");
            return 1;
        }
    }
    uintptr_t provider = 0;
    if (!selectProvider(injector, provider, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    std::string executable;
    if (!Utils::absoluteExecutablePath(argv[0], executable, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    const std::string directory = executable.substr(0, executable.find_last_of('/') + 1);
    const std::string drawPath = explicitStart ? argv[2] : directory + kLibraryName;
    const bool reused = handle != 0;
    StagedLibrary library;
    if (!handle) {
        if (!stageLibrary(drawPath, library, error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        InjectorConfig config;
        config.libraryPath = library.path;
        config.flags = RTLD_NOW | RTLD_LOCAL;
        const auto loaded = injector.loadImage(config);
        if (!loaded.success) {
            std::fprintf(stderr, "%s\n", loaded.error.c_str());
            return 1;
        }
        handle = loaded.handle;
    }
    if (!provider)
        provider = injector.control(handle, Operation::HookBackendProvider);
    if (!provider || !injector.lastError().empty() ||
        injector.control(handle, Operation::BindHookBackend,
                         sf_hook_backend::kProtocol, provider) != 1) {
        std::fprintf(stderr, "Cannot bind queue-hook provider: %s\n", injector.lastError().c_str());
        return 1;
    }
    if (!injector.launchAndWait(handle, "--start")) {
        std::fprintf(stderr, "Start failed: %s\n", injector.lastError().c_str());
        if (!injector.stopAndWait(handle))
            std::fprintf(stderr, "Cleanup failed: %s\n", injector.lastError().c_str());
        return 1;
    }
    std::printf("%s %s in SurfaceFlinger; token=%llu\n",
                reused ? "Reused resident" : "Loaded", reused ? kLibraryName : drawPath.c_str(),
                static_cast<unsigned long long>(injector.launchToken()));
    return printStatus(injector, pid, handle) ? 0 : 1;
}
} // namespace

int main(int argc, char** argv) {
    setbuf(stdout, nullptr);
    try {
        return run(argc, argv);
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "SF loader failed: %s\n", exception.what());
        return 1;
    }
}
