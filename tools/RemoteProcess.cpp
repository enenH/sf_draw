#include "RemoteProcess.h"

#include "Types.h"
#include "Utils.h"
#include "driver.h"

#include <dlfcn.h>
#include <elf.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstring>
#include <limits>

namespace {

constexpr size_t kWordSize = sizeof(long);

const char* baseName(const char* path) {
    if (path == nullptr)
        return nullptr;
    const char* slash = std::strrchr(path, '/');
    return slash != nullptr ? slash + 1 : path;
}

bool validMappingResult(uintptr_t value) {
    if (value == 0)
        return false;
    return value < std::numeric_limits<uintptr_t>::max() - 4095u;
}

} // namespace

RemoteProcess::RemoteProcess(pid_t pid) : pid_(pid) {}

RemoteProcess::~RemoteProcess() {
    if (attached_)
        detach();
}

bool RemoteProcess::attach() {
    lastError_.clear();
    if (attached_)
        return true;
    errno = 0;
    if (ptrace(PTRACE_ATTACH, pid_, nullptr, nullptr) == -1) {
        systemFailure("PTRACE_ATTACH");
        LOGE("%s", lastError_.c_str());
        return false;
    }

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid_, &status, __WALL);
    } while (waited < 0 && errno == EINTR);
    if (waited != pid_ || !WIFSTOPPED(status)) {
        if (waited < 0)
            systemFailure("attach.waitpid");
        else
            lastError_ = Utils::format("attach.waitpid: pid=%d returned=%d status=0x%x (not stopped)",
                                       pid_, waited, status);
        LOGE("waitpid after attach failed for %d: %s", pid_,
             std::strerror(errno));
        ptrace(PTRACE_DETACH, pid_, nullptr, nullptr);
        return false;
    }
    attached_ = true;
    return true;
}

bool RemoteProcess::detach() {
    if (!attached_)
        return true;
    errno = 0;
    if (ptrace(PTRACE_DETACH, pid_, nullptr, nullptr) == -1) {
        systemFailure("PTRACE_DETACH");
        LOGE("%s", lastError_.c_str());
        return false;
    }
    attached_ = false;
    return true;
}

bool RemoteProcess::systemFailure(const char* operation) {
    const int error = errno;
    lastError_ = Utils::format("%s: pid=%d errno=%d (%s)", operation, pid_,
                               error, std::strerror(error));
    return false;
}

bool RemoteProcess::getRegisters(user_regs_struct& registers) {
    iovec vector{&registers, sizeof(registers)};
    return ptrace(PTRACE_GETREGSET, pid_, NT_PRSTATUS, &vector) != -1 ||
           systemFailure("PTRACE_GETREGSET");
}

bool RemoteProcess::setRegisters(const user_regs_struct& registers) {
    iovec vector{const_cast<user_regs_struct*>(&registers), sizeof(registers)};
    return ptrace(PTRACE_SETREGSET, pid_, NT_PRSTATUS, &vector) != -1 ||
           systemFailure("PTRACE_SETREGSET");
}

bool RemoteProcess::continueExecution() {
    return ptrace(PTRACE_CONT, pid_, nullptr, nullptr) != -1 ||
           systemFailure("PTRACE_CONT");
}

ssize_t RemoteProcess::readMemory(uintptr_t address, void* buffer,
                                  size_t size) {
    if (buffer == nullptr || size == 0)
        return 0;

    iovec local{buffer, size};
    iovec remote{reinterpret_cast<void*>(address), size};
    const ssize_t direct = process_vm_readv(pid_, &local, 1, &remote, 1, 0);
    if (direct == static_cast<ssize_t>(size))
        return direct;

    if (!attached_)
        return direct;

    size_t done = direct > 0 ? static_cast<size_t>(direct) : 0;
    auto* output = static_cast<uint8_t*>(buffer);
    while (done < size) {
        const uintptr_t current = address + done;
        const uintptr_t aligned = current & ~(kWordSize - 1u);
        errno = 0;
        const long word = ptrace(PTRACE_PEEKDATA, pid_,
                                 reinterpret_cast<void*>(aligned), nullptr);
        if (word == -1 && errno != 0) {
            systemFailure("read.PTRACE_PEEKDATA");
            return done > 0 ? static_cast<ssize_t>(done) : -1;
        }
        const size_t offset = static_cast<size_t>(current - aligned);
        const size_t count = std::min(kWordSize - offset, size - done);
        std::memcpy(output + done,
                    reinterpret_cast<const uint8_t*>(&word) + offset, count);
        done += count;
    }
    return static_cast<ssize_t>(done);
}

ssize_t RemoteProcess::writeMemory(uintptr_t address, const void* buffer,
                                   size_t size) {
    if (buffer == nullptr || size == 0)
        return 0;

    iovec local{const_cast<void*>(buffer), size};
    iovec remote{reinterpret_cast<void*>(address), size};
    const ssize_t direct = process_vm_writev(pid_, &local, 1, &remote, 1, 0);
    if (direct == static_cast<ssize_t>(size))
        return direct;
    if (!attached_)
        return direct;

    size_t done = direct > 0 ? static_cast<size_t>(direct) : 0;
    const auto* input = static_cast<const uint8_t*>(buffer);
    while (done < size) {
        const uintptr_t current = address + done;
        const uintptr_t aligned = current & ~(kWordSize - 1u);
        const size_t offset = static_cast<size_t>(current - aligned);
        const size_t count = std::min(kWordSize - offset, size - done);

        long word = 0;
        if (offset != 0 || count != kWordSize) {
            errno = 0;
            word = ptrace(PTRACE_PEEKDATA, pid_,
                          reinterpret_cast<void*>(aligned), nullptr);
            if (word == -1 && errno != 0) {
                systemFailure("write.PTRACE_PEEKDATA");
                return done > 0 ? static_cast<ssize_t>(done) : -1;
            }
        }
        std::memcpy(reinterpret_cast<uint8_t*>(&word) + offset,
                    input + done, count);
        if (ptrace(PTRACE_POKEDATA, pid_, reinterpret_cast<void*>(aligned),
                   reinterpret_cast<void*>(word)) == -1) {
            systemFailure("write.PTRACE_POKEDATA");
            return done > 0 ? static_cast<ssize_t>(done) : -1;
        }
        done += count;
    }
    return static_cast<ssize_t>(done);
}

std::string RemoteProcess::readString(uintptr_t address, size_t maximum) {
    if (address == 0 || maximum == 0)
        return {};
    std::string value(maximum, '\0');
    const ssize_t count = readMemory(address, value.data(), value.size());
    if (count <= 0)
        return {};
    value.resize(strnlen(value.c_str(), static_cast<size_t>(count)));
    return value;
}

uintptr_t RemoteProcess::call(uintptr_t function, int argumentCount, ...) {
    callSucceeded_ = false;
    lastError_.clear();
    if (!attached_ || function == 0 || returnTrap_ == 0 ||
        argumentCount < 0 || argumentCount > 8) {
        lastError_ = Utils::format("call.precondition: attached=%d function=%p return_trap=%p argc=%d",
                                   attached_, reinterpret_cast<void*>(function),
                                   reinterpret_cast<void*>(returnTrap_), argumentCount);
        return 0;
    }

    user_regs_struct saved{};
    if (!getRegisters(saved)) {
        LOGE("PTRACE_GETREGSET failed: %s", std::strerror(errno));
        return 0;
    }
    user_regs_struct callRegisters = saved;
    va_list arguments;
    va_start(arguments, argumentCount);
    for (int index = 0; index < argumentCount; ++index)
        callRegisters.regs[index] = va_arg(arguments, uintptr_t);
    va_end(arguments);
    callRegisters.regs[30] = returnTrap_;
    callRegisters.pc = function;

    auto restore = [&] {
        const std::string original = lastError_;
        if (!setRegisters(saved)) {
            LOGE("failed restoring target registers: %s", std::strerror(errno));
            lastError_ = original + "; restore-registers failed: " + lastError_;
        }
    };
    if (!setRegisters(callRegisters) || !continueExecution()) {
        restore();
        return 0;
    }

    for (int stopCount = 0; stopCount < 128; ++stopCount) {
        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(pid_, &status, __WALL);
        } while (waited < 0 && errno == EINTR);
        if (waited != pid_ || !WIFSTOPPED(status)) {
            if (waited < 0)
                systemFailure("call.waitpid");
            else
                lastError_ = Utils::format("call.waitpid: pid=%d returned=%d status=0x%x (not stopped)",
                                           pid_, waited, status);
            LOGE("remote call wait failed (status=%x)", status);
            return 0;
        }

        const int signal = WSTOPSIG(status);
        if (signal == SIGSEGV || signal == SIGBUS || signal == SIGILL) {
            user_regs_struct returned{};
            if (!getRegisters(returned)) {
                restore();
                return 0;
            }
            if (returned.pc != returnTrap_) {
                lastError_ = Utils::format("call.target-fault: signal=%d pc=%p expected_return_trap=%p function=%p",
                                           signal, reinterpret_cast<void*>(returned.pc),
                                           reinterpret_cast<void*>(returnTrap_),
                                           reinterpret_cast<void*>(function));
                LOGE("remote function faulted at %p instead of return trap %p",
                     reinterpret_cast<void*>(returned.pc),
                     reinterpret_cast<void*>(returnTrap_));
                restore();
                return 0;
            }
            const uintptr_t result = returned.regs[0];
            callSucceeded_ = setRegisters(saved);
            if (!callSucceeded_)
                lastError_ = "call.restore-registers: " + lastError_;
            return result;
        }

        if (!continueExecution()) {
            restore();
            return 0;
        }
    }

    LOGE("remote call exceeded stop budget");
    lastError_ = "call.stop-budget: exceeded 128 stops before reaching return trap";
    restore();
    return 0;
}

uintptr_t RemoteProcess::findRemoteSymbol(const char* name,
                                          uintptr_t localAddress) {
    Dl_info info{};
    if (name == nullptr || localAddress == 0 ||
        dladdr(reinterpret_cast<void*>(localAddress), &info) == 0 ||
        info.dli_fbase == nullptr || info.dli_fname == nullptr) {
        lastError_ = std::string("resolve.local-dladdr: symbol=") + (name ? name : "<null>");
        LOGE("dladdr failed for local symbol %s", name != nullptr ? name : "?");
        return 0;
    }

    const char* module = baseName(info.dli_fname);
    uint64_t remoteBase = 0;
    uint64_t remoteSize = 0;
    if (module == nullptr || module[0] == '\0' ||
        !dfm::get_module_base(pid_, module, remoteBase, remoteSize)) {
        lastError_ = Utils::format("resolve.target-module: pid=%d symbol=%s module=%s; DFM lookup failed",
                                   pid_, name, module ? module : "<null>");
        LOGE("driver could not resolve target module for %s (%s)", name,
             module != nullptr ? module : "?");
        return 0;
    }

    const uintptr_t localBase = reinterpret_cast<uintptr_t>(info.dli_fbase);
    const uintptr_t offset = localAddress - localBase;
    if (offset >= remoteSize) {
        lastError_ = Utils::format("resolve.symbol-offset: symbol=%s offset=%p module_size=%llu",
                                   name, reinterpret_cast<void*>(offset),
                                   static_cast<unsigned long long>(remoteSize));
        LOGE("symbol offset outside target module: %s offset=%p size=%llu",
             name, reinterpret_cast<void*>(offset),
             static_cast<unsigned long long>(remoteSize));
        return 0;
    }
    return static_cast<uintptr_t>(remoteBase) + offset;
}

bool RemoteProcess::prepareReturnTrap() {
    /* Android never maps the null page. An aligned address inside it is a
     * deterministic return fault and cannot execute ELF-header bytes. */
    returnTrap_ = 4;
    return true;
}

uintptr_t RemoteProcess::remoteSyscallAddress() {
    if (syscall_ == 0) {
        syscall_ = findRemoteSymbol("syscall",
                                    reinterpret_cast<uintptr_t>(&::syscall));
    }
    return syscall_;
}

uintptr_t RemoteProcess::allocate(size_t size, int protection) {
    const uintptr_t function = remoteSyscallAddress();
    if (function == 0)
        return 0;
    const uintptr_t result = call(
        function, 7, static_cast<uintptr_t>(__NR_mmap), uintptr_t{0},
        static_cast<uintptr_t>(size), static_cast<uintptr_t>(protection),
        static_cast<uintptr_t>(MAP_PRIVATE | MAP_ANONYMOUS),
        std::numeric_limits<uintptr_t>::max(), uintptr_t{0});
    if (!callSucceeded_)
        return 0;
    if (!validMappingResult(result)) {
        lastError_ = Utils::format("allocate.mmap: size=%zu returned=%lld", size,
                                   static_cast<long long>(static_cast<intptr_t>(result)));
        return 0;
    }
    return result;
}

uintptr_t RemoteProcess::allocateString(const std::string& value) {
    const size_t size = value.size() + 1;
    const uintptr_t address = allocate(size, PROT_READ | PROT_WRITE);
    if (address == 0)
        return 0;
    if (writeMemory(address, value.c_str(), size) !=
        static_cast<ssize_t>(size)) {
        const std::string error = "allocate-string.write: bytes=" + std::to_string(size) +
                                  "; " + lastError_;
        release(address, size);
        lastError_ = error;
        return 0;
    }
    return address;
}

bool RemoteProcess::release(uintptr_t address, size_t size) {
    const uintptr_t function = remoteSyscallAddress();
    if (function == 0 || address == 0 || size == 0)
        return false;
    const uintptr_t result = call(
        function, 3, static_cast<uintptr_t>(__NR_munmap), address,
        static_cast<uintptr_t>(size));
    return static_cast<intptr_t>(result) == 0;
}
