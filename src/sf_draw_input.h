#pragma once

#include "sf_draw/sf_draw_api.h"

namespace sf_draw_input {
void reset(); // Only before starting / after joining the renderer.
int32_t submit(const SfDrawTouchEvent* event);
int32_t snapshot(SfDrawInputState* state);
void cancel();
void prepareFrame(); // Renderer thread, before ImGui::NewFrame().
void finishFrame();  // Renderer thread, after drawing widgets.
} // namespace sf_draw_input
