#pragma once

#include <cstdint>

namespace sf_hook_backend {

// A provider belongs to one pinned payload image and owns every allocation it
// publishes. Other payload generations call it through this plain C ABI.
constexpr uintptr_t kProtocol = 0x44464d5348420001ULL;

struct Plan {
    uint32_t size;
    // Zero means success, positive values are ShadowHook errors, and negative
    // values are adapter errno values. nativeCode is a positive errno snapshot.
    // -ENOTRECOVERABLE means target protection/readback is uncertain; -ESTALE
    // means its instruction changed. Both require the caller's Unsafe path.
    int32_t error;
    int32_t nativeCode;
    uint32_t originalInstruction;
    uint32_t branchInstruction;
    uint32_t islandType;
    uintptr_t original;
    uintptr_t token;
    uintptr_t island;
};

using Prepare = int (*)(uintptr_t target, uintptr_t replacement, Plan*);

// Merely returns this image's provider address; it performs no initialization.
uintptr_t ownProvider() noexcept;

// Binding is permanent. Rebinding to the same provider is harmless.
bool useProvider(uintptr_t provider) noexcept;

// Builds a pinned original trampoline and branch island without changing the
// target instruction. The caller owns the later atomic commit and restoration.
bool prepare(uintptr_t target, uintptr_t replacement, Plan& plan) noexcept;

} // namespace sf_hook_backend
