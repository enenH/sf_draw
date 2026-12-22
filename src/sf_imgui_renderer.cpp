#include "sf_draw/sf_imgui_renderer.h"
#include "sf_render_context_slots.h"
#include "sf_fence_sync.h"
#include "sf_context_chain.h"
#include "sf_import_cache.h"
#include "sf_draw/sf_display_geometry.h"
#include "sf_imgui_backend_pool.h"

#include "sf_draw/canvas.h"
#include "log.h"
#include "gpu_tex.h"
#include "sf_draw/tex.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace sf_imgui_renderer {
namespace {

static_assert(kRenderShareGroupCount == sf_imgui_backend_pool::kGroupCount);
static_assert(kRenderContextCount % kRenderShareGroupCount == 0);

using BufferResult = sf_buffer::BufferResult;

using GetNativeClientBuffer = PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC;
using CreateImage = PFNEGLCREATEIMAGEKHRPROC;
using DestroyImage = PFNEGLDESTROYIMAGEKHRPROC;
using ImageTargetTexture = PFNGLEGLIMAGETARGETTEXTURE2DOESPROC;

struct ImportedBuffer {
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    std::array<GLuint, kRenderShareGroupCount> textures{};
    std::array<GLuint, kRenderContextCount> framebuffers{};
};

sf_import_cache::Cache<ImportedBuffer> gImportedBuffers;
void clearImportedBuffers() noexcept;

struct RendererState {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable complete;
    std::thread thread;
    bool running = false;
    bool initialized = false;
    bool initializationOk = false;
    bool requestPending = false;
    bool importMaintenance = false;
    uint64_t requestId = 0;
    uint64_t completedId = 0;
    BufferResult completedResult = BufferResult::Unchanged;
    int inputFenceFd = -1;
    int completedFenceFd = -1;
    bool allowAsync = false;
    AHardwareBuffer* buffer = nullptr;
    sf_buffer::BufferInfo info{};
    FrameCallback callback = nullptr;
};

RendererState gState;
Options gOptions;
std::string gFontPath;
// Hold through response consumption, not merely through worker dequeue. This
// binds a completion fd to exactly one caller and keeps borrowed input alive.
std::mutex gRequestMutex;
// start/stop are not callable from a frame callback on the renderer thread.
std::mutex gLifecycleMutex;
sf_fence_sync::FenceSync gFenceSync;

struct RenderContext {
    EGLContext context = EGL_NO_CONTEXT;
    GLuint intermediateFramebuffer = 0;
    GLuint compositeVao = 0;
};

struct RenderShareGroup {
    sf_context_chain::Chain chain;
    GLuint intermediateTexture = 0;
    int intermediateWidth = 0;
    int intermediateHeight = 0;
    GLuint compositeProgram = 0;
    GLuint compositeVertexShader = 0;
    GLuint compositeFragmentShader = 0;
    GLint compositeTextureLocation = -1;
    GLint compositeRotationLocation = -1;
};

EGLDisplay gDisplay = EGL_NO_DISPLAY;
std::array<RenderContext, kRenderContextCount> gContexts{};
std::array<RenderShareGroup, kRenderShareGroupCount> gShareGroups{};
size_t gActiveContextCount = 0;
size_t gCurrentContext = kRenderContextCount;
size_t gNextContext = 0;
bool gGraphicsHealthy = false;
std::atomic<bool> gTerminalCleanupFailure{false};
EGLSurface gPbuffer = EGL_NO_SURFACE;
GetNativeClientBuffer gGetNativeClientBuffer = nullptr;
CreateImage gCreateImage = nullptr;
DestroyImage gDestroyImage = nullptr;
ImageTargetTexture gImageTargetTexture = nullptr;
bool gImGuiInitialized = false;

std::mutex gDisplayTransformMutex;
sf_display_geometry::DisplayTransform gDisplayTransform;
using FrameGeometry = sf_display_geometry::FrameGeometry;

size_t currentShareGroup() noexcept {
    return gCurrentContext / kContextsPerShareGroup;
}

RenderShareGroup& currentShared() noexcept {
    return gShareGroups[currentShareGroup()];
}

bool makeContextCurrent(size_t index) noexcept {
    if (index >= gActiveContextCount ||
        gContexts[index].context == EGL_NO_CONTEXT ||
        gDisplay == EGL_NO_DISPLAY || gPbuffer == EGL_NO_SURFACE)
        return false;
    if (eglMakeCurrent(gDisplay, gPbuffer, gPbuffer,
                       gContexts[index].context) != EGL_TRUE) {
        LOGE("SF ImGui: context %zu binding failed: 0x%x", index,
             eglGetError());
        gGraphicsHealthy = false;
        return false;
    }
    gCurrentContext = index;
    if (!gpu_tex::selectContextGroup(
            static_cast<unsigned>(currentShareGroup()))) {
        gGraphicsHealthy = false;
        return false;
    }
    return true;
}

bool hasOwnedCurrentContext() noexcept {
    return gCurrentContext < gActiveContextCount &&
           gContexts[gCurrentContext].context != EGL_NO_CONTEXT &&
           eglGetCurrentContext() == gContexts[gCurrentContext].context;
}

bool findCleanupContext() noexcept {
    if (hasOwnedCurrentContext())
        return true;
    for (size_t index = 0; index < gActiveContextCount; ++index)
        if (makeContextCurrent(index))
            return true;
    return false;
}

class ContextTransaction {
public:
    ContextTransaction() noexcept
        : group_(currentShareGroup()),
          active_(gShareGroups[group_].chain.begin()) {
        if (!active_)
            gGraphicsHealthy = false;
    }
    ~ContextTransaction() { if (active_) finish(); }
    bool valid() const noexcept { return active_; }
    bool finish() noexcept {
        if (!active_)
            return false;
        active_ = false;
        if (gShareGroups[group_].chain.end())
            return true;
        gGraphicsHealthy = false;
        return false;
    }
private:
    size_t group_;
    bool active_ = false;
};

bool drainShareGroups() noexcept {
    const size_t restore = gCurrentContext;
    bool complete = true;
    for (size_t group = 0; group < gShareGroups.size(); ++group) {
        const size_t first = group * kContextsPerShareGroup;
        if (gContexts[first].context == EGL_NO_CONTEXT)
            continue; // Partial startup never submitted work in this group.
        if (!makeContextCurrent(first) || !gShareGroups[group].chain.drain())
            complete = false;
    }
    if (restore < gActiveContextCount && !makeContextCurrent(restore))
        complete = false;
    return complete;
}

double monotonicSeconds() {
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

bool chooseConfig(EGLConfig& config) {
    const EGLint attributes[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLint count = 0;
    return eglChooseConfig(gDisplay, attributes, &config, 1, &count) ==
               EGL_TRUE &&
           count == 1;
}

GLuint compileShader(GLenum type, const char* source, const char* label) {
    const GLuint shader = glCreateShader(type);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        char detail[1024]{};
        glGetShaderInfoLog(shader, sizeof(detail), nullptr, detail);
        LOGE("SF ImGui: %s compile failed: %s", label, detail);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool createCompositeProgram() {
    auto& shared = currentShared();
    static const char* vertexSource = R"glsl(#version 300 es
precision highp float;
void main() {
    vec2 positions[3] = vec2[3](
        vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);
}
)glsl";
    /* AHB row zero is the physical top, whereas gl_FragCoord starts at the
     * bottom. Original attribution: UI/GraphicsOpenGL.cpp (see EXTRACTION.md). */
    static const char* fragmentSource = R"glsl(#version 300 es
precision highp float;
precision highp int;
uniform sampler2D Texture;
uniform int Rotation;
layout (location = 0) out vec4 OutColor;
void main() {
    ivec2 physical = ivec2(gl_FragCoord.xy);
    ivec2 size = textureSize(Texture, 0);
    ivec2 sourcePixel;
    if (Rotation == 1)
        sourcePixel = ivec2(physical.y, physical.x);
    else if (Rotation == 2)
        sourcePixel = ivec2(size.x - 1 - physical.x, physical.y);
    else if (Rotation == 3)
        sourcePixel = ivec2(size.x - 1 - physical.y,
                            size.y - 1 - physical.x);
    else
        sourcePixel = ivec2(physical.x, size.y - 1 - physical.y);
    OutColor = texelFetch(Texture, sourcePixel, 0);
}
)glsl";

    shared.compositeVertexShader = compileShader(
        GL_VERTEX_SHADER, vertexSource, "rotation vertex shader");
    shared.compositeFragmentShader = compileShader(
        GL_FRAGMENT_SHADER, fragmentSource, "rotation fragment shader");
    if (!shared.compositeVertexShader || !shared.compositeFragmentShader)
        return false;
    shared.compositeProgram = glCreateProgram();
    glAttachShader(shared.compositeProgram, shared.compositeVertexShader);
    glAttachShader(shared.compositeProgram, shared.compositeFragmentShader);
    glLinkProgram(shared.compositeProgram);
    GLint linked = GL_FALSE;
    glGetProgramiv(shared.compositeProgram, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char detail[1024]{};
        glGetProgramInfoLog(shared.compositeProgram, sizeof(detail), nullptr, detail);
        LOGE("SF ImGui: rotation program link failed: %s", detail);
        return false;
    }
    shared.compositeTextureLocation = glGetUniformLocation(shared.compositeProgram,
                                                     "Texture");
    shared.compositeRotationLocation = glGetUniformLocation(shared.compositeProgram,
                                                      "Rotation");
    return shared.compositeTextureLocation >= 0 &&
           shared.compositeRotationLocation >= 0;
}

void destroyRotationResources() {
    const size_t restore = gCurrentContext;
    for (size_t index = 0; index < gActiveContextCount; ++index) {
        auto& context = gContexts[index];
        if ((!context.intermediateFramebuffer && !context.compositeVao) ||
            !makeContextCurrent(index))
            continue;
        if (context.intermediateFramebuffer)
            glDeleteFramebuffers(1, &context.intermediateFramebuffer);
        if (context.compositeVao)
            glDeleteVertexArrays(1, &context.compositeVao);
        context.intermediateFramebuffer = 0;
        context.compositeVao = 0;
    }
    for (size_t group = 0; group < gShareGroups.size(); ++group) {
        if (!makeContextCurrent(group * kContextsPerShareGroup))
            continue;
        auto& shared = gShareGroups[group];
        if (shared.intermediateTexture)
            glDeleteTextures(1, &shared.intermediateTexture);
        if (shared.compositeProgram)
            glDeleteProgram(shared.compositeProgram);
        if (shared.compositeVertexShader)
            glDeleteShader(shared.compositeVertexShader);
        if (shared.compositeFragmentShader)
            glDeleteShader(shared.compositeFragmentShader);
        shared.intermediateTexture = 0;
        shared.intermediateWidth = shared.intermediateHeight = 0;
        shared.compositeProgram = 0;
        shared.compositeVertexShader = shared.compositeFragmentShader = 0;
        shared.compositeTextureLocation = shared.compositeRotationLocation = -1;
    }
    if (!makeContextCurrent(restore))
        findCleanupContext();
}

bool ensureIntermediateTarget(int width, int height) {
    auto& shared = currentShared();
    if (width <= 0 || height <= 0)
        return false;
    if (!shared.intermediateTexture)
        glGenTextures(1, &shared.intermediateTexture);
    glBindTexture(GL_TEXTURE_2D, shared.intermediateTexture);
    if (shared.intermediateWidth != width || shared.intermediateHeight != height) {
        // drawBuffer drained the preceding transaction before begin(). Keep
        // the same shared texture object so other contexts' FBO attachments
        // cannot retain an old fullscreen texture until their next rotation.
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        if (glGetError() != GL_NO_ERROR)
            return false;
        shared.intermediateWidth = width;
        shared.intermediateHeight = height;
    }
    auto& framebuffer = gContexts[gCurrentContext].intermediateFramebuffer;
    if (!framebuffer)
        glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    // Reattach after the inter-context wait to make shared storage changes
    // visible to this context, including a resize done in another context.
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, shared.intermediateTexture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
        GL_FRAMEBUFFER_COMPLETE) {
        LOGE("SF ImGui: intermediate framebuffer is incomplete");
        return false;
    }
    return glGetError() == GL_NO_ERROR;
}

bool compositeToBuffer(GLuint framebuffer, int bufferWidth, int bufferHeight,
                       int rotation) {
    auto& shared = currentShared();
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, bufferWidth, bufferHeight);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA,
                        GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(shared.compositeProgram);
    glUniform1i(shared.compositeTextureLocation, 0);
    glUniform1i(shared.compositeRotationLocation, rotation & 3);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, shared.intermediateTexture);
    auto& vao = gContexts[gCurrentContext].compositeVao;
    if (!vao)
        glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    return glGetError() == GL_NO_ERROR;
}

void applyStyle() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 7.0f;
    style.FrameRounding = 5.0f;
    style.GrabRounding = 5.0f;
    style.TabRounding = 5.0f;
    style.ScrollbarRounding = 5.0f;
    style.WindowPadding = ImVec2(14.0f, 14.0f);
    style.FramePadding = ImVec2(10.0f, 7.0f);
    style.ItemSpacing = ImVec2(8.0f, 7.0f);
    style.WindowBorderSize = 1.0f;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.10f, 0.10f, 0.12f, 0.90f);
}

bool loadFonts(ImGuiIO& io) {
    // Return a failed startup for bad font data in Debug too. Other rendering
    // assertions stay enabled. There is exactly one font load, with no fallback.
    struct RestoreAssert {
        bool& setting;
        bool previous;
        ~RestoreAssert() { setting = previous; }
    } restore{io.ConfigErrorRecoveryEnableAssert, io.ConfigErrorRecoveryEnableAssert};
    io.ConfigErrorRecoveryEnableAssert = false;

    ImFontConfig fontConfig;
    fontConfig.Flags |= ImFontFlags_NoLoadError;
    fontConfig.SizePixels = gOptions.fontSize;
    // Android's zh-Hans entry uses collection index 2; panel/locale fallback
    // selection must not silently replace the requested typeface.
    fontConfig.FontNo = gFontPath == kSystemFontPath ? 2 : 0;
    if (!io.Fonts->AddFontFromFileTTF(gFontPath.c_str(), gOptions.fontSize, &fontConfig)) {
        LOGE("SF ImGui: FreeType failed to load %s (face=%d); no fallback",
             gFontPath.c_str(), fontConfig.FontNo);
        return false;
    }
    LOGI("SF ImGui: FreeType font=%s face=%d", gFontPath.c_str(), fontConfig.FontNo);
    return true;
}

bool initializeGraphics() {
    gGraphicsHealthy = true;
    gActiveContextCount = gOptions.contextCount != 0
        ? gOptions.contextCount : sf_render_context_slots::detect();
    gNextContext = 0;
    if (!gpu_tex::configureContextGroups(kRenderShareGroupCount)) {
        LOGE("SF ImGui: texture share-group configuration failed");
        return false;
    }
    gDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (gDisplay == EGL_NO_DISPLAY ||
        eglInitialize(gDisplay, nullptr, nullptr) != EGL_TRUE) {
        LOGE("SF ImGui: EGL display initialization failed: 0x%x", eglGetError());
        return false;
    }

    EGLConfig config = nullptr;
    if (!chooseConfig(config)) {
        LOGE("SF ImGui: no ES3 pbuffer config: 0x%x", eglGetError());
        return false;
    }
    const EGLint contextAttributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE,
    };
    const EGLint pbufferAttributes[] = {
        EGL_WIDTH, 1,
        EGL_HEIGHT, 1,
        EGL_NONE,
    };
    gPbuffer = eglCreatePbufferSurface(gDisplay, config, pbufferAttributes);
    if (gPbuffer == EGL_NO_SURFACE) {
        LOGE("SF ImGui: private EGL pbuffer creation failed: 0x%x", eglGetError());
        return false;
    }
    for (size_t index = 0; index < gActiveContextCount; ++index) {
        const size_t first = (index / kContextsPerShareGroup) *
                             kContextsPerShareGroup;
        const EGLContext share = index == first
            ? EGL_NO_CONTEXT : gContexts[first].context;
        gContexts[index].context = eglCreateContext(
            gDisplay, config, share, contextAttributes);
        if (gContexts[index].context == EGL_NO_CONTEXT ||
            !makeContextCurrent(index)) {
            LOGE("SF ImGui: context pool initialization failed at %zu/%zu: 0x%x",
                 index, gActiveContextCount, eglGetError());
            return false;
        }
    }
    if (!makeContextCurrent(0))
        return false;

    gGetNativeClientBuffer = reinterpret_cast<GetNativeClientBuffer>(
        eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    gCreateImage = reinterpret_cast<CreateImage>(
        eglGetProcAddress("eglCreateImageKHR"));
    gDestroyImage = reinterpret_cast<DestroyImage>(
        eglGetProcAddress("eglDestroyImageKHR"));
    gImageTargetTexture = reinterpret_cast<ImageTargetTexture>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!gGetNativeClientBuffer || !gCreateImage || !gDestroyImage ||
        !gImageTargetTexture) {
        LOGE("SF ImGui: required AHardwareBuffer EGL extensions are missing");
        return false;
    }

    gFenceSync.initialize(gDisplay);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    gImGuiInitialized = true;
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.MouseDrawCursor = false;
    io.ConfigFlags = ImGuiConfigFlags_NoMouseCursorChange;
    io.ConfigInputTrickleEventQueue = true;
    applyStyle();
    if (!loadFonts(io))
        return false;
    for (size_t group = 0; group < gShareGroups.size(); ++group) {
        if (!makeContextCurrent(group * kContextsPerShareGroup))
            return false;
        ContextTransaction startup;
        if (!startup.valid() ||
            !sf_imgui_backend_pool::initializeGroup(group, "#version 300 es")) {
            LOGE("SF ImGui: group %zu backend initialization failed", group);
            return false;
        }
        if (!createCompositeProgram()) {
            LOGE("SF ImGui: group %zu composite initialization failed", group);
            return false;
        }
        if (!startup.finish()) {
            LOGE("SF ImGui: group %zu initialization fence failed", group);
            return false;
        }
    }
    LOGI("SF ImGui: %zu EGL contexts in %zu share groups ready",
         gActiveContextCount, gShareGroups.size());
    return true;
}

void shutdownGraphics() {
    gGraphicsHealthy = false;
    // Only this worker has ever made a private context current. A partial
    // startup must never delete GL names using a caller/SurfaceFlinger context.
    const bool haveContext = findCleanupContext();
    const bool drained = haveContext && drainShareGroups();
    if (drained) {
        clearImportedBuffers();
        destroyRotationResources();
    } else if (haveContext) {
        LOGW("SF ImGui: context chain did not drain; disposing the private share groups");
    }
    tex::releaseAll();
    if (drained) {
        for (size_t group = 0; group < gShareGroups.size(); ++group) {
            if (gContexts[group * kContextsPerShareGroup].context == EGL_NO_CONTEXT)
                continue;
            if (!makeContextCurrent(group * kContextsPerShareGroup) ||
                !sf_imgui_backend_pool::shutdownGroup(group))
                gTerminalCleanupFailure = true;
        }
    }
    // Once initialized, an owned context remains current even when binding a
    // different pool member fails. Preserve CPU backend state only if the EGL
    // implementation has lost every context; issuing GL deletes is unsafe then.
    if (sf_imgui_backend_pool::hasInitializedGroups()) {
        gTerminalCleanupFailure = true;
        LOGE("SF ImGui: backend cleanup could not be confirmed; this renderer session cannot restart");
    }
    if (gImGuiInitialized && !sf_imgui_backend_pool::hasInitializedGroups() &&
        ImGui::GetCurrentContext() != nullptr) {
        ImGui::DestroyContext();
        gImGuiInitialized = false;
    }
    if (drained) {
        for (size_t group = 0; group < gShareGroups.size(); ++group)
            if (makeContextCurrent(group * kContextsPerShareGroup))
                gShareGroups[group].chain.reset();
    }
    if (gDisplay != EGL_NO_DISPLAY &&
        eglMakeCurrent(gDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT) != EGL_TRUE) {
        // Dedicated renderer thread: release its EGL TLS binding only. This
        // never terminates the host's EGLDisplay or other SF threads' state.
        if (eglReleaseThread() != EGL_TRUE) {
            gTerminalCleanupFailure = true;
            LOGE("SF ImGui: failed to release renderer EGL binding");
            return;
        }
    }
    gCurrentContext = kRenderContextCount;
    bool contextsDestroyed = true;
    if (gDisplay != EGL_NO_DISPLAY) {
        for (auto& context : gContexts) {
            if (context.context == EGL_NO_CONTEXT)
                continue;
            if (eglDestroyContext(gDisplay, context.context) == EGL_TRUE)
                context = {};
            else
                contextsDestroyed = false;
        }
    }
    if (!contextsDestroyed) {
        gTerminalCleanupFailure = true;
        LOGE("SF ImGui: context destruction failed; retaining remaining handles and buffer pins");
        return;
    }
    gContexts = {};
    gActiveContextCount = 0;
    gNextContext = 0;
    for (auto& shared : gShareGroups)
        shared.chain.abandon();
    gpu_tex::invalidateAll();
    // Any context-local containers that could not be explicitly deleted are
    // gone with their context. Release the remaining image/AHB metadata now.
    clearImportedBuffers();
    if (gPbuffer != EGL_NO_SURFACE && gDisplay != EGL_NO_DISPLAY &&
        eglDestroySurface(gDisplay, gPbuffer) != EGL_TRUE) {
        gTerminalCleanupFailure = true;
        LOGE("SF ImGui: pbuffer destruction failed; retaining its handle");
        return;
    }
    // eglGetDisplay(EGL_DEFAULT_DISPLAY) is shared with the host process.
    // Never terminate SurfaceFlinger\'s display when a renderer session ends.
    gPbuffer = EGL_NO_SURFACE;
    gDisplay = EGL_NO_DISPLAY;
    gGetNativeClientBuffer = nullptr;
    gCreateImage = nullptr;
    gDestroyImage = nullptr;
    gImageTargetTexture = nullptr;
    gFenceSync = {};
    for (auto& shared : gShareGroups) {
        shared.intermediateTexture = 0;
        shared.intermediateWidth = shared.intermediateHeight = 0;
        shared.compositeProgram = shared.compositeVertexShader = shared.compositeFragmentShader = 0;
        shared.compositeTextureLocation = shared.compositeRotationLocation = -1;
    }
}

bool importBuffer(AHardwareBuffer* buffer, ImportedBuffer& imported) noexcept {
    EGLClientBuffer client = gGetNativeClientBuffer(buffer);
    if (!client)
        return false;
    const EGLint imageAttributes[] = {
        EGL_IMAGE_PRESERVED_KHR, EGL_TRUE,
        EGL_NONE,
    };
    imported.image = gCreateImage(gDisplay, EGL_NO_CONTEXT,
                                  EGL_NATIVE_BUFFER_ANDROID, client,
                                  imageAttributes);
    return imported.image != EGL_NO_IMAGE_KHR;
}

GLuint importedFramebuffer(ImportedBuffer& imported) noexcept {
    auto& texture = imported.textures[currentShareGroup()];
    // Preserve the producer's pixels through a texture-backed attachment.
    // Mali-G720 r44p1 loses the background on the renderbuffer import path
    // despite EGL_IMAGE_PRESERVED_KHR. Do not redefine this shared storage
    // with glTexImage2D/glTexStorage2D or fall back to that destructive path.
    if (!texture) {
        glGenTextures(1, &texture);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        gImageTargetTexture(
            GL_TEXTURE_2D,
            reinterpret_cast<GLeglImageOES>(imported.image));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (!texture || glGetError() != GL_NO_ERROR) {
            if (texture)
                glDeleteTextures(1, &texture);
            texture = 0;
            return 0;
        }
    }
    auto& framebuffer = imported.framebuffers[gCurrentContext];
    if (!framebuffer)
        glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, texture, 0);
    const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                          GL_FRAMEBUFFER_COMPLETE;
    return glGetError() == GL_NO_ERROR && complete ? framebuffer : 0;
}

void releaseImported(ImportedBuffer& imported) noexcept {
    const size_t restore = gCurrentContext;
    for (size_t index = 0; index < gActiveContextCount; ++index) {
        auto& framebuffer = imported.framebuffers[index];
        if (framebuffer && makeContextCurrent(index)) {
            glDeleteFramebuffers(1, &framebuffer);
            framebuffer = 0;
        }
    }
    for (size_t group = 0; group < gShareGroups.size(); ++group) {
        if (imported.textures[group] &&
            makeContextCurrent(group * kContextsPerShareGroup)) {
            glDeleteTextures(1, &imported.textures[group]);
            imported.textures[group] = 0;
        }
    }
    if (restore < gActiveContextCount && !makeContextCurrent(restore))
        findCleanupContext();
    if (imported.image != EGL_NO_IMAGE_KHR && gDestroyImage)
        gDestroyImage(gDisplay, imported.image);
    imported = {};
}

void clearImportedBuffers() noexcept {
    gImportedBuffers.clear(releaseImported);
}

FrameGeometry resolveGeometry(const sf_buffer::BufferInfo& info) {
    std::lock_guard<std::mutex> guard(gDisplayTransformMutex);
    return sf_display_geometry::resolve(gDisplayTransform,
        static_cast<int>(info.width), static_cast<int>(info.height),
        info.transformHint);
}

BufferResult drawBufferInContext(AHardwareBuffer* buffer,
                        const sf_buffer::BufferInfo& info,
                        int inputFenceFd, bool allowAsync, int& outputFenceFd,
                        FrameCallback callback, double& previousTime,
                        const FrameGeometry& geometry) noexcept {
    bool targetWriteStarted = false;
    try {
        // The wait belongs to THIS context, before import/read/modify of the AHB.
        if (!gFenceSync.waitInput(inputFenceFd)) {
            LOGW("SF ImGui: input fence failed/timeout (errno=%d)", errno);
            return BufferResult::Unchanged;
        }
        gpu_tex::flushPending();
        const auto imported = gImportedBuffers.acquire(buffer, info, importBuffer);
        if (!imported.resource || glGetError() != GL_NO_ERROR) {
            if (imported.importFailed) {
                LOGE("SF ImGui: AHardwareBuffer import failed (%ux%u fmt=%u usage=0x%llx egl=0x%x)",
                     info.width, info.height, info.format,
                     static_cast<unsigned long long>(info.usage), eglGetError());
            }
            return BufferResult::Unchanged;
        }

        const GLuint framebuffer = importedFramebuffer(*imported.resource);
        if (!framebuffer)
            return BufferResult::Unchanged;
        static int lastBufferWidth = 0;
        static int lastBufferHeight = 0;
        static int lastLogicalWidth = 0;
        static int lastLogicalHeight = 0;
        static int lastRotation = -1;
        static int lastBufferRotation = -1;
        static int lastHint = -2;
        if (lastBufferWidth != static_cast<int>(info.width) ||
            lastBufferHeight != static_cast<int>(info.height) ||
            lastLogicalWidth != geometry.logicalWidth ||
            lastLogicalHeight != geometry.logicalHeight ||
            lastRotation != geometry.touchRotation ||
            lastBufferRotation != geometry.bufferRotation ||
            lastHint != info.transformHint) {
            LOGD("SF ImGui geometry: buffer=%ux%u logical=%dx%d touchRotation=%d bufferRotation=%d hint=%d",
                 info.width, info.height, geometry.logicalWidth,
                 geometry.logicalHeight, geometry.touchRotation,
                 geometry.bufferRotation, info.transformHint);
            lastBufferWidth = static_cast<int>(info.width);
            lastBufferHeight = static_cast<int>(info.height);
            lastLogicalWidth = geometry.logicalWidth;
            lastLogicalHeight = geometry.logicalHeight;
            lastRotation = geometry.touchRotation;
            lastBufferRotation = geometry.bufferRotation;
            lastHint = info.transformHint;
        }
        if (!ensureIntermediateTarget(geometry.logicalWidth,
                                      geometry.logicalHeight)) {
            return BufferResult::Unchanged;
        }
        glBindFramebuffer(GL_FRAMEBUFFER,
                          gContexts[gCurrentContext].intermediateFramebuffer);
        glViewport(0, 0, geometry.logicalWidth, geometry.logicalHeight);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (!sf_imgui_backend_pool::newFrame(currentShareGroup())) {
            gGraphicsHealthy = false;
            return BufferResult::Unchanged;
        }

        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(static_cast<float>(geometry.logicalWidth),
                                static_cast<float>(geometry.logicalHeight));
        const double now = monotonicSeconds();
        io.DeltaTime = static_cast<float>(
            std::clamp(now - previousTime, 1.0 / 1000.0, 0.25));
        previousTime = now;

        if (gOptions.prepareFrame)
            gOptions.prepareFrame();
        ImGui::NewFrame();
        Canvas canvas;
        canvas.beginFrame(geometry.logicalWidth, geometry.logicalHeight);
        callback(canvas, geometry.logicalWidth, geometry.logicalHeight,
                 geometry.touchRotation);
        canvas.endFrame();
        ImGui::Render();

        ImDrawData* data = ImGui::GetDrawData();
        if (!data || data->TotalVtxCount == 0)
            return BufferResult::Unchanged;
        if (!sf_imgui_backend_pool::renderDrawData(data)) {
            gGraphicsHealthy = false;
            LOGW("SF ImGui: backend rendering failed; leaving target untouched");
            return BufferResult::Unchanged;
        }
        if (glGetError() != GL_NO_ERROR) {
            LOGW("SF ImGui: intermediate rendering failed; leaving target untouched");
            return BufferResult::Unchanged;
        }

        // From here onward even a GL error requires an output fence or a
        // confirmed CPU completion. It must never become Unchanged.
        targetWriteStarted = true;
        if (!compositeToBuffer(framebuffer,
                               static_cast<int>(info.width),
                               static_cast<int>(info.height), geometry.bufferRotation)) {
            LOGW("SF ImGui: composite reported a GL error; synchronizing writes");
        }
        return gFenceSync.complete(allowAsync, outputFenceFd);
    } catch (...) {
        // A callback may leave an incomplete ImGui frame. Stop accepting frames
        // until the host shuts this session down instead of reusing that state.
        gGraphicsHealthy = false;
        LOGE("SF ImGui: frame exception (target write started=%d)",
             targetWriteStarted ? 1 : 0);
        return targetWriteStarted
            ? gFenceSync.complete(allowAsync, outputFenceFd)
            : BufferResult::Unchanged;
    }
}

BufferResult drawBuffer(AHardwareBuffer* buffer,
                        const sf_buffer::BufferInfo& info,
                        int inputFenceFd, bool allowAsync, int& outputFenceFd,
                        FrameCallback callback, double& previousTime) noexcept {
    outputFenceFd = -1;
    if (!gGraphicsHealthy || !buffer || !callback ||
        info.width == 0 || info.height == 0)
        return BufferResult::Unchanged;
    const size_t index = gNextContext;
    if (!makeContextCurrent(index))
        return BufferResult::Unchanged;
    const FrameGeometry geometry = resolveGeometry(info);
    auto& shared = currentShared();
    if (shared.intermediateWidth != geometry.logicalWidth ||
        shared.intermediateHeight != geometry.logicalHeight) {
        // Resize can redefine storage still read by the preceding context.
        // Drain BEFORE beginning a new transaction or uploading any textures.
        if (!shared.chain.drain()) {
            gGraphicsHealthy = false;
            return BufferResult::Unchanged;
        }
    }
    ContextTransaction frame;
    if (!frame.valid())
        return BufferResult::Unchanged;
    gNextContext = (index + 1) % gActiveContextCount;
    const BufferResult result = drawBufferInContext(buffer, info, inputFenceFd,
        allowAsync, outputFenceFd, callback, previousTime, geometry);
    // Includes Unchanged after intermediate clear, texture upload or callback
    // failure. Keep any target output fence/result even if this chain fails:
    // it still owns the already accepted target write handoff.
    frame.finish();
    return result;
}

void rendererThread() noexcept {
    pthread_setname_np(pthread_self(), "sf-draw-render");
    bool initialized = false;
    try {
        initialized = initializeGraphics();
    } catch (...) {
        initialized = false;
    }
    {
        std::lock_guard<std::mutex> guard(gState.mutex);
        gState.initialized = true;
        gState.initializationOk = initialized;
        if (!initialized)
            gState.running = false;
    }
    gState.complete.notify_all();
    if (!initialized) {
        shutdownGraphics();
        return;
    }

    double previousTime = monotonicSeconds();
    for (;;) {
        AHardwareBuffer* buffer = nullptr;
        sf_buffer::BufferInfo info{};
        FrameCallback callback = nullptr;
        uint64_t requestId = 0;
        int inputFenceFd = -1;
        bool allowAsync = false;
        {
            std::unique_lock<std::mutex> lock(gState.mutex);
            gState.wake.wait(lock, [] {
                return !gState.running || gState.requestPending;
            });
            if (!gState.running && !gState.requestPending)
                break;
            buffer = gState.buffer;
            info = gState.info;
            callback = gState.callback;
            requestId = gState.requestId;
            inputFenceFd = gState.inputFenceFd;
            allowAsync = gState.allowAsync;
            gState.buffer = nullptr;
            gState.inputFenceFd = -1;
            gState.requestPending = false;
        }

        int outputFenceFd = -1;
        const BufferResult result = drawBuffer(buffer, info, inputFenceFd,
            allowAsync, outputFenceFd, callback, previousTime);
        AHardwareBuffer_release(buffer);
        {
            std::lock_guard<std::mutex> guard(gState.mutex);
            gState.completedResult = result;
            gState.completedFenceFd = outputFenceFd;
            gState.completedId = requestId;
            gState.importMaintenance = gImportedBuffers.hasRetired();
            if (result == BufferResult::Failed || !gGraphicsHealthy)
                gState.initializationOk = false;
        }
        gState.complete.notify_all();
        // Driver unmap/runtime-PM work can block even for a completed image.
        // Publish first, then reclaim on this context. New queue calls bypass
        // while reclaiming; they must not queue up behind a slow destructor.
        if (gImportedBuffers.hasRetired()) {
            if (gGraphicsHealthy && drainShareGroups())
                gImportedBuffers.collectRetired(releaseImported);
            else
                gGraphicsHealthy = false;
            std::lock_guard<std::mutex> guard(gState.mutex);
            gState.importMaintenance = false;
            if (!gGraphicsHealthy)
                gState.initializationOk = false;
        }
    }
    shutdownGraphics();
}

} // namespace

bool start(FrameCallback callback, const Options& options) {
    if (!callback || options.contextCount > kRenderContextCount ||
        !std::isfinite(options.fontSize) || options.fontSize <= 0.0f ||
        options.fontSize > 512.0f)
        return false;
    std::lock_guard<std::mutex> lifecycle(gLifecycleMutex);
    if (gTerminalCleanupFailure) {
        LOGE("SF ImGui: refusing restart after incomplete cleanup in this renderer session");
        return false;
    }
    // Do not reset result slots until an old request consumed its response.
    std::lock_guard<std::mutex> request(gRequestMutex);
    std::thread finishedThread;
    {
        std::lock_guard<std::mutex> guard(gState.mutex);
        if (gState.running)
            return false;
        if (gState.thread.joinable())
            finishedThread = std::move(gState.thread);
    }
    if (finishedThread.joinable())
        finishedThread.join();
    if (gTerminalCleanupFailure) {
        LOGE("SF ImGui: preceding renderer cleanup prevents restart in this generation");
        return false;
    }

    std::unique_lock<std::mutex> lock(gState.mutex);
    gFontPath = options.fontPath ? options.fontPath : kSystemFontPath;
    gOptions = options;
    gOptions.fontPath = nullptr; // The worker uses the owned string above.
    gState.initialized = false;
    gState.initializationOk = false;
    gState.requestPending = false;
    gState.importMaintenance = false;
    gState.requestId = 0;
    gState.completedId = 0;
    gState.completedResult = BufferResult::Unchanged;
    gState.inputFenceFd = -1;
    gState.completedFenceFd = -1;
    gState.allowAsync = false;
    gState.buffer = nullptr;
    gState.info = {};
    gState.callback = callback;
    gState.running = true;
    try {
        gState.thread = std::thread(rendererThread);
    } catch (...) {
        gState.running = false;
        gState.initialized = true;
        gState.initializationOk = false;
        return false;
    }
    gState.complete.wait(lock, [] { return gState.initialized; });
    return gState.initializationOk;
}

void stop() {
    std::lock_guard<std::mutex> lifecycle(gLifecycleMutex);
    std::thread renderer;
    {
        std::lock_guard<std::mutex> guard(gState.mutex);
        gState.running = false;
        if (gState.thread.joinable())
            renderer = std::move(gState.thread);
    }
    gState.wake.notify_all();
    gState.complete.notify_all();
    // Accepted requests are drained by the worker even after running=false.
    // Never detach a worker that still owns an imported buffer or borrowed fd.
    if (renderer.joinable())
        renderer.join();
    if (gTerminalCleanupFailure)
        throw std::runtime_error("SF renderer cleanup incomplete; retained private context/backend resources");
}

void setDisplayTransform(int logicalWidth, int logicalHeight, int rotation,
                         int installOrientation) {
    std::lock_guard<std::mutex> guard(gDisplayTransformMutex);
    gDisplayTransform = {logicalWidth, logicalHeight, rotation & 3,
                         installOrientation & 3};
}

sf_buffer::BufferResult renderBuffer(
    AHardwareBuffer* buffer, const sf_buffer::BufferInfo& info,
    int inputFenceFd, int* outputFenceFd) {
    if (outputFenceFd)
        *outputFenceFd = -1;
    if (!buffer || inputFenceFd < -1)
        return BufferResult::Unchanged;

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buffer, &desc);
    if (desc.layers != 1 || desc.width == 0 || desc.height == 0 ||
        desc.width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        desc.height > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        (desc.usage & AHARDWAREBUFFER_USAGE_PROTECTED_CONTENT) != 0 ||
        (desc.usage & AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT) == 0 ||
        (desc.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM &&
         desc.format != AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM) ||
        desc.width != info.width || desc.height != info.height ||
        desc.stride != info.stride || desc.format != info.format ||
        desc.usage != info.usage)
        return BufferResult::Unchanged;

    // Only one submitted request owns the result slot at a time. The worker
    // does not take this mutex; stop() can still wake it and drain the request.
    std::lock_guard<std::mutex> request(gRequestMutex);
    std::unique_lock<std::mutex> lock(gState.mutex);
    if (!gState.running || !gState.initializationOk || gState.importMaintenance)
        return BufferResult::Unchanged;

    AHardwareBuffer_acquire(buffer);
    const uint64_t id = ++gState.requestId;
    gState.buffer = buffer;
    gState.info = info;
    gState.inputFenceFd = inputFenceFd;
    gState.allowAsync = outputFenceFd != nullptr;
    gState.requestPending = true;
    gState.wake.notify_one();
    // running=false is NOT a completion. Returning early would let the caller
    // queue the same buffer while the renderer is still writing it.
    gState.complete.wait(lock, [id] { return gState.completedId == id; });
    const BufferResult result = gState.completedResult;
    if (outputFenceFd)
        *outputFenceFd = std::exchange(gState.completedFenceFd, -1);
    return result;
}

bool ready() {
    std::lock_guard<std::mutex> guard(gState.mutex);
    return gState.running && gState.initializationOk;
}

} // namespace sf_imgui_renderer
