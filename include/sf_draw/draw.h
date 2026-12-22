#ifndef SF_DRAW_DRAW_H
#define SF_DRAW_DRAW_H

#include "sf_draw/canvas.h"
#include "sf_draw/tex.h"

namespace draw {

void line(Canvas &c, int x0, int y0, int x1, int y1, uint32_t color);
void rect(Canvas &c, int x, int y, int w, int h, uint32_t color);
void fillRect(Canvas &c, int x, int y, int w, int h, uint32_t color);
void circle(Canvas &c, int cx, int cy, int r, uint32_t color);
void fillCircle(Canvas &c, int cx, int cy, int r, uint32_t color);
void triangle(Canvas &c, int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color);
void fillTriangle(Canvas &c, int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color);
void roundRect(Canvas &c, int x, int y, int w, int h, int r, uint32_t color);
void fillRoundRect(Canvas &c, int x, int y, int w, int h, int r, uint32_t color);

/* Textured quads; tint multiplies the texels. Invalid, pending or LRU-evicted
 * handles draw nothing, so callers should supply a vector/text substitute. */
void image(Canvas &c, tex::Handle h, int x, int y, int w, int hgt,
           uint32_t tint = 0xFFFFFFFFu);
void imageRounded(Canvas &c, tex::Handle h, int x, int y, int w, int hgt,
                  int radius, uint32_t tint = 0xFFFFFFFFu);

/* Circular arc in radians, screen space (y grows downward), a0 < a1. */
void arc(Canvas &c, int cx, int cy, int r, float a0, float a1,
         uint32_t color, float thickness = 1.0f);

/* Debug text from the ImGui atlas, at 8 * scale pixels. */
void text(Canvas &c, int x, int y, const char *str, uint32_t color, int scale = 1);

} // namespace draw

#endif /* SF_DRAW_DRAW_H */
