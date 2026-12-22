#include "Utils.h"
#include "driver.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Utils {
namespace {

constexpr char kSystemLibraryContext[] = "u:object_r:system_lib_file:s0";
constexpr char kSelinuxAttribute[] = "security.selinux";

bool writeAll(int fd, const uint8_t* bytes, size_t size,
              std::string& error) {
    size_t done = 0;
    while (done < size) {
        const ssize_t count = write(fd, bytes + done, size - done);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            error = "write failed: " + errorString(errno);
            return false;
        }
        done += static_cast<size_t>(count);
    }
    return true;
}

} // namespace

pid_t getSurfaceFlingerPid(std::string& error) {
    error.clear();
    // Do not delegate to pidof: it may inspect procfs internally. Resolve the
    // exact task comm through the already-initialized kernel interface.
    int matches[2]{};
    size_t count = 0;
    bool truncated = false;
    if (!dfm::get_process_ids("surfaceflinger", matches, 2, count, truncated) ||
        truncated || count != 1 || matches[0] <= 1) {
        error = "DFM could not resolve a unique SurfaceFlinger PID; check the driver version";
        return -1;
    }
    return matches[0];
}

bool stabilizeSurfaceFlingerPid(pid_t& pid, std::string& error) {
    pid = getSurfaceFlingerPid(error);
    if (pid <= 0)
        return false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        usleep(50000);
        std::string refreshedError;
        const pid_t refreshed = getSurfaceFlingerPid(refreshedError);
        if (refreshed <= 0) {
            error = refreshedError;
            return false;
        }
        if (refreshed == pid)
            return true;
        pid = refreshed;
    }
    error = "SurfaceFlinger restarted repeatedly during PID resolution";
    return false;
}

int acquireLock(const char* path, std::string& error) {
    error.clear();
    if (path == nullptr || path[0] != '/') {
        error = "lock path must be absolute";
        return -1;
    }
    const int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
                        0600);
    if (fd < 0) {
        error = "cannot open injection lock: " + errorString(errno);
        return -1;
    }
    struct stat status{};
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_nlink != 1) {
        error = "injection lock is not a safe regular file";
        close(fd);
        return -1;
    }
    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR)
            continue;
        error = "cannot lock injector: " + errorString(errno);
        close(fd);
        return -1;
    }
    return fd;
}

bool writeUniqueLibrary(const std::vector<uint8_t>& elf,
                        const std::string& directory, std::string& path,
                        std::string& error) {
    path.clear();
    error.clear();
    if (elf.empty() || directory.empty() || directory[0] != '/' ||
        directory.find("..") != std::string::npos) {
        error = "invalid library staging request";
        return false;
    }

    constexpr char hex[] = "0123456789abcdef";
    for (int attempt = 0; attempt < 64; ++attempt) {
        uint8_t random[16];
        arc4random_buf(random, sizeof(random));
        char name[sizeof(random) * 2 + 1];
        for (size_t index = 0; index < sizeof(random); ++index) {
            name[index * 2] = hex[random[index] >> 4u];
            name[index * 2 + 1] = hex[random[index] & 15u];
        }
        name[sizeof(name) - 1] = '\0';
        const std::string candidate =
            format("%s/.dfm_sf_%s.so", directory.c_str(), name);
        const int fd = open(candidate.c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                                O_NOFOLLOW,
                            0700);
        if (fd < 0) {
            if (errno == EEXIST)
                continue;
            error = "cannot create staged library: " + errorString(errno);
            return false;
        }

        bool success = writeAll(fd, elf.data(), elf.size(), error);
        if (success && (fchmod(fd, 0500) != 0 ||
                        fchown(fd, 1000, 1000) != 0)) {
            error = "cannot set staged library ownership: " +
                    errorString(errno);
            success = false;
        }
        if (success &&
            fsetxattr(fd, kSelinuxAttribute, kSystemLibraryContext,
                      sizeof(kSystemLibraryContext), 0) != 0) {
            error = "cannot label staged library: " + errorString(errno);
            success = false;
        }
        if (success && fsync(fd) != 0) {
            error = "cannot fsync staged library: " + errorString(errno);
            success = false;
        }
        if (close(fd) != 0 && success) {
            error = "cannot close staged library: " + errorString(errno);
            success = false;
        }
        if (!success) {
            unlink(candidate.c_str());
            return false;
        }
        path = candidate;
        return true;
    }
    error = "cannot allocate a unique staging path";
    return false;
}

bool absoluteExecutablePath(const char* argv0, std::string& path,
                            std::string& error) {
    path.clear();
    error.clear();
    if (argv0 == nullptr || argv0[0] == '\0') {
        error = "argv[0] is empty";
        return false;
    }
    char resolved[PATH_MAX];
    if (realpath(argv0, resolved) == nullptr) {
        error = "realpath(injector) failed: " + errorString(errno);
        return false;
    }
    path = resolved;
    return !path.empty() && path[0] == '/';
}

std::string format(const char* formatString, ...) {
    char buffer[1024];
    va_list arguments;
    va_start(arguments, formatString);
    vsnprintf(buffer, sizeof(buffer), formatString, arguments);
    va_end(arguments);
    return buffer;
}

std::string errorString(int value) {
    return std::strerror(value);
}

} // namespace Utils
