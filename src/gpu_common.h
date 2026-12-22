#ifndef SF_DRAW_GPU_COMMON_H
#define SF_DRAW_GPU_COMMON_H

/* Internal shared helpers for GPU rendering. Not for callers outside the
 * rendering layer — depends on <imgui.h>. */

#include <imgui.h>

#include <cstdint>

namespace gpu_common {

/* Project rgba() layout is A<<24 | B<<16 | G<<8 | R — identical to imgui's
 * default IM_COL32 packing, so no channel swap is required. If canvas.h
 * ever switches packing (or imgui is compiled with IMGUI_USE_BGRA), this
 * one line updates and all callers stay honest. */
inline ImU32 toIm(uint32_t c) {
    return static_cast<ImU32>(c);
}

inline ImVec4 toImVec(uint32_t c) {
    return ImGui::ColorConvertU32ToFloat4(toIm(c));
}

/* Primitives paint into the background draw list, below ImGui windows. */
inline ImDrawList *bgList() {
    return ImGui::GetBackgroundDrawList();
}

} // namespace gpu_common

#endif /* SF_DRAW_GPU_COMMON_H */
