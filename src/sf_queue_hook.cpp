#include "sf_queue_hook.h"
#include "sf_fence_sync.h"
#include "sf_hot_reload.h"
#include "sf_hook_backend.h"

#include "log.h"

#include <android/native_window.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

struct ANativeWindowBuffer;

namespace sf_queue_hook {
namespace {

using QueueBuffer = int (*)(ANativeWindow*, ANativeWindowBuffer*, int);
using QueueBufferDeprecated = int (*)(ANativeWindow*, ANativeWindowBuffer*);

struct NativeBaseAbi {
    int magic;
    int version;
    void* reserved[4];
    void (*incRef)(NativeBaseAbi*);
    void (*decRef)(NativeBaseAbi*);
};

struct NativeWindowBufferAbi {
    NativeBaseAbi common;
    int width;
    int height;
    int stride;
    int format;
    int usageDeprecated;
    uintptr_t layerCount;
    void* reserved[1];
    const void* handle;
    uint64_t usage;
    void* reservedProc[7];
};

/* Binary-stable prefix of the private framework ANativeWindow ABI.  The NDK
 * type is opaque, but query() has stayed at this offset since the original
 * synchronized-buffer extension. */
struct NativeWindowQueryAbi {
    NativeBaseAbi common;
    uint32_t flags;
    int minSwapInterval;
    int maxSwapInterval;
    float xdpi;
    float ydpi;
    intptr_t oem[4];
    void* setSwapInterval;
    void* dequeueBufferDeprecated;
    void* lockBufferDeprecated;
    void* queueBufferDeprecated;
    int (*query)(const ANativeWindow* window, int what, int* value);
};

static_assert(offsetof(NativeWindowBufferAbi, width) == 56);
static_assert(offsetof(NativeWindowBufferAbi, layerCount) == 80);
static_assert(offsetof(NativeWindowBufferAbi, usage) == 104);
static_assert(offsetof(NativeWindowQueryAbi, query) == 144);

constexpr size_t kGraphicBufferNativeOffset = 16;
constexpr int kNativeWindowTransformHintQuery = 8;
constexpr int kNativeWindowMagic =
    ('_' << 24) | ('w' << 16) | ('n' << 8) | 'd';
struct InlineHook {
    uintptr_t target = 0;
    uint32_t displaced = 0;
    uint32_t branch = 0;
    uintptr_t backendToken = 0;
    void* original = nullptr;
    bool active = false;
    bool uncertain = false;
    int uncertaintyCode = 0;
};

struct ModuleLocation {
    uintptr_t base = 0;
    std::string path;
};

std::atomic<BufferCallback> gCallback{nullptr};
std::atomic<bool> gInstalled{false};
std::atomic<uint32_t> gActiveCallbacks{0};
std::atomic<uint64_t> gFrameNumber{0};
std::atomic<int> gLastTransformHint{-2};
std::atomic<void*> gOriginalQueueBuffer{nullptr};
std::atomic<void*> gOriginalDeprecated{nullptr};
InlineHook gQueueHook;
InlineHook gDeprecatedHook;
std::mutex gInstallMutex;
std::atomic<int> gExpectedWidth{0};
std::atomic<int> gExpectedHeight{0};
thread_local bool gInsideCallback = false;

using sf_hot_reload::Failure;
using sf_hot_reload::HookDiagnosticSlot;
using sf_hot_reload::Stage;
std::atomic<uint64_t> gDiagnostics[static_cast<size_t>(HookDiagnosticSlot::Count)]{};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

void beginDiagnostic(HookDiagnosticSlot slot) noexcept {
    const auto stage = slot >= HookDiagnosticSlot::RestoreCurrent
                           ? Stage::RestoreHook : Stage::QueueHook;
    gDiagnostics[static_cast<size_t>(slot)].store(
        sf_hot_reload::packDiagnostic(stage), std::memory_order_release);
}

bool fail(HookDiagnosticSlot slot, Failure failure, int nativeCode = 0,
          uintptr_t address = 0, uint32_t instruction = 0) noexcept {
    auto& diagnostic = gDiagnostics[static_cast<size_t>(slot)];
    auto previous = diagnostic.load(std::memory_order_relaxed);
    while (sf_hot_reload::diagnosticFailure(previous) == Failure::None) {
        const auto stage = slot >= HookDiagnosticSlot::RestoreCurrent
                               ? Stage::RestoreHook : Stage::QueueHook;
        if (diagnostic.compare_exchange_weak(previous,
                sf_hot_reload::packDiagnostic(stage, failure, nativeCode),
                std::memory_order_release, std::memory_order_relaxed))
            break;
    }
    // LOGE is compiled out in Release. Installation failures must still be
    // available in logcat, as well as through the injector's numeric ABI.
    __android_log_print(ANDROID_LOG_ERROR, "dfm_sf_hook",
        "slot=%s(%u) error=%u (%s) native=%d address=%p instruction=%08x",
        sf_hot_reload::hookDiagnosticSlotName(slot), static_cast<unsigned>(slot),
        static_cast<unsigned>(failure),
        sf_hot_reload::failureDescription(failure), nativeCode,
        reinterpret_cast<void*>(address), instruction);
    return false;
}

struct FileError {
    Failure failure = Failure::None;
    int nativeCode = 0;
};

bool fileFailure(const char* path, FileError& error, Failure failure,
                 int nativeCode = 0) {
    error = {failure, nativeCode};
    __android_log_print(ANDROID_LOG_ERROR, "dfm_sf_hook",
        "libgui path=%s error=%u (%s) native=%d", path,
        static_cast<unsigned>(failure), sf_hot_reload::failureDescription(failure),
        nativeCode);
    return false;
}

extern "C" int sf_queue_buffer_entry(ANativeWindow*, ANativeWindowBuffer*, int);
extern "C" int sf_queue_buffer_deprecated_entry(ANativeWindow*,
                                                  ANativeWindowBuffer*);

bool rangeFits(size_t total, uint64_t offset, uint64_t size) {
    return offset <= total && size <= total - offset;
}

bool readFile(const char* path, std::vector<uint8_t>& bytes, FileError& error) {
    bytes.clear();
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return fileFailure(path, error, Failure::HookFileOpen, errno);
    struct stat status{};
    if (fstat(fd, &status) != 0) {
        const int native = errno;
        close(fd);
        return fileFailure(path, error, Failure::HookFileStat, native);
    }
    if (!S_ISREG(status.st_mode)) {
        close(fd);
        return fileFailure(path, error, Failure::HookFileType);
    }
    if (status.st_size < static_cast<off_t>(sizeof(Elf64_Ehdr)) ||
        status.st_size > 128 * 1024 * 1024) {
        close(fd);
        return fileFailure(path, error, Failure::HookFileSize);
    }
    bytes.resize(static_cast<size_t>(status.st_size));
    size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t count = pread(fd, bytes.data() + done,
                                    bytes.size() - done,
                                    static_cast<off_t>(done));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            const int native = count < 0 ? errno : 0;
            close(fd);
            bytes.clear();
            return fileFailure(path, error, count < 0 ? Failure::HookFileRead
                                                      : Failure::HookFileTruncated,
                               native);
        }
        done += static_cast<size_t>(count);
    }
    close(fd);
    return true;
}

int moduleCallback(dl_phdr_info* info, size_t, void* opaque) {
    if (!info || !opaque || !info->dlpi_name)
        return 0;
    const char* slash = std::strrchr(info->dlpi_name, '/');
    const char* name = slash ? slash + 1 : info->dlpi_name;
    if (std::strcmp(name, "libgui.so") != 0)
        return 0;
    auto& result = *static_cast<ModuleLocation*>(opaque);
    result.base = static_cast<uintptr_t>(info->dlpi_addr);
    result.path = info->dlpi_name;
    return 1;
}

bool loadedLibgui(ModuleLocation& location) {
    dl_iterate_phdr(moduleCallback, &location);
    if (location.base == 0)
        return false;
    if (location.path.empty() || location.path[0] != '/')
        location.path = "/system/lib64/libgui.so";
    return true;
}

bool symbolName(const std::vector<uint8_t>& image, const Elf64_Shdr& strings,
                uint32_t offset, const char*& name) {
    if (!rangeFits(image.size(), strings.sh_offset, strings.sh_size) ||
        offset >= strings.sh_size)
        return false;
    const char* begin = reinterpret_cast<const char*>(
        image.data() + strings.sh_offset + offset);
    const size_t available = static_cast<size_t>(strings.sh_size - offset);
    if (std::memchr(begin, '\0', available) == nullptr)
        return false;
    name = begin;
    return true;
}

void scanSymbolTable(const std::vector<uint8_t>& image,
                     const Elf64_Ehdr& header, const Elf64_Shdr& table,
                     uintptr_t& current, uintptr_t& deprecated) {
    if ((table.sh_type != SHT_SYMTAB && table.sh_type != SHT_DYNSYM) ||
        table.sh_entsize != sizeof(Elf64_Sym) ||
        table.sh_size % sizeof(Elf64_Sym) != 0 ||
        table.sh_link >= header.e_shnum ||
        !rangeFits(image.size(), table.sh_offset, table.sh_size))
        return;
    const auto* sections = reinterpret_cast<const Elf64_Shdr*>(
        image.data() + header.e_shoff);
    const Elf64_Shdr& strings = sections[table.sh_link];
    const size_t count = static_cast<size_t>(table.sh_size / sizeof(Elf64_Sym));
    const auto* symbols = reinterpret_cast<const Elf64_Sym*>(
        image.data() + table.sh_offset);
    for (size_t index = 0; index < count; ++index) {
        const Elf64_Sym& symbol = symbols[index];
        if (symbol.st_value == 0 || ELF64_ST_TYPE(symbol.st_info) != STT_FUNC)
            continue;
        const char* name = nullptr;
        if (!symbolName(image, strings, symbol.st_name, name) ||
            std::strstr(name, "hook_queueBuffer") == nullptr)
            continue;
        if (std::strstr(name, "DEPRECATED") != nullptr) {
            if (deprecated == 0)
                deprecated = static_cast<uintptr_t>(symbol.st_value);
        } else if (current == 0) {
            current = static_cast<uintptr_t>(symbol.st_value);
        }
    }
}

bool resolveQueueSymbols(uintptr_t& current, uintptr_t& deprecated) {
    constexpr auto slot = HookDiagnosticSlot::Resolve;
    beginDiagnostic(slot);
    ModuleLocation module;
    if (!loadedLibgui(module)) {
        return fail(slot, Failure::HookLibguiNotLoaded);
    }

    void* handle = dlopen("libgui.so", RTLD_NOW | RTLD_NOLOAD);
    if (handle) {
        constexpr const char* kCurrentNames[] = {
            "_ZN7android7Surface16hook_queueBufferEP13ANativeWindowP19ANativeWindowBufferi",
        };
        constexpr const char* kDeprecatedNames[] = {
            "_ZN7android7Surface27hook_queueBuffer_DEPRECATEDEP13ANativeWindowP19ANativeWindowBuffer",
        };
        for (const char* name : kCurrentNames) {
            if (void* address = dlsym(handle, name)) {
                current = reinterpret_cast<uintptr_t>(address);
                break;
            }
        }
        for (const char* name : kDeprecatedNames) {
            if (void* address = dlsym(handle, name)) {
                deprecated = reinterpret_cast<uintptr_t>(address);
                break;
            }
        }
        dlclose(handle);
    }

    if (current != 0 && deprecated != 0)
        return true;
    std::vector<uint8_t> image;
    FileError fileError;
    if (!readFile(module.path.c_str(), image, fileError)) {
        if (module.path == "/system/lib64/libgui.so" ||
            !readFile("/system/lib64/libgui.so", image, fileError)) {
            fail(slot, fileError.failure, fileError.nativeCode);
            return current != 0 || deprecated != 0;
        }
    }
    Elf64_Ehdr header{};
    // A failed/default-path read must never reach memcpy with an empty image.
    if (image.size() < sizeof(header)) {
        fail(slot, Failure::HookFileTruncated);
        return current != 0 || deprecated != 0;
    }
    std::memcpy(&header, image.data(), sizeof(header));
    if (std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_type != ET_DYN || header.e_machine != EM_AARCH64) {
        fail(slot, Failure::HookElfHeader);
        return current != 0 || deprecated != 0;
    }
    if (header.e_shoff % alignof(Elf64_Shdr) != 0 ||
        header.e_shentsize != sizeof(Elf64_Shdr) || header.e_shnum == 0 ||
        !rangeFits(image.size(), header.e_shoff,
                   static_cast<uint64_t>(header.e_shnum) * sizeof(Elf64_Shdr))) {
        fail(slot, Failure::HookElfSections);
        return current != 0 || deprecated != 0;
    }
    const auto* sections = reinterpret_cast<const Elf64_Shdr*>(
        image.data() + header.e_shoff);
    uintptr_t currentOffset = 0;
    uintptr_t deprecatedOffset = 0;
    for (uint16_t index = 0; index < header.e_shnum; ++index)
        scanSymbolTable(image, header, sections[index], currentOffset,
                        deprecatedOffset);
    if (current == 0 && currentOffset != 0)
        current = module.base + currentOffset;
    if (deprecated == 0 && deprecatedOffset != 0)
        deprecated = module.base + deprecatedOffset;
    if (current == 0 && deprecated == 0)
        return fail(slot, Failure::HookSymbolMissing);
    return current != 0 || deprecated != 0;
}

bool writeTargetInstruction(uintptr_t address, uint32_t instruction,
                            HookDiagnosticSlot slot) {
    errno = 0;
    const long pageSizeValue = sysconf(_SC_PAGESIZE);
    if (pageSizeValue <= 0)
        return fail(slot, Failure::HookPageSize, errno, address);
    const size_t pageSize = static_cast<size_t>(pageSizeValue);
    const uintptr_t page = address & ~(static_cast<uintptr_t>(pageSize) - 1u);
    if (mprotect(reinterpret_cast<void*>(page), pageSize,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return fail(slot, Failure::HookTargetWritable, errno, address);
    }
    __atomic_store_n(reinterpret_cast<uint32_t*>(address), instruction,
                     __ATOMIC_RELEASE);
    __builtin___clear_cache(reinterpret_cast<char*>(address),
                            reinterpret_cast<char*>(address + 4));
    if (mprotect(reinterpret_cast<void*>(page), pageSize,
                 PROT_READ | PROT_EXEC) != 0)
        return fail(slot, Failure::HookTargetRestoreProtection, errno, address);
    const uint32_t observed = *reinterpret_cast<volatile uint32_t*>(address);
    if (observed != instruction)
        return fail(slot, Failure::HookTargetVerify, 0, address, observed);
    return true;
}

bool installInlineHook(uintptr_t target, uintptr_t replacement,
                       InlineHook& hook, std::atomic<void*>& publishedOriginal,
                       HookDiagnosticSlot slot) {
    beginDiagnostic(slot);
    if (target == 0 || replacement == 0 || (target & 3u) != 0 ||
        (replacement & 3u) != 0)
        return fail(slot, Failure::HookInvalidAddress, 0, target);
    if (hook.backendToken) {
        if (hook.target != target ||
            *reinterpret_cast<const volatile uint32_t*>(target) != hook.displaced)
            return fail(slot, Failure::HookTargetChanged, 0, target);
        hook.active = true;
        const bool ok = writeTargetInstruction(target, hook.branch, slot);
        if (!ok)
            hook.active = *reinterpret_cast<const volatile uint32_t*>(target) != hook.displaced;
        return ok;
    }
    sf_hook_backend::Plan plan{};
    if (!sf_hook_backend::prepare(target, replacement, plan)) {
        if (plan.error == -ENOTRECOVERABLE || plan.error == -ESTALE) {
            hook.target = target;
            hook.displaced = plan.originalInstruction;
            hook.active = true;
            hook.uncertain = true;
            hook.uncertaintyCode = plan.nativeCode;
        }
        __android_log_print(ANDROID_LOG_ERROR, "dfm_sf_hook",
            "backend=shadowhook-2.0.1 slot=%s prepare_error=%d native=%d target=%p",
            sf_hot_reload::hookDiagnosticSlotName(slot), plan.error,
            plan.nativeCode, reinterpret_cast<void*>(target));
        return fail(slot, Failure::HookBackendPrepare, plan.nativeCode, target);
    }
    if (*reinterpret_cast<const volatile uint32_t*>(target) != plan.originalInstruction) {
        hook.target = target;
        hook.displaced = plan.originalInstruction;
        hook.active = true;
        hook.uncertain = true;
        hook.uncertaintyCode = ESTALE;
        return fail(slot, Failure::HookTargetChanged, 0, target);
    }
    hook.target = target;
    hook.branch = plan.branchInstruction;
    hook.displaced = plan.originalInstruction;
    hook.backendToken = plan.token;
    hook.original = reinterpret_cast<void*>(plan.original);
    /* Publish the callable trampoline before any other thread can observe the
     * branch at target. The release store also orders the gateway writes ahead
     * of the target patch for hook callers loading it with acquire semantics. */
    publishedOriginal.store(hook.original, std::memory_order_release);
    hook.active = true;
    if (!writeTargetInstruction(target, hook.branch, slot)) {
        // The branch may already have been observed even when RX restoration
        // failed. Never reclaim a published gateway or its original pointer.
        // Only the original instruction proves that nothing remains installed.
        // A third value is unknown state and must reach cleanup/Unsafe handling.
        hook.active = *reinterpret_cast<const volatile uint32_t*>(target) != hook.displaced;
        return false;
    }
    __android_log_print(ANDROID_LOG_INFO, "dfm_sf_hook",
        "backend=shadowhook-2.0.1 slot=%s installed target=%p original=%p island=%p type=%u",
        sf_hot_reload::hookDiagnosticSlotName(slot), reinterpret_cast<void*>(target),
        hook.original, reinterpret_cast<void*>(plan.island), plan.islandType);
    return true;
}

bool restoreInlineHook(InlineHook& hook, HookDiagnosticSlot slot) {
    if (!hook.active)
        return true;
    beginDiagnostic(slot);
    if (hook.uncertain)
        return fail(slot, Failure::HookRestore, hook.uncertaintyCode, hook.target);
    const uint32_t current = *reinterpret_cast<const volatile uint32_t*>(hook.target);
    if (current != hook.branch && current != hook.displaced)
        return fail(slot, Failure::HookTargetChanged, 0, hook.target, current);
    if (!writeTargetInstruction(hook.target, hook.displaced, slot))
        return false;
    hook.active = false;
    return true;
}

struct ActiveCall {
    ActiveCall() { gActiveCallbacks.fetch_add(1, std::memory_order_acq_rel); }
    ~ActiveCall() { gActiveCallbacks.fetch_sub(1, std::memory_order_acq_rel); }
};

struct ReentryGuard {
    bool previous = gInsideCallback;
    ReentryGuard() { gInsideCallback = true; }
    ~ReentryGuard() { gInsideCallback = previous; }
};

bool expectedSize(uint32_t width, uint32_t height) {
    const int expectedWidth = gExpectedWidth.load(std::memory_order_acquire);
    const int expectedHeight = gExpectedHeight.load(std::memory_order_acquire);
    if (expectedWidth <= 0 || expectedHeight <= 0)
        return width >= 600 && height >= 600;
    return (width == static_cast<uint32_t>(expectedWidth) &&
            height == static_cast<uint32_t>(expectedHeight)) ||
           (width == static_cast<uint32_t>(expectedHeight) &&
            height == static_cast<uint32_t>(expectedWidth));
}

AHardwareBuffer* hardwareBufferFromNative(ANativeWindowBuffer* buffer,
                                           AHardwareBuffer_Desc& description) {
    if (!buffer)
        return nullptr;
    const auto& native = *reinterpret_cast<const NativeWindowBufferAbi*>(buffer);
    if (native.width <= 0 || native.height <= 0 ||
        native.stride < native.width || native.layerCount != 1 ||
        native.width > 32768 || native.height > 32768) {
        return nullptr;
    }
    auto* hardware = reinterpret_cast<AHardwareBuffer*>(
        reinterpret_cast<uint8_t*>(buffer) - kGraphicBufferNativeOffset);
    AHardwareBuffer_describe(hardware, &description);
    if (description.width != static_cast<uint32_t>(native.width) ||
        description.height != static_cast<uint32_t>(native.height) ||
        description.stride != static_cast<uint32_t>(native.stride) ||
        description.format != static_cast<uint32_t>(native.format) ||
        description.layers != native.layerCount ||
        description.usage != native.usage) {
        return nullptr;
    }
    return hardware;
}

int queryTransformHint(ANativeWindow* window) {
    if (!window)
        return -1;
    const auto* abi = reinterpret_cast<const NativeWindowQueryAbi*>(window);
    if (abi->common.magic != kNativeWindowMagic ||
        abi->common.version <
            static_cast<int>(offsetof(NativeWindowQueryAbi, query) +
                             sizeof(abi->query)) ||
        !abi->query) {
        return -1;
    }
    int hint = -1;
    if (abi->query(window, kNativeWindowTransformHintQuery, &hint) != 0)
        return -1;
    return hint;
}

BufferResult processBuffer(ANativeWindow* window,
                           ANativeWindowBuffer* nativeBuffer, int inputFence,
                           int* outputFence) {
    BufferCallback callback = gCallback.load(std::memory_order_acquire);
    if (!callback || gInsideCallback)
        return BufferResult::Unchanged;
    if (getpid() != gettid()) {
        return BufferResult::Unchanged;
    }

    AHardwareBuffer_Desc description{};
    AHardwareBuffer* buffer =
        hardwareBufferFromNative(nativeBuffer, description);
    if (!buffer || description.layers != 1 ||
        (description.usage & AHARDWAREBUFFER_USAGE_PROTECTED_CONTENT) != 0 ||
        !expectedSize(description.width, description.height) ||
        (description.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM &&
         description.format != AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM)) {
        return BufferResult::Unchanged;
    }

    if ((description.usage &
         AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY) == 0) {
        return BufferResult::Unchanged;
    }

    BufferInfo info;
    info.width = description.width;
    info.height = description.height;
    info.stride = description.stride;
    info.format = description.format;
    info.usage = description.usage;
    info.frameNumber = gFrameNumber.fetch_add(1, std::memory_order_relaxed) + 1;
    info.transformHint = queryTransformHint(window);
    const int previousHint = gLastTransformHint.exchange(
        info.transformHint, std::memory_order_acq_rel);
    if (previousHint != info.transformHint) {
        LOGD("SF queue hook: transform hint=%d buffer=%ux%u",
             info.transformHint, info.width, info.height);
    }
    ReentryGuard reentry;
    BufferResult result = BufferResult::Failed;
    try {
        result = callback(buffer, info, inputFence, outputFence);
    } catch (...) {
        LOGE("SF queue hook: buffer callback threw an exception");
        // The callback might already have written. Never reinterpret an
        // exception as an untouched buffer; the caller owns any returned fd.
    }
    return result;
}

} // namespace

extern "C" int sf_queue_buffer_impl(ANativeWindow* window,
                                     ANativeWindowBuffer* buffer,
                                     int fenceFd) {
    ActiveCall active;
    sf_fence_sync::UniqueFd input(fenceFd);
    const auto original = reinterpret_cast<QueueBuffer>(
        gOriginalQueueBuffer.load(std::memory_order_acquire));
    if (!original)
        return -ENOSYS;

    int outputFence = -1;
    BufferResult state = processBuffer(window, buffer, input.get(), &outputFence);
    // Defensively reject a callback that returns the borrowed input as output.
    sf_fence_sync::UniqueFd output(outputFence == fenceFd ? -1 : outputFence);
    if ((state == BufferResult::Submitted &&
         (outputFence < 0 || outputFence == fenceFd)) ||
        (state != BufferResult::Submitted && outputFence >= 0)) {
        state = BufferResult::Failed;
    }
    ReentryGuard reentry;
    switch (state) {
        case BufferResult::Unchanged:
            return original(window, buffer, input.release());
        case BufferResult::Submitted:
            return original(window, buffer, output.release());
        case BufferResult::Complete:
            return original(window, buffer, -1);
        case BufferResult::Failed:
            break;
    }
    // A post-write sync failure is not a pass-through. SurfaceFlinger must
    // handle a queue error rather than consume a possibly still-written image.
    gCallback.store(nullptr, std::memory_order_release);
    LOGE("SF queue hook: completion unknown; rejecting buffer and disabling overlay");
    return -EIO;
}

extern "C" int sf_queue_buffer_deprecated_impl(
    ANativeWindow* window, ANativeWindowBuffer* buffer) {
    ActiveCall active;
    const auto original = reinterpret_cast<QueueBufferDeprecated>(
        gOriginalDeprecated.load(std::memory_order_acquire));
    if (!original)
        return -ENOSYS;
    // This ABI cannot transfer an output fence. The renderer must CPU-wait.
    const BufferResult state = processBuffer(window, buffer, -1, nullptr);
    if (state != BufferResult::Unchanged && state != BufferResult::Complete) {
        gCallback.store(nullptr, std::memory_order_release);
        LOGE("SF queue hook: deprecated queue requires confirmed completion");
        return -EIO;
    }
    // Some framework versions route the deprecated entry through the modern
    // entry. Keep the guard across that call to avoid drawing the same overlay twice.
    ReentryGuard reentry;
    return original(window, buffer);
}

bool install(BufferCallback callback, int expectedWidth, int expectedHeight) {
    std::lock_guard<std::mutex> installGuard(gInstallMutex);
    if (!callback) {
        for (auto& diagnostic : gDiagnostics)
            diagnostic.store(0, std::memory_order_release);
        beginDiagnostic(HookDiagnosticSlot::Resolve);
        return fail(HookDiagnosticSlot::Resolve, Failure::HookInvalidCallback);
    }
    gLastTransformHint.store(-2, std::memory_order_release);
    if (gInstalled.load(std::memory_order_acquire)) {
        gExpectedWidth.store(expectedWidth, std::memory_order_release);
        gExpectedHeight.store(expectedHeight, std::memory_order_release);
        gCallback.store(callback, std::memory_order_release);
        return true;
    }

    for (auto& diagnostic : gDiagnostics)
        diagnostic.store(0, std::memory_order_release);
    uintptr_t current = 0;
    uintptr_t deprecated = 0;
    if (!resolveQueueSymbols(current, deprecated)) {
        LOGE("SF queue hook: no queueBuffer symbol found in libgui.so");
        return false;
    }
    gExpectedWidth.store(expectedWidth, std::memory_order_release);
    gExpectedHeight.store(expectedHeight, std::memory_order_release);
    gCallback.store(callback, std::memory_order_release);

    bool currentOk = false;
    bool deprecatedOk = false;
    if (current != 0) {
        currentOk = installInlineHook(
            current, reinterpret_cast<uintptr_t>(&sf_queue_buffer_entry),
            gQueueHook, gOriginalQueueBuffer, HookDiagnosticSlot::Current);
    } else {
        fail(HookDiagnosticSlot::Current, Failure::HookSymbolMissing);
    }
    if (!currentOk && gQueueHook.active) {
        gCallback.store(nullptr, std::memory_order_release);
        gInstalled.store(true, std::memory_order_release);
        return false;
    }
    if (deprecated != 0) {
        deprecatedOk = installInlineHook(
            deprecated,
            reinterpret_cast<uintptr_t>(&sf_queue_buffer_deprecated_entry),
            gDeprecatedHook, gOriginalDeprecated, HookDiagnosticSlot::Deprecated);
    } else {
        fail(HookDiagnosticSlot::Deprecated, Failure::HookSymbolMissing);
    }
    if ((!currentOk && gQueueHook.active) || (!deprecatedOk && gDeprecatedHook.active) ||
        (!currentOk && !deprecatedOk)) {
        gCallback.store(nullptr, std::memory_order_release);
        gInstalled.store(gQueueHook.active || gDeprecatedHook.active,
                         std::memory_order_release);
        LOGE("SF queue hook: inline hook installation failed");
        return false;
    }
    gInstalled.store(true, std::memory_order_release);
    LOGD("SF queue hook installed: current=%d deprecated=%d expected=%dx%d",
         currentOk ? 1 : 0, deprecatedOk ? 1 : 0, expectedWidth,
         expectedHeight);
    return true;
}

bool uninstall() {
    std::lock_guard<std::mutex> installGuard(gInstallMutex);
    if (!gInstalled.load(std::memory_order_acquire))
        return true;
    gCallback.store(nullptr, std::memory_order_release);
    const bool currentOk = restoreInlineHook(gQueueHook, HookDiagnosticSlot::RestoreCurrent);
    const bool deprecatedOk = restoreInlineHook(gDeprecatedHook, HookDiagnosticSlot::RestoreDeprecated);
    gInstalled.store(gQueueHook.active || gDeprecatedHook.active,
                     std::memory_order_release);
    while (gActiveCallbacks.load(std::memory_order_acquire) != 0)
        usleep(1000);
    // A thread may have fetched the old branch but not yet incremented
    // gActiveCallbacks. Keep both gateways and the pinned image alive: such
    // late entries see callback=null and safely pass through to libgui.
    return currentOk && deprecatedOk;
}

bool installed() {
    return gInstalled.load(std::memory_order_acquire);
}

uint64_t diagnostic(size_t slot) noexcept {
    if (slot >= static_cast<size_t>(HookDiagnosticSlot::Count))
        return 0;
    return gDiagnostics[slot].load(std::memory_order_acquire);
}

} // namespace sf_queue_hook
