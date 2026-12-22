#include "sf_draw_input.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <array>
#include <cfloat>
#include <cmath>
#include <mutex>

namespace sf_draw_input {
namespace {
constexpr size_t kCapacity = 256;
std::mutex gMutex;
std::array<SfDrawTouchEvent, kCapacity> gQueue;
size_t gBegin = 0, gSize = 0;
bool gCancel = false;
int32_t gPointer = -1; // Renderer-thread owned.
SfDrawInputState gState = [] { SfDrawInputState state{};
    state.struct_size = sizeof(state); return state; }();

bool valid(const SfDrawTouchEvent* event) {
    if (!event || event->struct_size < sizeof(SfDrawTouchEvent) ||
        event->action > SF_DRAW_TOUCH_SCROLL)
        return false;
    if (event->action == SF_DRAW_TOUCH_CANCEL)
        return true;
    return event->pointer_id >= 0 && std::isfinite(event->x) &&
        std::isfinite(event->y) && std::abs(event->x) <= 1e7f &&
        std::abs(event->y) <= 1e7f && std::isfinite(event->wheel_x) &&
        std::isfinite(event->wheel_y) && std::abs(event->wheel_x) <= 1000 &&
        std::abs(event->wheel_y) <= 1000;
}
} // namespace

void reset() {
    std::lock_guard lock(gMutex);
    gBegin = gSize = 0;
    gCancel = false;
    gPointer = -1;
    gState = {};
    gState.struct_size = sizeof(gState);
}

void cancel() {
    std::lock_guard lock(gMutex);
    gBegin = gSize = 0;
    gCancel = true;
}

int32_t submit(const SfDrawTouchEvent* event) {
    if (!valid(event))
        return SF_DRAW_INVALID_ARGUMENT;
    std::lock_guard lock(gMutex);
    ++gState.accepted_events;
    if (event->action == SF_DRAW_TOUCH_CANCEL) {
        gBegin = gSize = 0;
        gCancel = true;
        return SF_DRAW_OK;
    }
    if (gSize && event->action == SF_DRAW_TOUCH_MOVE) {
        auto& last = gQueue[(gBegin + gSize - 1) % kCapacity];
        if (last.action == SF_DRAW_TOUCH_MOVE && last.pointer_id == event->pointer_id) {
            last = *event;
            return SF_DRAW_OK;
        }
    }
    if (gSize == kCapacity) {
        gState.dropped_events += gSize + 1;
        gBegin = gSize = 0;
        gCancel = true;
        return SF_DRAW_INPUT_OVERFLOW;
    }
    gQueue[(gBegin + gSize++) % kCapacity] = *event;
    return SF_DRAW_OK;
}

int32_t snapshot(SfDrawInputState* state) {
    if (!state || state->struct_size < sizeof(SfDrawInputState))
        return SF_DRAW_INVALID_ARGUMENT;
    std::lock_guard lock(gMutex);
    *state = gState;
    state->pending_events += static_cast<uint32_t>(gSize) + (gCancel ? 1u : 0u);
    return SF_DRAW_OK;
}

void prepareFrame() {
    ImGuiIO& io = ImGui::GetIO();
    std::lock_guard lock(gMutex);
    if (gCancel) {
        // Clear rather than synthesize UP: cancellation must not activate a
        // button, nor let pre-cancel trickled events re-latch it next frame.
        io.ClearEventsQueue();
        io.ClearInputKeys();
        io.ClearInputMouse();
        ImGui::ClearActiveID();
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        gPointer = -1;
        gCancel = false;
    }
    // Bound ImGui's own trickled queue too. Sustained taps on a slow renderer
    // must not turn a bounded host queue into an unbounded frontend queue.
    if (ImGui::GetCurrentContext()->InputEventsQueue.Size > 32)
        return;
    size_t count = 0;
    while (gSize && count++ < 16) {
        const auto event = gQueue[gBegin];
        gBegin = (gBegin + 1) % kCapacity;
        --gSize;
        if (event.action == SF_DRAW_TOUCH_DOWN && gPointer < 0)
            gPointer = event.pointer_id;
        if (event.action == SF_DRAW_TOUCH_SCROLL) {
            if (gPointer < 0) {
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(event.x, event.y);
                io.AddMouseWheelEvent(event.wheel_x, event.wheel_y);
            }
            continue;
        }
        if (event.pointer_id != gPointer)
            continue;
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
        io.AddMousePosEvent(event.x, event.y);
        if (event.action == SF_DRAW_TOUCH_DOWN)
            io.AddMouseButtonEvent(0, true);
        if (event.action == SF_DRAW_TOUCH_UP) {
            io.AddMouseButtonEvent(0, false);
            // Preserve the release position through the release frame. Clear
            // hover only afterwards, using ImGui's event trickling.
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
            gPointer = -1;
        }
    }
}

void finishFrame() {
    const ImGuiIO& io = ImGui::GetIO();
    std::lock_guard lock(gMutex);
    gState.flags = (io.MouseDown[0] ? SF_DRAW_INPUT_POINTER_DOWN : 0) |
        (io.WantCaptureMouse ? SF_DRAW_INPUT_CAPTURE_MOUSE : 0) |
        (io.WantCaptureKeyboard ? SF_DRAW_INPUT_CAPTURE_KEYBOARD : 0) |
        (io.WantTextInput ? SF_DRAW_INPUT_WANT_TEXT : 0);
    gState.mouse_x = io.MousePos.x;
    gState.mouse_y = io.MousePos.y;
    gState.display_width = static_cast<int32_t>(io.DisplaySize.x);
    gState.display_height = static_cast<int32_t>(io.DisplaySize.y);
    gState.pending_events = static_cast<uint32_t>(ImGui::GetCurrentContext()->InputEventsQueue.Size);
}
} // namespace sf_draw_input
