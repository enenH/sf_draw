#include "sf_draw_overlay.h"
#include "sf_draw_input.h"

#include <imgui.h>

namespace sf_draw_overlay {

void drawFrame(Canvas&, int, int, int) {
    ImGui::ShowDemoWindow();
    sf_draw_input::finishFrame();
}

} // namespace sf_draw_overlay
