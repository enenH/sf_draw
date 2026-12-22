#pragma once

#include <cstddef>
#include <cstdint>

namespace sf_composition::detail {

// Exact Itanium signature: android::SurfaceFlinger::debugDisableHWC_SingleHand().
// No substring matching, thunks, suffixes, or opcode-based symbol discovery.
inline constexpr char kSingleHandSymbol[] =
        "_ZN7android14SurfaceFlinger26debugDisableHWC_SingleHandEv";
inline constexpr size_t kMaxSymbolImage = 64 * 1024 * 1024;

struct SymbolLocation {
    uint64_t value = 0;
    uint64_t size = 0;
};

// 0 means valid inspection (value==0 means absent); negative errno means an
// invalid/ambiguous image. Checks normal and compressed symbol tables.
int findSingleHandSymbol(const void* bytes, size_t size, SymbolLocation& out) noexcept;

struct ReturnPatch {
    uint32_t offset = 0;
    uint32_t original = 0;
    uint32_t replacement = 0;
};

// Preserve BTI/PAC landing pads and change one aligned instruction before any
// stack mutation. PAC-capable CPUs authenticate LR; older CPUs treat PAC as a
// hint and can use plain RET instead.
int makeReturnPatch(const void* bytes, size_t size, bool addressPac,
                    ReturnPatch& out) noexcept;

} // namespace sf_composition::detail
