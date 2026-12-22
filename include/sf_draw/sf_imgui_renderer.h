#pragma once

#include "sf_draw/canvas.h"
#include "sf_draw/sf_buffer.h"
#include <cstddef>

namespace sf_imgui_renderer {

inline constexpr std::size_t kRenderContextCount = 16;
inline constexpr std::size_t kRenderShareGroupCount = 1;
inline constexpr std::size_t kContextsPerShareGroup =
    kRenderContextCount / kRenderShareGroupCount;
inline constexpr const char* kSystemFontPath = "/system/fonts/NotoSansCJK-Regular.ttc";

// Called between ImGui::NewFrame() and ImGui::Render() on the rendering thread.
// Use draw:: primitives or ImGui widgets. Do not call either frame function,
// start(), stop(), or renderBuffer() from a callback. rotation is input rotation.
using FrameCallback = void (*)(Canvas& canvas, int width, int height, int rotation);

struct Options {
    // 0: detect KGSL (16 contexts), otherwise 1. Explicit range: 1..16.
    std::size_t contextCount = 0;
    // Copied by start(). nullptr: fixed NotoSansCJK-Regular.ttc, SC face (2).
    // FreeType only. A missing/unreadable font fails startup; no fallback.
    const char* fontPath = nullptr;
    float fontSize = 25.0f;
    // Optional host input delivery, on the rendering thread before NewFrame().
    // For example, drain an application-owned queue into ImGuiIO::Add*Event().
    void (*prepareFrame)() = nullptr;
};

// One renderer per process. Returns false if already running or startup fails.
// Call stop() even after failed startup, and before unloading/exiting the host.
bool start(FrameCallback callback, const Options& options = {});
// Stop texture producers first. Drains accepted requests and joins the worker.
// Throws std::runtime_error if graphics resources could not be fully released.
// In that case this instance cannot restart; the host must retain the library.
void stop();
bool ready();

// Rotations are clockwise quarter turns (0..3), not degrees.
void setDisplayTransform(int logicalWidth, int logicalHeight, int rotation,
                         int installOrientation = 0);

// The host supplies a buffer it owns and controls. Only single-layer,
// non-protected RGBA8888/RGBX8888 buffers with GPU_COLOR_OUTPUT are accepted.
// info must match AHardwareBuffer_describe(); use sf_buffer::describe().
//
// Borrows buffer and inputFenceFd until return; never closes the original fd.
// Passing outputFenceFd permits async GPU completion (Submitted); its owned fd
// must be forwarded or waited on and closed by the host. nullptr requests CPU
// completion. This call still waits for the worker's command submission.
// Cache maintenance/pressure may return Unchanged. See BufferResult above.
sf_buffer::BufferResult renderBuffer(AHardwareBuffer* buffer,
                                     const sf_buffer::BufferInfo& info,
                                     int inputFenceFd = -1,
                                     int* outputFenceFd = nullptr);

} // namespace sf_imgui_renderer
