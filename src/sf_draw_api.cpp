#include "sf_draw/sf_draw_api.h"
#include "sf_draw/sf_imgui_renderer.h"
#include "sf_draw_overlay.h"
#include "sf_draw_input.h"
#include "log.h"

#include <cmath>
#include <mutex>

namespace {

std::mutex gApiMutex;
bool gSessionStarted = false;
int32_t gDisplayWidth = 0, gDisplayHeight = 0, gRotation = 0;

int32_t start(const SfDrawOptions* options) noexcept {
    try {
        std::lock_guard<std::mutex> guard(gApiMutex);
        if (gSessionStarted)
            return SF_DRAW_ALREADY_STARTED;

        sf_imgui_renderer::Options rendererOptions;
        rendererOptions.contextCount = 1;
        rendererOptions.prepareFrame = sf_draw_input::prepareFrame;
        if (options) {
            if (options->struct_size < sizeof(SfDrawOptions) ||
                options->context_count > sf_imgui_renderer::kRenderContextCount ||
                !std::isfinite(options->font_size) || options->font_size <= 0.0f ||
                options->font_size > 512.0f)
                return SF_DRAW_INVALID_ARGUMENT;
            rendererOptions.contextCount = options->context_count;
            rendererOptions.fontSize = options->font_size;
            rendererOptions.fontPath = options->font_path;
        }

        // Keep ownership even if startup fails: stop must join a failed worker.
        gSessionStarted = true;
        sf_draw_input::reset();
        gDisplayWidth = gDisplayHeight = gRotation = 0;
        sf_imgui_renderer::setDisplayTransform(0, 0, 0, 0);
        return sf_imgui_renderer::start(sf_draw_overlay::drawFrame, rendererOptions)
            ? SF_DRAW_OK : SF_DRAW_START_FAILED;
    } catch (...) {
        LOGE("sf_draw API: start failed with an exception; call stop before unload");
        return SF_DRAW_INTERNAL_ERROR;
    }
}

int32_t stop() noexcept {
    try {
        std::lock_guard<std::mutex> guard(gApiMutex);
        sf_imgui_renderer::stop();
        sf_draw_input::reset();
        gSessionStarted = false;
        return SF_DRAW_OK;
    } catch (...) {
        LOGE("sf_draw API: cleanup failed; library must remain loaded");
        return SF_DRAW_STOP_FAILED;
    }
}

int32_t ready() noexcept {
    try {
        std::lock_guard<std::mutex> guard(gApiMutex);
        return gSessionStarted && sf_imgui_renderer::ready() ? 1 : 0;
    } catch (...) {
        return SF_DRAW_INTERNAL_ERROR;
    }
}

int32_t setDisplayTransform(int32_t width, int32_t height, int32_t rotation,
                            int32_t installOrientation) noexcept {
    if (width < 0 || height < 0 || ((width == 0) != (height == 0)) ||
        rotation < 0 || rotation > 3 || installOrientation < 0 || installOrientation > 3)
        return SF_DRAW_INVALID_ARGUMENT;
    try {
        std::lock_guard<std::mutex> guard(gApiMutex);
        if (gDisplayWidth != width || gDisplayHeight != height || gRotation != rotation)
            sf_draw_input::cancel();
        gDisplayWidth = width;
        gDisplayHeight = height;
        gRotation = rotation;
        sf_imgui_renderer::setDisplayTransform(width, height, rotation, installOrientation);
        return SF_DRAW_OK;
    } catch (...) {
        return SF_DRAW_INTERNAL_ERROR;
    }
}

int32_t renderBuffer(AHardwareBuffer* buffer, int32_t inputFenceFd,
                     int32_t* outputFenceFd, int32_t transformHint,
                     uint64_t frameNumber) noexcept {
    if (outputFenceFd)
        *outputFenceFd = -1;
    if (!buffer || inputFenceFd < -1 || transformHint < -1 || transformHint > 7)
        return SF_DRAW_UNCHANGED;
    try {
        std::lock_guard<std::mutex> guard(gApiMutex);
        if (!gSessionStarted)
            return SF_DRAW_UNCHANGED;
        const auto info = sf_buffer::describe(buffer, transformHint, frameNumber);
        switch (sf_imgui_renderer::renderBuffer(buffer, info, inputFenceFd, outputFenceFd)) {
        case sf_buffer::BufferResult::Unchanged: return SF_DRAW_UNCHANGED;
        case sf_buffer::BufferResult::Submitted: return SF_DRAW_SUBMITTED;
        case sf_buffer::BufferResult::Complete: return SF_DRAW_COMPLETE;
        case sf_buffer::BufferResult::Failed: return SF_DRAW_FAILED;
        }
    } catch (...) {
        LOGE("sf_draw API: render failed with an exception; completion is unknown");
    }
    return SF_DRAW_FAILED;
}

int32_t submitTouch(const SfDrawTouchEvent* event) noexcept {
    try {
        std::lock_guard<std::mutex> guard(gApiMutex);
        if (!gSessionStarted || !sf_imgui_renderer::ready())
            return SF_DRAW_NOT_STARTED;
        return sf_draw_input::submit(event);
    } catch (...) {
        return SF_DRAW_INTERNAL_ERROR;
    }
}

int32_t getInputState(SfDrawInputState* state) noexcept {
    try {
        std::lock_guard<std::mutex> guard(gApiMutex);
        return sf_draw_input::snapshot(state);
    } catch (...) {
        return SF_DRAW_INTERNAL_ERROR;
    }
}

const SfDrawApi kApi{
    SF_DRAW_ABI_VERSION,
    sizeof(SfDrawApi),
    start,
    stop,
    ready,
    setDisplayTransform,
    renderBuffer,
    submitTouch,
    getInputState,
};

} // namespace

extern "C" const SfDrawApi* sf_draw_get_api(uint32_t abiVersion) {
    return abiVersion == SF_DRAW_ABI_VERSION ? &kApi : nullptr;
}
