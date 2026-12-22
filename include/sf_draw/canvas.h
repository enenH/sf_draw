#ifndef SF_DRAW_CANVAS_H
#define SF_DRAW_CANVAS_H

#include <cstdint>

/* Logical viewport for a frame. The host owns the target buffer. */
class Canvas {
public:
    void beginFrame(int w, int h) {
        width_ = w;
        height_ = h;
        active_ = true;
    }
    void endFrame() { active_ = false; }

    int width() const { return width_; }
    int height() const { return height_; }
    bool isActive() const { return active_; }

private:
    int width_ = 0;
    int height_ = 0;
    bool active_ = false;
};

/* Color helpers */
constexpr uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    return (uint32_t)a << 24 | (uint32_t)b << 16 | (uint32_t)g << 8 | r;
}

constexpr uint8_t colorR(uint32_t c) { return (uint8_t)(c); }
constexpr uint8_t colorG(uint32_t c) { return (uint8_t)(c >> 8); }
constexpr uint8_t colorB(uint32_t c) { return (uint8_t)(c >> 16); }
constexpr uint8_t colorA(uint32_t c) { return (uint8_t)(c >> 24); }

#endif /* SF_DRAW_CANVAS_H */
