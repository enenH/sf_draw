#include "sf_composition.h"

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <dlfcn.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <thread>

namespace sf_composition {
namespace {

constexpr char kDescriptor[] = "android.ui.ISurfaceComposer";
constexpr transaction_code_t kSetComposition = 1008;
constexpr transaction_code_t kGetComposition = 1010;
constexpr auto kReadbackTimeout = std::chrono::milliseconds(500);
constexpr auto kReadbackInterval = std::chrono::milliseconds(10);
// Cached wire value for legacy hot-reload operation 15.
constexpr uint64_t kCompositionTag = 0x5346430100000000ULL;
constexpr uint64_t kCompositionLocal = 1u << 0;
constexpr uint64_t kCompositionOriginalKnown = 1u << 1;
constexpr uint64_t kCompositionOriginalEnabled = 1u << 2;
constexpr uint64_t kCompositionLastEnabled = 1u << 3;
constexpr uint64_t kCompositionRestorePending = 1u << 4;
constexpr uint64_t kCompositionReady = 1u << 5;
constexpr uint64_t kCompositionRestored = 1u << 6;
std::atomic<uint64_t> gInfo{0};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

struct Api {
    // These public C APIs are available from API 29. checkService is a system
    // export (not an app NDK import), so resolve it along with the rest at run
    // time. In particular, do not require API 31's AParcel_create/getDataSize.
    AIBinder* (*checkService)(const char*) = nullptr;
    decltype(&AIBinder_Class_define) defineClass = nullptr;
    decltype(&AIBinder_associateClass) associateClass = nullptr;
    decltype(&AIBinder_isRemote) isRemote = nullptr;
    decltype(&AIBinder_decStrong) decStrong = nullptr;
    decltype(&AIBinder_prepareTransaction) prepare = nullptr;
    decltype(&AIBinder_transact) transact = nullptr;
    decltype(&AParcel_writeInt32) writeInt32 = nullptr;
    decltype(&AParcel_readInt32) readInt32 = nullptr;
    decltype(&AParcel_delete) deleteParcel = nullptr;
    AIBinder_Class* clazz = nullptr;
    Result result;
};

void* onCreate(void* args) { return args; }
void onDestroy(void*) {}
binder_status_t onTransact(AIBinder*, transaction_code_t, const AParcel*, AParcel*) {
    return STATUS_UNKNOWN_TRANSACTION;
}

Api loadApi() noexcept {
    Api api;
    void* library = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        api.result = {"dlopen-libbinder_ndk", -ENOENT};
        return api;
    }
    // Pin the system DSO. Its class cache may retain callbacks into this pinned
    // payload generation; neither library may be dlclosed during hot switching.
#define RESOLVE(member, symbol)                                                  \
    api.member = reinterpret_cast<decltype(api.member)>(dlsym(library, symbol));  \
    if (!api.member) {                                                          \
        api.result = {symbol, -ENOSYS};                                         \
        return api;                                                            \
    }
    RESOLVE(checkService, "AServiceManager_checkService")
    RESOLVE(defineClass, "AIBinder_Class_define")
    RESOLVE(associateClass, "AIBinder_associateClass")
    RESOLVE(isRemote, "AIBinder_isRemote")
    RESOLVE(decStrong, "AIBinder_decStrong")
    RESOLVE(prepare, "AIBinder_prepareTransaction")
    RESOLVE(transact, "AIBinder_transact")
    RESOLVE(writeInt32, "AParcel_writeInt32")
    RESOLVE(readInt32, "AParcel_readInt32")
    RESOLVE(deleteParcel, "AParcel_delete")
#undef RESOLVE
    api.clazz = api.defineClass(kDescriptor, onCreate, onDestroy, onTransact);
    if (!api.clazz)
        api.result = {"define-interface-class", -ENOMEM};
    return api;
}

const Api& binderApi() noexcept {
    // First reached by an owned worker, never by a DSO constructor/remote entry.
    static const Api api = loadApi();
    return api;
}

struct Parcel {
    AParcel* value = nullptr;
    ~Parcel() {
        if (value)
            binderApi().deleteParcel(value);
    }
};

} // namespace

Session::~Session() {
    if (binder_)
        binderApi().decStrong(binder_);
}

Result Session::connect() noexcept {
    if (binder_)
        return {};
    const Api& api = binderApi();
    if (!api.result)
        return api.result;
    // SF is already alive. Do not waitForService or poll indefinitely while
    // an injector is awaiting startup. Service lookup itself is synchronous.
    AIBinder* binder = api.checkService("SurfaceFlinger");
    if (!binder)
        return {"find-SurfaceFlinger", -ENOENT};
    if (!api.associateClass(binder, api.clazz)) {
        api.decStrong(binder);
        return {"interface-descriptor", -EPROTO};
    }
    binder_ = binder;
    local_ = !api.isRemote(binder_);
    return {};
}

Result Session::query(bool& enabled) noexcept {
    if (const auto result = connect(); !result)
        return result;
    const Api& api = binderApi();
    Parcel input, reply;
    if (const int32_t code = api.prepare(binder_, &input.value); code != STATUS_OK)
        return {"query-prepare", code};
    // prepareTransaction writes the matching platform interface-token header.
    // transact consumes input, including on error; this is NOT an AIDL reply
    // with an exception/status header. 1010 returns five raw int32 values.
    if (const int32_t code = api.transact(binder_, kGetComposition, &input.value,
                                         &reply.value, 0); code != STATUS_OK)
        return {"query-transact-1010", code};
    if (!reply.value)
        return {"query-null-reply", -EPROTO};
    int32_t fields[5]{};
    for (int32_t& field : fields) {
        if (const int32_t code = api.readInt32(reply.value, &field); code != STATUS_OK)
            return {"query-read-1010", code};
    }
    // Checked AOSP 11-16 layout: reserved, reserved, flash delay, reserved,
    // disable-HWC. Refuse an unrecognized reply rather than guess a state.
    if (fields[0] != 0 || fields[1] != 0 || fields[3] != 0 ||
        (fields[4] != 0 && fields[4] != 1))
        return {"query-layout-1010", -EPROTO};
    enabled = fields[4] != 0;
    last_ = enabled;
    publish();
    return {};
}

Result Session::write(bool enabled) noexcept {
    const Api& api = binderApi();
    Parcel input, reply;
    if (const int32_t code = api.prepare(binder_, &input.value); code != STATUS_OK)
        return {"set-prepare", code};
    if (const int32_t code = api.writeInt32(input.value, enabled ? 1 : 0);
        code != STATUS_OK)
        return {"set-write-int32", code};
    // An enable may take effect on a later frame even if its transaction or
    // readback fails. Cleanup must cancel it, including when the live flag is
    // still at the original value. Preparation failures cannot mutate SF.
    if (enabled)
        enableUnverified_ = true;
    if (const int32_t code = api.transact(binder_, kSetComposition, &input.value,
                                         &reply.value, 0); code != STATUS_OK)
        return {"set-transact-1008", code};
    return {};
}

Result Session::waitForReadback(bool expected, bool& enabled) noexcept {
    const auto deadline = std::chrono::steady_clock::now() + kReadbackTimeout;
    for (;;) {
        if (const auto result = query(enabled); !result)
            return result;
        if (enabled == expected)
            return {};
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return {}; // Caller distinguishes a mismatch from a Binder error.
        // Some OEM 1008 handlers clear the live flag before the next frame
        // copies their saved setting back. Yield the worker so SF can compose;
        // do not repeat the write or patch code during this transition.
        const auto next = now + kReadbackInterval;
        std::this_thread::sleep_until(next < deadline ? next : deadline);
    }
}

Result Session::begin() noexcept {
    if (originalKnown_)
        return {"begin-already-used", -EALREADY};
    gInfo.store(0, std::memory_order_release);
    if (const auto result = connect(); !result)
        return result;
    if (!local_)
        return {"SurfaceFlinger-is-remote", -EXDEV};
    if (const auto result = query(original_); !result)
        return result;
    originalKnown_ = true;
    // Claim restoration BEFORE any attempted write. Even a failed transaction
    // may have reached the callee. The owner restores on startup failure too.
    restorePending_ = !original_;
    publish();
    if (const auto result = refresh(); !result)
        return result;
    return {};
}

Result Session::refresh() noexcept {
    if (!originalKnown_ || restored_)
        return {"refresh-without-session", -EINVAL};
    ready_ = false;
    publish();
    if (const auto result = write(true); !result)
        return result;
    bool enabled = false;
    if (const auto result = waitForReadback(true, enabled); !result)
        return result;
    // Healthy legacy implementations never inspect symbols or modify code.
    // Permission/transport/query errors are never patched around.
    if (!enabled && !patchAttempted_) {
        patchAttempted_ = true;
        if (const auto result = patch_.install(); !result)
            return result;
        if (patch_.active()) {
            if (const auto result = write(true); !result)
                return result;
            if (const auto result = waitForReadback(true, enabled); !result)
                return result;
        }
    }
    if (!enabled)
        return {"enable-readback-mismatch", -EIO};
    enableUnverified_ = false;
    ready_ = true;
    publish();
    return {};
}

Result Session::requestFrame() noexcept {
    if (!ready_ || !local_ || restored_)
        return {"repaint-without-session", -EINVAL};
    const auto& api = binderApi();
    Parcel input, reply;
    if (const int32_t code = api.prepare(binder_, &input.value); code != STATUS_OK)
        return {"repaint-prepare", code};
    // AOSP legacy debug transaction 1004: schedule composition. It carries
    // only the interface token and runs asynchronously on SF's scheduler.
    if (const int32_t code = api.transact(binder_, 1004, &input.value,
                                         &reply.value, 0); code != STATUS_OK)
        return {"repaint-transact-1004", code};
    return {};
}

Result Session::restore() noexcept {
    if (!originalKnown_ || restored_)
        return {};
    ready_ = false;
    publish();
    if (restorePending_ || (original_ && enableUnverified_)) {
        bool enabled = false;
        if (const auto result = query(enabled); !result)
            return result;
        // A verified session may already have been disabled by another owner.
        // An unverified enable, however, can still be pending in the OEM's
        // saved state: cancel it even when the live flag already matches.
        // Successful sessions never re-enable an externally disabled flag.
        if (enabled != original_ || enableUnverified_) {
            if (const auto result = write(original_); !result)
                return result;
            if (const auto result = waitForReadback(original_, enabled); !result)
                return result;
        }
        if (enabled != original_)
            return {"restore-readback-mismatch", -EIO};
    }
    // Keep the workaround until mode restoration has been verified. Failed
    // code restoration is unsafe, just like a failed hook teardown.
    if (const auto result = patch_.restore(); !result)
        return result;
    enableUnverified_ = false;
    restorePending_ = false;
    restored_ = true;
    publish();
    return {};
}

void Session::publish() const noexcept {
    const uint64_t flags = (local_ ? kCompositionLocal : 0) |
            (originalKnown_ ? kCompositionOriginalKnown : 0) |
            (original_ ? kCompositionOriginalEnabled : 0) |
            (last_ ? kCompositionLastEnabled : 0) |
            (restorePending_ ? kCompositionRestorePending : 0) |
            (ready_ ? kCompositionReady : 0) |
            (restored_ ? kCompositionRestored : 0);
    gInfo.store(kCompositionTag | flags, std::memory_order_release);
}

uint64_t info() noexcept { return gInfo.load(std::memory_order_acquire); }

} // namespace sf_composition
