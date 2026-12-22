#ifndef SF_DRAW_SF_IMGUI_BACKEND_POOL_H
#define SF_DRAW_SF_IMGUI_BACKEND_POOL_H

#include <cstddef>

struct ImDrawData;

namespace sf_imgui_backend_pool {

inline constexpr size_t kGroupCount = 1;

/* One frontend ImGuiContext and one GLES share group. All calls are
 * on the renderer thread with the indicated group's EGL context current and
 * its command-chain transaction active (or drained for shutdown). The caller
 * owns ImGui::CreateContext()/DestroyContext() and the EGL context lifetime. */
bool initializeGroup(size_t group, const char* glsl) noexcept;
bool newFrame(size_t group) noexcept;
bool renderDrawData(ImDrawData* data) noexcept;
bool shutdownGroup(size_t group) noexcept;
bool hasInitializedGroups() noexcept;

} // namespace sf_imgui_backend_pool

#endif /* SF_DRAW_SF_IMGUI_BACKEND_POOL_H */
