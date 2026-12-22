#pragma once

class Canvas;

namespace sf_draw_overlay {

// Module-owned content. Runs on the renderer thread inside an ImGui frame.
void drawFrame(Canvas& canvas, int width, int height, int rotation);

} // namespace sf_draw_overlay
