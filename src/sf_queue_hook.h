#ifndef DFM_SF_QUEUE_HOOK_H
#define DFM_SF_QUEUE_HOOK_H

#include <android/hardware_buffer.h>

#include <cstddef>
#include <cstdint>

namespace sf_queue_hook {

struct BufferInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t format = 0;
    uint64_t usage = 0;
    uint64_t frameNumber = 0;
    /* Raw NATIVE_WINDOW_TRANSFORM_HINT (HAL_TRANSFORM_* bits), or -1 when
     * the producer window does not support the framework query. */
    int32_t transformHint = -1;
};

/* Unchanged is legal only before any write to the target buffer. Failed means
 * completion is unknown: do NOT forward this buffer with its original fence. */
enum class BufferResult {
    Unchanged,
    Submitted, // outputFenceFd covers all writes; ownership passes to the hook
    Complete,  // all writes finished synchronously; no output fence is needed
    Failed,
};

/* Borrow buffer and inputFenceFd until the callback returns. Import only a
 * duplicate of inputFenceFd into EGL. A non-null outputFenceFd permits async
 * submission; nullptr requests CPU completion (the deprecated queue ABI).
 * Submitted requires a new, owned fd >= 0; all other results leave it at -1.
 * Exceptions must not escape after writing without establishing completion. */
using BufferCallback = BufferResult (*)(AHardwareBuffer* buffer,
                                        const BufferInfo& info,
                                        int inputFenceFd,
                                        int* outputFenceFd);

bool install(BufferCallback callback, int expectedWidth = 0,
             int expectedHeight = 0);
bool uninstall();
bool installed();
// Lock-free snapshots indexed by sf_hot_reload::HookDiagnosticSlot. Startup
// and restoration use separate slots; 0 means that step was not attempted.
uint64_t diagnostic(size_t slot) noexcept;

} // namespace sf_queue_hook

#endif /* DFM_SF_QUEUE_HOOK_H */
