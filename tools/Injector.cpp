#include "Injector.h"

#include "Utils.h"
#include "driver.h"
#include "sf_hook_backend.h"

#include <dlfcn.h>
#include <android/dlext.h>
#include <elf.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstring>
#include <chrono>
#include <fstream>

#if !defined(RTLD_NOLOAD)
#define RTLD_NOLOAD 0x00004
#endif

namespace {

bool arm64SharedObject(const std::string& path) {
    Elf64_Ehdr header{};
    std::ifstream input(path, std::ios::binary);
    return input.read(reinterpret_cast<char*>(&header), sizeof(header)) &&
           std::memcmp(header.e_ident, ELFMAG, SELFMAG) == 0 &&
           header.e_ident[EI_CLASS] == ELFCLASS64 &&
           header.e_ident[EI_DATA] == ELFDATA2LSB &&
           header.e_type == ET_DYN && header.e_machine == EM_AARCH64;
}

const char* operationName(sf_hot_reload::Operation operation) {
    using sf_hot_reload::Operation;
    switch (operation) {
    case Operation::Protocol: return "Protocol";
    case Operation::Find: return "Find";
    case Operation::Remember: return "Remember";
    case Operation::Active: return "Active";
    case Operation::SetActive: return "SetActive";
    case Operation::Arguments: return "Arguments";
    case Operation::Count: return "Count";
    case Operation::Stop: return "Stop";
    case Operation::Status: return "Status";
    case Operation::Frames: return "Frames";
    case Operation::Address: return "Address";
    case Operation::Identity: return "Identity";
    case Operation::At: return "At";
    case Operation::Diagnostic: return "Diagnostic";
    case Operation::CleanupDiagnostic: return "CleanupDiagnostic";
    case Operation::ReservedComposition: return "ReservedComposition";
    case Operation::QueueHookDiagnostic: return "QueueHookDiagnostic";
    case Operation::HookBackendProtocol: return "HookBackendProtocol";
    case Operation::HookBackendProvider: return "HookBackendProvider";
    case Operation::BindHookBackend: return "BindHookBackend";
    case Operation::TouchProtocol: return "TouchProtocol";
    case Operation::TouchDevices: return "TouchDevices";
    case Operation::TouchEvents: return "TouchEvents";
    case Operation::TouchState: return "TouchState";
    }
    return "Unrecognized";
}

std::string controlContext(uintptr_t handle, sf_hot_reload::Operation operation) {
    return Utils::format("[control.%s] handle=%p", operationName(operation),
                         reinterpret_cast<void*>(handle));
}

bool requiresAcknowledgement(sf_hot_reload::Operation operation) {
    using sf_hot_reload::Operation;
    return operation == Operation::Stop || operation == Operation::SetActive ||
           operation == Operation::Remember || operation == Operation::BindHookBackend;
}

std::string describeState(sf_hot_reload::State state) {
    return std::string(sf_hot_reload::stateName(state)) + "(" +
           std::to_string(static_cast<uintptr_t>(state)) + ")";
}

std::string describeDiagnostic(uint64_t value) {
    using namespace sf_hot_reload;
    const int32_t native = diagnosticNativeCode(value);
    std::string result = Utils::format("stage=%s(%u), error=%u (%s), native=%d",
                         stageName(diagnosticStage(value)),
                         static_cast<unsigned>(diagnosticStage(value)),
                         static_cast<unsigned>(diagnosticFailure(value)),
                         failureDescription(diagnosticFailure(value)),
                         native);
    if (native != 0 && native > -4096 && native < 4096)
        result += std::string(" (") + std::strerror(native < 0 ? -native : native) + ")";
    return result;
}

} // namespace

Injector::Injector(pid_t pid) : pid_(pid) {}

Injector::~Injector() {
    endRemoteCall();
}

bool Injector::initialize() {
    lastError_.clear();
    remote_ = std::make_unique<RemoteProcess>(pid_);
    if (!remote_->prepareReturnTrap()) {
        lastError_ = "cannot prepare target return trap";
        return false;
    }

    dlopen_ = remote_->findRemoteSymbol(
        "dlopen", reinterpret_cast<uintptr_t>(&::dlopen));
    dlclose_ = remote_->findRemoteSymbol(
        "dlclose", reinterpret_cast<uintptr_t>(&::dlclose));
    dlsym_ = remote_->findRemoteSymbol(
        "dlsym", reinterpret_cast<uintptr_t>(&::dlsym));
    dlerror_ = remote_->findRemoteSymbol(
        "dlerror", reinterpret_cast<uintptr_t>(&::dlerror));
    androidDlopenExt_ = remote_->findRemoteSymbol(
        "android_dlopen_ext", reinterpret_cast<uintptr_t>(&::android_dlopen_ext));
    if (dlopen_ == 0 || dlclose_ == 0 || dlsym_ == 0 || dlerror_ == 0 ||
        androidDlopenExt_ == 0) {
        lastError_ = "cannot resolve target dynamic-linker API without /proc";
        return false;
    }
    return true;
}

bool Injector::beginRemoteCall() {
    if (!remote_) {
        lastError_ = "injector is not initialized";
        return false;
    }
    if (!remote_->attach()) {
        lastError_ = "[attach-surfaceflinger] " + remote_->lastError();
        return false;
    }
    return true;
}

bool Injector::failStep(const char* step) {
    lastError_ = std::string("[") + step + "] " +
                 (lastError_.empty() ? "operation failed without a detail" : lastError_);
    return false;
}

std::string Injector::payloadDiagnostic(uintptr_t handle, bool includeCleanup,
                                       bool includeHookHistory) {
    using namespace sf_hot_reload;
    // Diagnostic queries must never erase the error which triggered them.
    const std::string originalError = lastError_;
    const uint64_t value = control(handle, Operation::Diagnostic);
    std::string detail;
    if (!lastError_.empty()) {
        detail = "; payload diagnostic query failed: " + lastError_;
    } else if (!hasDiagnostic(value)) {
        detail = "; detailed diagnostics unavailable (older resident payload); check SF logcat";
    } else {
        detail = "; payload " + describeDiagnostic(value);
        const auto appendHookDetails = [&](HookDiagnosticSlot first, HookDiagnosticSlot end) {
            for (uintptr_t index = static_cast<uintptr_t>(first);
                 index < static_cast<uintptr_t>(end); ++index) {
                const auto slot = static_cast<HookDiagnosticSlot>(index);
                const uint64_t hook = control(handle, Operation::QueueHookDiagnostic, index);
                if (!lastError_.empty()) {
                    detail += "; queue-hook diagnostic query failed: " + lastError_;
                    break;
                }
                // No extension or no attempt in this slot: do not invent a
                // result for older payloads or an unavailable queue ABI.
                if (hasDiagnostic(hook) && diagnosticStage(hook) != Stage::None)
                    detail += std::string(includeHookHistory ? "; queue-hook-last[" : "; queue-hook[") +
                              hookDiagnosticSlotName(slot) +
                              "] " + describeDiagnostic(hook);
            }
        };
        if (includeHookHistory || diagnosticStage(value) == Stage::QueueHook ||
            diagnosticFailure(value) == Failure::QueueHookInstall)
            appendHookDetails(HookDiagnosticSlot::Resolve, HookDiagnosticSlot::RestoreCurrent);
        const uint64_t cleanup = control(handle, Operation::CleanupDiagnostic);
        if (!lastError_.empty())
            detail += "; cleanup diagnostic query failed: " + lastError_;
        else if (hasDiagnostic(cleanup) &&
                 (diagnosticFailure(cleanup) != Failure::None ||
                  (includeCleanup && diagnosticStage(cleanup) != Stage::None)))
            detail += "; cleanup " + describeDiagnostic(cleanup);
        if (lastError_.empty() && hasDiagnostic(cleanup) &&
            (includeHookHistory || diagnosticStage(cleanup) == Stage::RestoreHook ||
             diagnosticFailure(cleanup) == Failure::HookRestore))
            appendHookDetails(HookDiagnosticSlot::RestoreCurrent, HookDiagnosticSlot::Count);
    }
    lastError_ = originalError;
    return detail;
}

void Injector::releaseAllocations() {
    if (!remote_ || !remote_->attached()) {
        allocations_.clear();
        return;
    }
    for (auto iterator = allocations_.rbegin();
         iterator != allocations_.rend(); ++iterator) {
        remote_->release(iterator->first, iterator->second);
    }
    allocations_.clear();
}

void Injector::endRemoteCall() {
    releaseAllocations();
    if (remote_ && remote_->attached())
        remote_->detach();
}

void Injector::clearRemoteDlerror() {
    if (remote_ && remote_->attached() && dlerror_ != 0)
        remote_->call(dlerror_, 0);
}

std::string Injector::remoteDlerror() {
    if (!remote_ || !remote_->attached() || dlerror_ == 0)
        return {};
    const uintptr_t address = remote_->call(dlerror_, 0);
    return address != 0 ? remote_->readString(address) : std::string{};
}

uintptr_t Injector::openRemote(const std::string& path, int flags, bool forceLoad) {
    const uintptr_t remotePath = remote_->allocateString(path);
    if (remotePath == 0)
        return 0;
    allocations_.push_back({remotePath, path.size() + 1});
    if (forceLoad) {
        android_dlextinfo info{};
        info.flags = ANDROID_DLEXT_FORCE_LOAD;
        const uintptr_t remoteInfo = remote_->allocate(sizeof(info), PROT_READ | PROT_WRITE);
        if (!remoteInfo)
            return 0;
        allocations_.push_back({remoteInfo, sizeof(info)});
        if (remote_->writeMemory(remoteInfo, &info, sizeof(info)) != sizeof(info))
            return 0;
        clearRemoteDlerror();
        return remote_->call(androidDlopenExt_, 3, remotePath,
                             static_cast<uintptr_t>(flags), remoteInfo);
    }
    clearRemoteDlerror();
    return remote_->call(dlopen_, 2, remotePath,
                         static_cast<uintptr_t>(flags));
}

void Injector::closeRemote(uintptr_t handle) {
    if (handle != 0)
        remote_->call(dlclose_, 1, handle);
}

uintptr_t Injector::resolveRemote(uintptr_t handle, const char* symbol) {
    const uintptr_t remoteName = remote_->allocateString(symbol);
    if (!remoteName) {
        lastError_ = std::string("[resolve-symbol.allocate] symbol=") + symbol +
                     ": " + remote_->lastError();
        return 0;
    }
    allocations_.push_back({remoteName, std::strlen(symbol) + 1});
    const uintptr_t result = remote_->call(dlsym_, 2, handle, remoteName);
    if (!remote_->callSucceeded()) {
        lastError_ = std::string("[resolve-symbol.call] symbol=") + symbol +
                     ": " + remote_->lastError();
        return 0;
    } else if (!result)
        lastError_ = std::string("[resolve-symbol.missing] symbol=") + symbol;
    return result;
}

uintptr_t Injector::controlEntry(uintptr_t handle) {
    const auto found = controls_.find(handle);
    if (found != controls_.end())
        return found->second;
    const uintptr_t entry = resolveRemote(handle, "dfm_sf_control");
    if (!entry || !remote_->callSucceeded()) {
        if (lastError_.find("[resolve-symbol.missing]") == 0)
            lastError_ += "; resident has no hot-switch protocol; a one-time SurfaceFlinger restart is required (not performed)";
        failStep("protocol.resolve-control");
        return 0;
    }
    const uintptr_t protocol = remote_->call(entry, 3, uintptr_t{0}, uintptr_t{0}, uintptr_t{0});
    if (!remote_->callSucceeded()) {
        lastError_ = "[protocol.query] " + remote_->lastError();
        return 0;
    }
    if (protocol != sf_hot_reload::kProtocol) {
        lastError_ = Utils::format("[protocol.version] expected=0x%llx actual=0x%llx; refusing to replace resident",
                                   static_cast<unsigned long long>(sf_hot_reload::kProtocol),
                                   static_cast<unsigned long long>(protocol));
        return 0;
    }
    controls_[handle] = entry;
    return entry;
}

LoadedImage Injector::inspect(const std::string& name, uintptr_t& handle) {
    lastError_.clear();
    handle = 0;
    if (!beginRemoteCall())
        return LoadedImage::Failed;
    const uintptr_t loaded = openRemote(name, RTLD_NOW | RTLD_NOLOAD);
    const bool opened = remote_->callSucceeded();
    if (!loaded) {
        endRemoteCall();
        if (!opened) {
            lastError_ = "resident lookup remote call failed";
            return LoadedImage::Failed;
        }
        return LoadedImage::Absent;
    }
    LoadedImage kind = LoadedImage::Other;
    if (resolveRemote(loaded, "dfm_sf_launch")) {
        kind = controlEntry(loaded) ? LoadedImage::Compatible : LoadedImage::Legacy;
        handle = loaded;
    } else if (!remote_->callSucceeded() ||
               lastError_.find("[resolve-symbol.missing]") != 0) {
        kind = LoadedImage::Failed;
    } else if (name == "libdfm_plus.so") {
        // Do not call JNI_OnLoad: this would silently relaunch the old code.
        kind = LoadedImage::Legacy;
        lastError_ = "legacy resident libdfm_plus.so cannot be safely stopped; "
                     "a one-time SurfaceFlinger restart is required (not performed)";
    } else {
        // An ordinary system DSO at a legacy lookup path is not an error.
        // Do not leak resolve-symbol.missing into an empty --sf-status result.
        lastError_.clear();
    }
    closeRemote(loaded); // only balance this RTLD_NOLOAD reference
    endRemoteCall();
    return kind;
}

InjectionResult Injector::loadImage(const InjectorConfig& config) {
    InjectionResult result;
    lastError_.clear();
    if (!arm64SharedObject(config.libraryPath)) {
        result.error = "payload is not an AArch64 ET_DYN shared object";
        return result;
    }
    if (!beginRemoteCall()) {
        result.error = lastError_;
        return result;
    }
    const uintptr_t handle = openRemote(config.libraryPath, config.flags, config.forceLoad);
    if (!handle || !remote_->callSucceeded()) {
        result.error = "target load failed: " + remoteDlerror();
    } else if (!controlEntry(handle) || !resolveRemote(handle, "dfm_sf_launch")) {
        result.error = lastError_.empty() ? "payload launch export missing" : lastError_;
        closeRemote(handle); // never launched: no SF callbacks can reference it
    } else {
        result.success = true;
        result.handle = handle;
        // Retain this reference for SF's lifetime. Stop is not safe dlclose.
    }
    endRemoteCall();
    return result;
}

uintptr_t Injector::control(uintptr_t handle, sf_hot_reload::Operation operation,
                            uintptr_t first, uintptr_t second) {
    lastError_.clear();
    if (!beginRemoteCall()) {
        lastError_ = controlContext(handle, operation) + ": " + lastError_;
        return 0;
    }
    const uintptr_t entry = controlEntry(handle);
    uintptr_t result = 0;
    if (entry) {
        result = remote_->call(entry, 3, static_cast<uintptr_t>(operation), first, second);
        if (!remote_->callSucceeded()) {
            lastError_ = "remote call failed: " + remote_->lastError();
            result = 0;
        } else if (requiresAcknowledgement(operation) && result != 1)
            lastError_ = "request rejected: expected=1 actual=" + std::to_string(result);
    }
    if (!lastError_.empty())
        lastError_ = controlContext(handle, operation) + ": " + lastError_;
    endRemoteCall();
    return result;
}

uintptr_t Injector::controlText(uintptr_t handle, sf_hot_reload::Operation operation,
                                uintptr_t first, const std::string& text,
                                bool textIsFirst) {
    lastError_.clear();
    if (!beginRemoteCall()) {
        lastError_ = controlContext(handle, operation) + ": " + lastError_;
        return 0;
    }
    const uintptr_t entry = controlEntry(handle);
    if (!entry) {
        lastError_ = controlContext(handle, operation) + ": " + lastError_;
        endRemoteCall();
        return 0;
    }
    const uintptr_t remoteText = remote_->allocateString(text);
    uintptr_t result = 0;
    if (remoteText) {
        allocations_.push_back({remoteText, text.size() + 1});
        result = remote_->call(entry, 3, static_cast<uintptr_t>(operation),
                               textIsFirst ? remoteText : first,
                               textIsFirst ? uintptr_t{0} : remoteText);
        if (!remote_->callSucceeded()) {
            lastError_ = "remote call failed: " + remote_->lastError();
            result = 0;
        } else if (requiresAcknowledgement(operation) && result != 1)
            lastError_ = "request rejected: expected=1 actual=" + std::to_string(result) +
                         Utils::format(" image=%p text_bytes=%zu",
                                        reinterpret_cast<void*>(first), text.size());
    } else {
        lastError_ = "allocate-text failed: bytes=" + std::to_string(text.size() + 1) +
                     "; " + remote_->lastError();
    }
    if (!lastError_.empty())
        lastError_ = controlContext(handle, operation) + ": " + lastError_;
    endRemoteCall();
    return result;
}

bool Injector::controlString(uintptr_t handle, sf_hot_reload::Operation operation,
                             uintptr_t first, std::string& result) {
    result.clear();
    lastError_.clear();
    if (!beginRemoteCall()) {
        lastError_ = controlContext(handle, operation) + ": " + lastError_;
        return false;
    }
    const uintptr_t entry = controlEntry(handle);
    bool ok = false;
    if (entry) {
        const uintptr_t address = remote_->call(entry, 3, static_cast<uintptr_t>(operation),
                                                first, uintptr_t{0});
        if (remote_->callSucceeded() && address) {
            // Read bytewise through the terminating NUL, not past an allocation
            // boundary. Launch arguments may include credentials: never log.
            for (size_t index = 0; index <= sf_hot_reload::kMaxArguments; ++index) {
                char ch = 0;
                if (remote_->readMemory(address + index, &ch, 1) != 1) {
                    lastError_ = "read-metadata failed at byte=" + std::to_string(index) +
                                 "; " + remote_->lastError();
                    break;
                }
                if (!ch) {
                    ok = true;
                    break;
                }
                result.push_back(ch);
            }
            if (!ok && lastError_.empty())
                lastError_ = "metadata is not NUL-terminated within 8192 bytes";
        } else if (!remote_->callSucceeded()) {
            lastError_ = "metadata remote call failed: " + remote_->lastError();
        } else {
            lastError_ = Utils::format("metadata pointer is null for image=%p",
                                       reinterpret_cast<void*>(first));
        }
    }
    if (!ok) {
        result.clear();
        lastError_ = controlContext(handle, operation) + ": " + lastError_;
    }
    endRemoteCall();
    return ok;
}

bool Injector::launchImage(uintptr_t handle, const std::string& arguments) {
    lastError_.clear();
    if (!beginRemoteCall())
        return false;
    const auto result = callEntry(handle, arguments);
    endRemoteCall();
    if (result == EntryCallResult::Rejected)
        lastError_ += payloadDiagnostic(handle);
    return result == EntryCallResult::Called;
}

bool Injector::waitForState(uintptr_t handle, sf_hot_reload::State wanted, int timeoutMs) {
    using namespace sf_hot_reload;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);
    State state = State::Unknown;
    const char* step = wanted == State::Idle ? "wait-stopped" : "wait-ready";
    do {
        state = static_cast<State>(control(handle, Operation::Status));
        if (!lastError_.empty())
            return failStep(step);
        // Ready is published only after renderer/application initialization,
        // not when the launch token is allocated. Do not require a new frame:
        // a static or sleeping display may legitimately produce no buffers.
        if (state == wanted)
            return true;
        if (state == State::Unsafe || state == State::Unknown ||
            static_cast<uintptr_t>(state) > static_cast<uintptr_t>(State::Unsafe) ||
            (wanted == State::Ready && (state == State::Failed || state == State::Idle))) {
            lastError_ = "expected=" + describeState(wanted) + ", actual=" + describeState(state);
            lastError_ += payloadDiagnostic(handle, wanted == State::Idle);
            return failStep(step);
        }
        // SF's main thread MUST be detached while the worker drains/starts.
        usleep(100000);
    } while (std::chrono::steady_clock::now() < deadline);
    lastError_ = "timeout after " + std::to_string(timeoutMs) + " ms; expected=" +
                 describeState(wanted) + ", last=" + describeState(state);
    lastError_ += payloadDiagnostic(handle, wanted == State::Idle);
    return failStep(step);
}

bool Injector::stopAndWait(uintptr_t handle) {
    if (control(handle, sf_hot_reload::Operation::Stop) != 1)
        return failStep("request-stop");
    return waitForState(handle, sf_hot_reload::State::Idle, 30000);
}

bool Injector::launchAndWait(uintptr_t handle, const std::string& arguments) {
    if (!launchImage(handle, arguments))
        return failStep("launch-entry");
    return waitForState(handle, sf_hot_reload::State::Ready, 45000);
}

bool Injector::bindHookBackend(uintptr_t registry, uintptr_t target) {
    using sf_hot_reload::Operation;
    const uintptr_t protocol = control(target, Operation::HookBackendProtocol);
    if (!lastError_.empty())
        return false;
    if (protocol == 0)
        return true; // Existing payloads retain their original implementation.
    if (protocol != sf_hook_backend::kProtocol) {
        lastError_ = "unsupported queue-hook backend protocol";
        return false;
    }
    const uintptr_t count = control(registry, Operation::Count);
    if (!lastError_.empty())
        return false;
    uintptr_t provider = 0;
    uintptr_t owner = 0;
    for (uintptr_t index = 0; index < count; ++index) {
        const uintptr_t image = control(registry, Operation::At, index);
        if (!image || !lastError_.empty())
            return false;
        const uintptr_t candidateProtocol = control(image, Operation::HookBackendProtocol);
        if (!lastError_.empty())
            return false;
        if (candidateProtocol != protocol)
            continue;
        provider = control(image, Operation::HookBackendProvider);
        if (!lastError_.empty())
            return false;
        if (provider) {
            owner = image;
            break;
        }
    }
    if (!provider) {
        lastError_ = "no pinned queue-hook backend provider in resident registry";
        return false;
    }
    if (control(target, Operation::BindHookBackend, protocol, provider) != 1)
        return false;
    std::printf("[+] sf-hook backend=shadowhook owner=%p provider=%p target=%p\n",
                reinterpret_cast<void*>(owner), reinterpret_cast<void*>(provider),
                reinterpret_cast<void*>(target));
    return true;
}

bool Injector::switchImage(uintptr_t registry, uintptr_t target,
                           const std::string& arguments) {
    using sf_hot_reload::Operation;
    const uintptr_t previous = control(registry, Operation::Active);
    if (!lastError_.empty())
        return failStep("switch.read-active");
    std::string previousArguments;
    if (previous && !controlString(registry, Operation::Arguments, previous, previousArguments))
        return failStep("switch.preserve-arguments");
    const auto targetState = static_cast<sf_hot_reload::State>(control(target, Operation::Status));
    if (!lastError_.empty())
        return failStep("switch.check-target");
    if (targetState == sf_hot_reload::State::Unsafe ||
        (target != previous && targetState != sf_hot_reload::State::Idle &&
         targetState != sf_hot_reload::State::Failed)) {
        lastError_ = "candidate is unsafe or has an untracked worker; state=" +
                     describeState(targetState) + "; resident unchanged";
        lastError_ += payloadDiagnostic(target, true);
        return failStep("switch.check-target");
    }
    if (previous && !stopAndWait(previous))
        return failStep("switch.stop-previous"); // never overlap workers

    if (!bindHookBackend(registry, target)) {
        const std::string bindingError = lastError_;
        if (previous && !launchAndWait(previous, previousArguments)) {
            lastError_ = bindingError + "; [rollback.start-previous] " + lastError_;
        } else {
            lastError_ = bindingError;
        }
        return failStep("switch.bind-hook-backend");
    }

    // Publish ownership before starting, so the next injector can recover if
    // this one is interrupted between launching and readiness confirmation.
    if (controlText(registry, Operation::SetActive, target, arguments) != 1) {
        failStep("switch.publish-target");
    } else {
        if (launchAndWait(target, arguments))
            return true;
        failStep("switch.start-target");
    }

    const std::string startupError = lastError_;
    if (!stopAndWait(target)) {
        lastError_ = startupError + "; [rollback.stop-target] unsafe: " + lastError_;
        return false;
    }
    if (control(registry, Operation::SetActive) != 1) {
        lastError_ = startupError + "; [rollback.clear-active] " + lastError_;
        return false;
    }
    if (!previous) {
        lastError_ = startupError;
        return false;
    }
    if (controlText(registry, Operation::SetActive, previous, previousArguments) != 1) {
        lastError_ = startupError + "; [rollback.publish-previous] " + lastError_;
        return false;
    }
    if (launchAndWait(previous, previousArguments))
        lastError_ = startupError + "; [rollback.restored] previous payload restored without restarting SurfaceFlinger";
    else
        lastError_ = startupError + "; [rollback.start-previous] " + lastError_;
    return false;
}

Injector::EntryCallResult Injector::callEntry(uintptr_t handle,
                                             const std::string& arguments) {
    launchToken_ = 0;
    const uintptr_t entry = resolveRemote(handle, "dfm_sf_launch");
    if (!entry || !remote_->callSucceeded()) {
        failStep("launch.resolve-entry");
        return EntryCallResult::Missing;
    }
    const uintptr_t remoteArguments = remote_->allocateString(arguments);
    if (!remoteArguments) {
        lastError_ = "[launch.allocate-arguments] bytes=" + std::to_string(arguments.size() + 1) +
                     "; " + remote_->lastError();
        return EntryCallResult::Failed;
    }
    allocations_.push_back({remoteArguments, arguments.size() + 1});
    launchToken_ = remote_->call(entry, 1, remoteArguments);
    if (!remote_->callSucceeded()) {
        lastError_ = "[launch.remote-call] " + remote_->lastError();
        launchToken_ = 0;
        return EntryCallResult::Failed;
    }
    if (!launchToken_) {
        lastError_ = "[launch.rejected] dfm_sf_launch returned token=0";
        return EntryCallResult::Rejected;
    }
    return EntryCallResult::Called;
}
