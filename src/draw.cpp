#include "sf_draw/draw.h"
#include "gpu_common.h"

/* All primitives use the background draw list, below the ImGui menu. */

namespace draw {

using gpu_common::toIm;
using gpu_common::bgList;

void line(Canvas &, int x0, int y0, int x1, int y1, uint32_t color) {
    bgList()->AddLine(ImVec2((float)x0, (float)y0),
                      ImVec2((float)x1, (float)y1),
                      toIm(color));
}

void rect(Canvas &, int x, int y, int w, int h, uint32_t color) {
    bgList()->AddRect(ImVec2((float)x, (float)y),
                      ImVec2((float)(x + w), (float)(y + h)),
                      toIm(color));
}

void fillRect(Canvas &, int x, int y, int w, int h, uint32_t color) {
    bgList()->AddRectFilled(ImVec2((float)x, (float)y),
                            ImVec2((float)(x + w), (float)(y + h)),
                            toIm(color));
}

void circle(Canvas &, int cx, int cy, int r, uint32_t color) {
    bgList()->AddCircle(ImVec2((float)cx, (float)cy), (float)r,
                        toIm(color), 0);
}

void fillCircle(Canvas &, int cx, int cy, int r, uint32_t color) {
    bgList()->AddCircleFilled(ImVec2((float)cx, (float)cy), (float)r,
                              toIm(color), 0);
}

void triangle(Canvas &, int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color) {
    bgList()->AddTriangle(ImVec2((float)x0, (float)y0),
                          ImVec2((float)x1, (float)y1),
                          ImVec2((float)x2, (float)y2),
                          toIm(color));
}

void fillTriangle(Canvas &, int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color) {
    bgList()->AddTriangleFilled(ImVec2((float)x0, (float)y0),
                                ImVec2((float)x1, (float)y1),
                                ImVec2((float)x2, (float)y2),
                                toIm(color));
}

void roundRect(Canvas &, int x, int y, int w, int h, int r, uint32_t color) {
    bgList()->AddRect(ImVec2((float)x, (float)y),
                      ImVec2((float)(x + w), (float)(y + h)),
                      toIm(color), (float)r);
}

void fillRoundRect(Canvas &, int x, int y, int w, int h, int r, uint32_t color) {
    bgList()->AddRectFilled(ImVec2((float)x, (float)y),
                            ImVec2((float)(x + w), (float)(y + h)),
                            toIm(color), (float)r);
}

void text(Canvas &, int x, int y, const char *str, uint32_t color, int scale) {
    if (!str) return;
    /* Keep debug labels at their requested 8 * scale pixel size. */
    ImFont *f = ImGui::GetFont();
    float sz = 8.0f * (float)(scale > 0 ? scale : 1);
    bgList()->AddText(f, sz, ImVec2((float)x, (float)y), toIm(color), str);
}

void image(Canvas &, tex::Handle handle, int x, int y, int w, int h, uint32_t tint) {
    /* 0 == "no GL object behind that handle yet" (upload still queued, or the
     * EGL context died and gpu_tex::invalidateAll forgot every name). Drawing
     * texture 0 would paint an opaque white quad over the background, so let
     * the caller's vector fallback show instead. */
    const uint32_t texId = tex::nativeId(handle);
    if (!texId) return;
    /* ImTextureRef has a non-explicit ImTextureID constructor, and the GL
     * backend binds GetTexID() straight as a GLuint, so the raw name is the
     * value imgui expects here. */
    bgList()->AddImage((ImTextureID)(intptr_t)texId,
                       ImVec2((float)x, (float)y),
                       ImVec2((float)(x + w), (float)(y + h)),
                       ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                       toIm(tint));
}

void imageRounded(Canvas &, tex::Handle handle, int x, int y, int w, int h, int radius,
                  uint32_t tint) {
    const uint32_t texId = tex::nativeId(handle);
    if (!texId) return;
    bgList()->AddImageRounded((ImTextureID)(intptr_t)texId,
                              ImVec2((float)x, (float)y),
                              ImVec2((float)(x + w), (float)(y + h)),
                              ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                              toIm(tint), (float)radius,
                              ImDrawFlags_RoundCornersAll);
}

void arc(Canvas &, int cx, int cy, int r, float a0, float a1, uint32_t color,
         float thickness) {
    if (r <= 0) return;
    ImDrawList *dl = bgList();
    dl->PathClear();
    /* num_segments = 0 lets imgui pick from its curve tessellation tolerance.
     * The upstream helper called _CalcCircleAutoSegmentCount for this, but that
     * lives in imgui_internal.h and this TU set only pulls <imgui.h>. */
    dl->PathArcTo(ImVec2((float)cx, (float)cy), (float)r, a0, a1, 0);
    /* 1.92 reordered this to (col, thickness, flags) and =deleted the old
     * (col, closed, thickness) form, so the three-arg upstream call would not
     * even compile here. */
    dl->PathStroke(toIm(color), thickness);
}

} // namespace draw
