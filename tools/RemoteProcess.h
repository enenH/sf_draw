#pragma once

#include <sys/types.h>
#include <sys/user.h>

#include <cstddef>
#include <cstdint>
#include <string>

class RemoteProcess {
public:
    explicit RemoteProcess(pid_t pid);
    ~RemoteProcess();

    RemoteProcess(const RemoteProcess&) = delete;
    RemoteProcess& operator=(const RemoteProcess&) = delete;

    bool attach();
    bool detach();
    bool attached() const { return attached_; }

    ssize_t readMemory(uintptr_t address, void* buffer, size_t size);
    ssize_t writeMemory(uintptr_t address, const void* buffer, size_t size);
    std::string readString(uintptr_t address, size_t maximum = 512);

    uintptr_t call(uintptr_t function, int argumentCount, ...);
    bool callSucceeded() const { return callSucceeded_; }
    const std::string& lastError() const { return lastError_; }
    uintptr_t allocate(size_t size, int protection);
    uintptr_t allocateString(const std::string& value);
    bool release(uintptr_t address, size_t size);

    uintptr_t findRemoteSymbol(const char* name, uintptr_t localAddress);
    bool prepareReturnTrap();

private:
    bool systemFailure(const char* operation);
    bool getRegisters(user_regs_struct& registers);
    bool setRegisters(const user_regs_struct& registers);
    bool continueExecution();
    uintptr_t remoteSyscallAddress();

    pid_t pid_;
    bool attached_ = false;
    bool callSucceeded_ = false;
    uintptr_t returnTrap_ = 0;
    uintptr_t syscall_ = 0;
    std::string lastError_;
};
