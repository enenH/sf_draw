#pragma once

#include "RemoteProcess.h"
#include "Types.h"
#include "sf_hot_reload.h"

#include <memory>
#include <map>
#include <string>
#include <utility>
#include <vector>

struct InjectorConfig {
    std::string libraryPath;
    std::string arguments;
    int flags = 2;
    bool forceLoad = false;
};

enum class LoadedImage { Absent, Other, Compatible, Legacy, Failed };

class Injector {
public:
    explicit Injector(pid_t pid);
    ~Injector();

    bool initialize();
    LoadedImage inspect(const std::string& name, uintptr_t& handle);
    InjectionResult loadImage(const InjectorConfig& config);
    bool launchImage(uintptr_t handle, const std::string& arguments);
    uintptr_t control(uintptr_t handle, sf_hot_reload::Operation operation,
                      uintptr_t first = 0, uintptr_t second = 0);
    uintptr_t controlText(uintptr_t handle, sf_hot_reload::Operation operation,
                          uintptr_t first, const std::string& text,
                          bool textIsFirst = false);
    bool controlString(uintptr_t handle, sf_hot_reload::Operation operation,
                       uintptr_t first, std::string& result);
    bool stopAndWait(uintptr_t handle);
    bool launchAndWait(uintptr_t handle, const std::string& arguments);
    bool switchImage(uintptr_t registry, uintptr_t target, const std::string& arguments);
    // Read-only details; preserves lastError() when enriching another failure.
    // includeHookHistory exposes the cached last hook attempt for --sf-status;
    // it may predate the latest launch if that launch failed before hook setup.
    std::string payloadDiagnostic(uintptr_t handle, bool includeCleanup = false,
                                  bool includeHookHistory = false);
    uint64_t launchToken() const { return launchToken_; }
    const std::string& lastError() const { return lastError_; }

private:
    enum class EntryCallResult {
        Missing,
        Called,
        Rejected,
        Failed,
    };

    bool beginRemoteCall();
    bool failStep(const char* step);
    void endRemoteCall();
    uintptr_t openRemote(const std::string& path, int flags, bool forceLoad = false);
    uintptr_t resolveRemote(uintptr_t handle, const char* symbol);
    uintptr_t controlEntry(uintptr_t handle);
    bool waitForState(uintptr_t handle, sf_hot_reload::State wanted, int timeoutMs);
    bool bindHookBackend(uintptr_t registry, uintptr_t target);
    EntryCallResult callEntry(uintptr_t handle,
                              const std::string& arguments);
    std::string remoteDlerror();
    void clearRemoteDlerror();
    void closeRemote(uintptr_t handle);
    void releaseAllocations();

    pid_t pid_;
    std::unique_ptr<RemoteProcess> remote_;
    std::string lastError_;
    uintptr_t dlopen_ = 0;
    uintptr_t dlclose_ = 0;
    uintptr_t dlsym_ = 0;
    uintptr_t dlerror_ = 0;
    uintptr_t androidDlopenExt_ = 0;
    std::map<uintptr_t, uintptr_t> controls_;
    uint64_t launchToken_ = 0;
    std::vector<std::pair<uintptr_t, size_t>> allocations_;
};
