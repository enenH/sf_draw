#include <sf_draw/sf_draw.h>
#include <imgui.h>

#include <cstdio>
#include <exception>
#include <unistd.h>

namespace {

void drawFrame(Canvas& canvas, int width, int height, int) {
    draw::fillRoundRect(canvas, 20, 20, width - 40, height - 40, 16,
                        rgba(36, 44, 60, 230));
    draw::text(canvas, 40, 40, "sf_draw / owned AHardwareBuffer", rgba(240, 244, 255), 3);
    draw::line(canvas, 40, 85, width - 40, 85, rgba(105, 154, 255));
    draw::rect(canvas, 40, 115, 150, 100, rgba(100, 200, 255));
    draw::fillCircle(canvas, 265, 165, 45, rgba(90, 215, 165));
    draw::triangle(canvas, 350, 215, 410, 115, 470, 215, rgba(255, 190, 85));
    draw::arc(canvas, 535, 165, 45, 0.3f, 5.5f, rgba(220, 130, 255), 4.0f);
    ImGui::SetNextWindowPos(ImVec2(40, 245), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(560, 75), ImGuiCond_Always);
    ImGui::Begin("Example", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("The host owns the buffer. No display service is modified.");
    ImGui::End();
}

bool writePpm(const char* path, AHardwareBuffer* buffer, int fenceFd) {
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buffer, &desc);
    void* memory = nullptr;
    const int result = AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                                            fenceFd, nullptr, &memory);
    if (fenceFd >= 0) close(fenceFd);
    if (result != 0) return false;

    FILE* file = std::fopen(path, "wb");
    bool ok = file != nullptr;
    if (file) {
        ok = std::fprintf(file, "P6\n%u %u\n255\n", desc.width, desc.height) > 0;
        const auto* pixels = static_cast<const unsigned char*>(memory);
        for (uint32_t y = 0; ok && y < desc.height; ++y) {
            for (uint32_t x = 0; ok && x < desc.width; ++x) {
                const auto* pixel = pixels + (size_t(y) * desc.stride + x) * 4;
                ok = std::fwrite(pixel, 1, 3, file) == 3;
            }
        }
        if (std::fclose(file) != 0) ok = false;
    }
    if (AHardwareBuffer_unlock(buffer, nullptr) != 0) ok = false;
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    AHardwareBuffer_Desc request{};
    request.width = 640;
    request.height = 360;
    request.layers = 1;
    request.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    request.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                    AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                    AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                    AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;

    AHardwareBuffer* buffer = nullptr;
    if (AHardwareBuffer_allocate(&request, &buffer) != 0) {
        std::fprintf(stderr, "Could not allocate the example buffer\n");
        return 1;
    }
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buffer, &desc);
    void* memory = nullptr;
    if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                             -1, nullptr, &memory) != 0) {
        AHardwareBuffer_release(buffer);
        return 1;
    }
    auto* pixels = static_cast<unsigned char*>(memory);
    for (uint32_t y = 0; y < desc.height; ++y) {
        for (uint32_t x = 0; x < desc.width; ++x) {
            auto* pixel = pixels + (size_t(y) * desc.stride + x) * 4;
            pixel[0] = 18; pixel[1] = 22; pixel[2] = 30; pixel[3] = 255;
        }
    }
    int inputFence = -1;
    if (AHardwareBuffer_unlock(buffer, &inputFence) != 0) {
        if (inputFence >= 0) close(inputFence);
        AHardwareBuffer_release(buffer);
        return 1;
    }

    bool ok = false;
    try {
        sf_imgui_renderer::Options options;
        options.contextCount = 1;
        if (sf_imgui_renderer::start(drawFrame, options)) {
            int outputFence = -1;
            const auto result = sf_imgui_renderer::renderBuffer(
                buffer, sf_buffer::describe(buffer), inputFence, &outputFence);
            if (inputFence >= 0) close(inputFence);
            inputFence = -1;
            if (result == sf_buffer::BufferResult::Complete ||
                result == sf_buffer::BufferResult::Submitted) {
                ok = writePpm(argc > 1 ? argv[1] : "sf_draw.ppm", buffer, outputFence);
            } else {
                if (outputFence >= 0) close(outputFence);
                std::fprintf(stderr, "Rendering did not produce a completed frame (%d)\n",
                             static_cast<int>(result));
            }
        } else {
            std::fprintf(stderr, "Renderer startup failed; check logcat -s sf_draw\n");
        }
        sf_imgui_renderer::stop();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        // This demo is about to exit. Avoid unwinding through a joinable worker
        // or releasing a buffer whose completion could not be established.
        _exit(1);
    }
    if (inputFence >= 0) close(inputFence);
    AHardwareBuffer_release(buffer);
    if (ok) std::puts("Rendered sf_draw buffer successfully");
    return ok ? 0 : 1;
}
