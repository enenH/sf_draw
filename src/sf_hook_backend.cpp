#include "sf_hook_backend.h"
#include "dfm_shadowhook_notices.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <link.h>
#include <mutex>
#include <new>
#include <signal.h>
#include <sys/mman.h>
#include <type_traits>

extern "C" {
#include "bytesig.h"
#include "sh_config.h"
#include "sh_enter.h"
#include "sh_inst.h"
#include "sh_island.h"
#include "sh_log.h"
#include "sh_util.h"
#include "shadowhook.h"

int dfm_shadowhook_write_inst_raw(uintptr_t target, void* instructions, size_t size);
}

#ifdef SH_CONFIG_TRY_HOOK_WITHOUT_ISLAND
#error "The SF backend only supports ShadowHook's atomic single-instruction island path"
#endif

namespace {

using sf_hook_backend::Plan;
static_assert(std::is_standard_layout_v<Plan> && std::is_trivially_copyable_v<Plan>);
static_assert(sizeof(uintptr_t) == 8 && sizeof(Plan) == 48);
static_assert(std::atomic<uintptr_t>::is_always_lock_free);

struct Context {
    sh_inst_t hook{};
    uintptr_t target = 0;
    uintptr_t original = 0;
    uint32_t capturedBranch = 0;
    bool captured = false;
    bool invalidWrite = false;
    Context* next = nullptr;
};

// Only the provider's worker enters this path. The TLS scope prevents the
// upstream commit from being mistaken for a permitted write to the target.
thread_local Context* gCapture = nullptr;
std::atomic<uintptr_t> gProvider{0};
std::mutex gPrepareMutex;
bool gInitialized = false;
int gInitializationError = 0;
Context* gPinned = nullptr;

void fail(Plan& plan, int error, int nativeCode) noexcept {
    plan.error = error;
    plan.nativeCode = nativeCode;
}

void pin(Context* context) noexcept {
    context->next = gPinned;
    gPinned = context;
}

bool initialize() noexcept {
    if (gInitialized)
        return gInitializationError == 0;
    gInitialized = true;
    sh_log_set_debuggable(false);
    sh_util_init();
    errno = 0;
    if (bytesig_init(SIGSEGV) != 0 || bytesig_init(SIGBUS) != 0) {
        gInitializationError = errno ? errno : EIO;
        return false;
    }
    sh_island_init();
    sh_enter_init();
    return true;
}

struct Module {
    uintptr_t target;
    sh_addr_info_t info{};
    char name[PATH_MAX]{};
    bool found = false;
};

int findModule(dl_phdr_info* info, size_t, void* opaque) noexcept {
    auto& module = *static_cast<Module*>(opaque);
    for (size_t i = 0; i < info->dlpi_phnum; ++i) {
        const auto& segment = info->dlpi_phdr[i];
        if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_X))
            continue;
        const uintptr_t begin = info->dlpi_addr + segment.p_vaddr;
        if (module.target < begin || segment.p_memsz < sizeof(uint32_t) ||
            module.target - begin > segment.p_memsz - sizeof(uint32_t))
            continue;
        std::snprintf(module.name, sizeof(module.name), "%s",
                      info->dlpi_name ? info->dlpi_name : "");
        module.info.dli_fbase = reinterpret_cast<void*>(info->dlpi_addr);
        module.info.dli_fname = module.name;
        module.info.dli_saddr = reinterpret_cast<void*>(module.target);
        module.info.dlpi_phdr = info->dlpi_phdr;
        module.info.dlpi_phnum = info->dlpi_phnum;
        module.info.is_sym_addr = false;
        module.info.is_proc_start = true;
        module.found = true;
        return 1;
    }
    return 0;
}

bool readInstruction(uintptr_t target, uint32_t& instruction) noexcept {
    BYTESIG_TRY(SIGSEGV, SIGBUS) {
        instruction = __atomic_load_n(reinterpret_cast<const uint32_t*>(target),
                                       __ATOMIC_ACQUIRE);
    }
    BYTESIG_CATCH() {
        return false;
    }
    BYTESIG_EXIT
    return true;
}

bool restoreTargetProtection(uintptr_t target) noexcept {
    const size_t pageSize = sh_util_get_page_size();
    if (!pageSize || (pageSize & (pageSize - 1)) != 0) {
        errno = EINVAL;
        return false;
    }
    const uintptr_t page = target & ~(static_cast<uintptr_t>(pageSize) - 1);
    return mprotect(reinterpret_cast<void*>(page), pageSize,
                    PROT_READ | PROT_EXEC) == 0;
}

void setOriginal(uintptr_t original, void* opaque) noexcept {
    static_cast<Context*>(opaque)->original = original;
}

struct CaptureScope {
    explicit CaptureScope(Context* context) noexcept { gCapture = context; }
    ~CaptureScope() { gCapture = nullptr; }
};

int prepareOwned(uintptr_t target, uintptr_t replacement, Plan* output) noexcept {
    if (!output)
        return -EINVAL;
    *output = {};
    output->size = sizeof(Plan);
    if (!target || !replacement || (target & 3u) || (replacement & 3u)) {
        fail(*output, -EINVAL, EINVAL);
        return output->error;
    }
    if (gCapture) {
        fail(*output, -EDEADLK, EDEADLK);
        return output->error;
    }

    try {
        std::lock_guard<std::mutex> lock(gPrepareMutex);
        if (!initialize()) {
            fail(*output, -gInitializationError, gInitializationError);
            return output->error;
        }
        Module module{target};
        dl_iterate_phdr(findModule, &module);
        if (!module.found) {
            fail(*output, -ENOENT, ENOENT);
            return output->error;
        }
        uint32_t before = 0;
        if (!readInstruction(target, before)) {
            fail(*output, -EFAULT, EFAULT);
            return output->error;
        }
        output->originalInstruction = before;
        auto* context = new (std::nothrow) Context;
        if (!context) {
            fail(*output, -ENOMEM, ENOMEM);
            return output->error;
        }
        context->target = target;

        int result;
        int nativeCode;
        {
            CaptureScope capture(context);
            errno = 0;
            result = sh_inst_hook(&context->hook, target, &module.info, replacement,
                                  false, setOriginal, context, nullptr);
            nativeCode = errno;
        }

        // A successful upstream preparation owns executable allocations. Keep
        // them even if subsequent validation fails; never recycle a published
        // trampoline or call the upstream unhook/free path.
        if (result == 0)
            pin(context);

        errno = 0;
        bool protectionRestored = restoreTargetProtection(target);
        int protectionError = errno;
        if (!protectionRestored) {
            __android_log_print(ANDROID_LOG_ERROR, "dfm_sf_hook",
                "ShadowHook prepare: target RX restore failed address=%p errno=%d; retrying once",
                reinterpret_cast<void*>(target), protectionError);
            errno = 0;
            protectionRestored = restoreTargetProtection(target);
            if (!protectionRestored) {
                protectionError = errno ? errno : protectionError;
                __android_log_print(ANDROID_LOG_ERROR, "dfm_sf_hook",
                    "ShadowHook prepare: target RX protection remains uncertain address=%p errno=%d",
                    reinterpret_cast<void*>(target), protectionError);
            } else {
                __android_log_print(ANDROID_LOG_WARN, "dfm_sf_hook",
                    "ShadowHook prepare: target RX restore succeeded on retry address=%p",
                    reinterpret_cast<void*>(target));
            }
        }
        uint32_t after = 0;
        const bool readable = readInstruction(target, after);
        if (!protectionRestored) {
            fail(*output, -ENOTRECOVERABLE,
                 protectionError ? protectionError : EACCES);
        } else if (!readable) {
            fail(*output, -ENOTRECOVERABLE, EFAULT);
        } else if (after != before) {
            // Another actor may have changed it. Never overwrite its bytes.
            fail(*output, -ESTALE, ESTALE);
        } else if (result != 0) {
            fail(*output, result, nativeCode);
        } else {
            uint32_t backup = 0;
            uint32_t branch = 0;
            std::memcpy(&backup, context->hook.backup, sizeof(backup));
            std::memcpy(&branch, context->hook.exit, sizeof(branch));
            if (context->invalidWrite || !context->captured ||
                context->hook.backup_len != sizeof(uint32_t) || backup != before ||
                branch != context->capturedBranch ||
                (branch & 0xfc000000u) != 0x14000000u || !context->original ||
                !context->hook.island_exit.addr) {
                fail(*output, -EPROTO, EPROTO);
            } else {
                output->branchInstruction = branch;
                output->islandType = static_cast<uint32_t>(context->hook.island_exit.type);
                output->original = context->original;
                output->token = reinterpret_cast<uintptr_t>(context);
                output->island = context->hook.island_exit.addr;
            }
        }
        if (result != 0)
            delete context; // Upstream only releases its unpublished failure state.
    } catch (const std::bad_alloc&) {
        fail(*output, -ENOMEM, ENOMEM);
    } catch (...) {
        fail(*output, -EIO, EIO);
    }
    return output->error;
}

} // namespace

// sh_util.c alone is compiled with this symbol renamed to the raw writer.
// Every other upstream translation unit resolves its commit through this gate.
extern "C" int sh_util_write_inst(uintptr_t target, void* instructions, size_t size) {
    if (gCapture && target == gCapture->target) {
        if (!instructions || size != sizeof(uint32_t) || gCapture->captured) {
            gCapture->invalidWrite = true;
            errno = EINVAL;
            return SHADOWHOOK_ERRNO_INVALID_ARG;
        }
        std::memcpy(&gCapture->capturedBranch, instructions, sizeof(uint32_t));
        gCapture->captured = true;
        return 0;
    }
    return dfm_shadowhook_write_inst_raw(target, instructions, size);
}

namespace sf_hook_backend {

uintptr_t ownProvider() noexcept {
    return reinterpret_cast<uintptr_t>(&prepareOwned);
}

bool useProvider(uintptr_t provider) noexcept {
    if (!provider)
        return false;
    uintptr_t expected = 0;
    return gProvider.compare_exchange_strong(expected, provider,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire) ||
           expected == provider;
}

bool prepare(uintptr_t target, uintptr_t replacement, Plan& plan) noexcept {
    plan = {};
    plan.size = sizeof(Plan);
    const uintptr_t provider = gProvider.load(std::memory_order_acquire);
    if (!provider) {
        fail(plan, -EPROTO, EPROTO);
        return false;
    }
    const int result = reinterpret_cast<Prepare>(provider)(target, replacement, &plan);
    if (plan.size != sizeof(Plan)) {
        plan = {};
        plan.size = sizeof(Plan);
        fail(plan, -EPROTO, EPROTO);
        return false;
    }
    if (result != 0 || plan.error != 0) {
        if (plan.error == 0)
            fail(plan, result, EPROTO);
        return false;
    }
    if (!plan.token || !plan.original || !plan.island ||
        (plan.branchInstruction & 0xfc000000u) != 0x14000000u) {
        fail(plan, -EPROTO, EPROTO);
        return false;
    }
    return true;
}

} // namespace sf_hook_backend
