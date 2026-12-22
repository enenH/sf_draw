#ifndef SF_DRAW_SF_DISPLAY_GEOMETRY_H
#define SF_DRAW_SF_DISPLAY_GEOMETRY_H

#include <cstdint>

namespace sf_display_geometry {

struct DisplayTransform {
    int logicalWidth = 0;
    int logicalHeight = 0;
    int rotation = 0;
    int installOrientation = 0;
};

struct FrameGeometry {
    int logicalWidth = 0;
    int logicalHeight = 0;
    int touchRotation = 0;
    int bufferRotation = 0;
};

inline int rotationFromTransformHint(int hint) {
    // HAL transform bits: FLIP_H=1, FLIP_V=2, ROT_90=4.
    if (hint < 0) return -1;
    switch (hint & 7) {
        case 0: return 0;
        case 4: return 1;
        case 3: return 2;
        case 7: return 3;
        default: return -1;
    }
}

inline FrameGeometry resolve(const DisplayTransform& display,
                             int bufferWidth, int bufferHeight, int hint) {
    FrameGeometry frame;
    frame.logicalWidth = display.logicalWidth;
    frame.logicalHeight = display.logicalHeight;
    frame.touchRotation = display.rotation & 3;
    // SurfaceFlinger's projection includes panel installation orientation;
    // evdev/InputFlinger coordinates do not. Never use this for touch input.
    frame.bufferRotation = (frame.touchRotation + display.installOrientation) & 3;
    const bool hasDisplay = frame.logicalWidth > 0 && frame.logicalHeight > 0;
    const bool dimensionsMatch = (frame.bufferRotation & 1)
        ? frame.logicalWidth == bufferHeight && frame.logicalHeight == bufferWidth
        : frame.logicalWidth == bufferWidth && frame.logicalHeight == bufferHeight;
    if (!hasDisplay || !dimensionsMatch) {
        const int hinted = rotationFromTransformHint(hint);
        frame.bufferRotation = hinted >= 0 ? hinted : 0;
        frame.logicalWidth = (frame.bufferRotation & 1) ? bufferHeight : bufferWidth;
        frame.logicalHeight = (frame.bufferRotation & 1) ? bufferWidth : bufferHeight;
        // A buffer hint may supply missing display geometry, but must not
        // replace an already known logical input rotation (including 0/180).
        if (!hasDisplay)
            frame.touchRotation = (frame.bufferRotation - display.installOrientation + 4) & 3;
    }
    return frame;
}

// A layer buffer is still transformed by SurfaceFlinger after substitution.
// Its allocation may be pre-rotated or slightly smaller than the logical
// display (for example 1080x2408 for a 2412x1080 landscape display). Keep the
// display coordinate system for both ImGui and touch; the compositor maps
// those logical pixels into the source allocation using its actual transform.
inline FrameGeometry resolveLayer(const DisplayTransform& display,
                                  int bufferWidth, int bufferHeight,
                                  uint32_t bufferTransform) {
    FrameGeometry frame;
    frame.logicalWidth = display.logicalWidth;
    frame.logicalHeight = display.logicalHeight;
    frame.touchRotation = display.rotation & 3;
    if (frame.logicalWidth <= 0 || frame.logicalHeight <= 0) {
        const bool swapsAxes = (bufferTransform & 4u) != 0;
        frame.logicalWidth = swapsAxes ? bufferHeight : bufferWidth;
        frame.logicalHeight = swapsAxes ? bufferWidth : bufferHeight;
    }
    // bufferRotation describes the final display-buffer path only. Neither
    // display rotation nor panel installation is applied a second time here.
    return frame;
}

} // namespace sf_display_geometry

#endif
