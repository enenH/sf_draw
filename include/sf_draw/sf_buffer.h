#pragma once

#include <android/hardware_buffer.h>
#include <cstdint>

namespace sf_buffer {

struct BufferInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t format = 0;
    uint64_t usage = 0;
    uint64_t frameNumber = 0;
    // HAL_TRANSFORM_* bits, or -1 if the host has no transform hint.
    int32_t transformHint = -1;
};

inline BufferInfo describe(AHardwareBuffer* buffer, int transformHint = -1,
                           uint64_t frameNumber = 0) noexcept {
    if (!buffer) return {};
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buffer, &desc);
    return {desc.width, desc.height, desc.stride, desc.format, desc.usage,
            frameNumber, transformHint};
}

enum class BufferResult {
    Unchanged, // No target writes. Keep the original input fence dependency.
    Submitted, // outputFenceFd is a new owned fd covering the target writes.
    Complete,  // All target writes completed; outputFenceFd remains -1.
    Failed,    // Completion unknown. Do not present or reuse this buffer.
};

} // namespace sf_buffer
