#include "sf_imgui_backend_pool.h"
#include "log.h"

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <backends/imgui_impl_opengl3.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <list>
#include <vector>

namespace sf_imgui_backend_pool {
namespace {

constexpr int kRendererFlags = ImGuiBackendFlags_RendererHasVtxOffset |
                               ImGuiBackendFlags_RendererHasTextures;
struct Backend {
    void* data = nullptr;
    const char* name = nullptr;
    int flags = 0;
    int maxWidth = 0, maxHeight = 0;
    ImDrawCallback reset = nullptr, linear = nullptr, nearest = nullptr;
};
struct Mirror {
    GLuint id = 0;
    ImTextureRect dirty{};
    bool hasDirty = false;
};
struct Texture {
    ImTextureData* source = nullptr;
    int uniqueId = 0, width = 0, height = 0;
    bool retiring = false;
    std::array<Mirror, kGroupCount> mirrors{};
};

std::array<Backend, kGroupCount> gBackends{};
// Stable addresses are stored in ImTextureData::BackendUserData. They also keep
// core from freeing a retiring texture while another group still owns a copy.
std::list<Texture> gTextures;
ImGuiContext* gFrontend = nullptr;
size_t gSelected = kGroupCount;
bool gCleanupFailed = false;

bool glOk(const char* stage) noexcept {
    bool clean = true;
    for (int i = 0; i < 16; ++i) {
        const GLenum error = glGetError();
        if (error == GL_NO_ERROR)
            return clean;
        if (clean)
            LOGE("SF ImGui pool: %s failed (0x%x)", stage, error);
        clean = false;
        if (error == GL_CONTEXT_LOST_KHR)
            return false;
    }
    return false;
}

bool currentFrontend() noexcept {
    return gFrontend && ImGui::GetCurrentContext() == gFrontend;
}

bool anyBackend() noexcept {
    for (const auto& backend : gBackends)
        if (backend.data)
            return true;
    return false;
}

bool select(size_t group) noexcept {
    if (group >= kGroupCount || !gBackends[group].data || !currentFrontend())
        return false;
    const Backend& backend = gBackends[group];
    ImGuiIO& io = ImGui::GetIO();
    ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
    io.BackendRendererUserData = backend.data;
    io.BackendRendererName = backend.name;
    io.BackendFlags = (io.BackendFlags & ~kRendererFlags) | backend.flags;
    platform.Renderer_TextureMaxWidth = backend.maxWidth;
    platform.Renderer_TextureMaxHeight = backend.maxHeight;
    platform.DrawCallback_ResetRenderState = backend.reset;
    platform.DrawCallback_SetSamplerLinear = backend.linear;
    platform.DrawCallback_SetSamplerNearest = backend.nearest;
    gSelected = group;
    return true;
}

void capture(size_t group) noexcept {
    ImGuiIO& io = ImGui::GetIO();
    ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
    gBackends[group] = {io.BackendRendererUserData, io.BackendRendererName,
        io.BackendFlags & kRendererFlags, platform.Renderer_TextureMaxWidth,
        platform.Renderer_TextureMaxHeight, platform.DrawCallback_ResetRenderState,
        platform.DrawCallback_SetSamplerLinear, platform.DrawCallback_SetSamplerNearest};
    gSelected = group;
}

bool contains(const ImVector<ImTextureData*>& textures,
              ImTextureData* source) noexcept {
    for (auto* texture : textures)
        if (texture == source)
            return true;
    return false;
}

void publishIds(size_t group) noexcept {
    // At newFrame this list still belongs to the preceding completed frame.
    // Do not dereference entries already removed by ImGui's atlas lifecycle.
    const auto& live = ImGui::GetPlatformIO().Textures;
    for (auto& texture : gTextures)
        if (texture.source && contains(live, texture.source) &&
            texture.source->BackendUserData == &texture) {
            const GLuint id = texture.mirrors[group].id;
            texture.source->SetTexID(id ? ImTextureID(id) : ImTextureID_Invalid);
        }
}

bool addDirty(Mirror& mirror, const ImTextureRect& rectangle,
              int width, int height) noexcept {
    if (!rectangle.w || !rectangle.h)
        return true;
    const unsigned right = unsigned(rectangle.x) + rectangle.w;
    const unsigned bottom = unsigned(rectangle.y) + rectangle.h;
    if (right > unsigned(width) || bottom > unsigned(height))
        return false;
    if (!mirror.hasDirty) {
        mirror.dirty = rectangle;
        mirror.hasDirty = true;
        return true;
    }
    const unsigned x = std::min<unsigned>(mirror.dirty.x, rectangle.x);
    const unsigned y = std::min<unsigned>(mirror.dirty.y, rectangle.y);
    const unsigned r = std::max<unsigned>(unsigned(mirror.dirty.x) + mirror.dirty.w, right);
    const unsigned b = std::max<unsigned>(unsigned(mirror.dirty.y) + mirror.dirty.h, bottom);
    mirror.dirty = {static_cast<unsigned short>(x), static_cast<unsigned short>(y),
        static_cast<unsigned short>(r - x), static_cast<unsigned short>(b - y)};
    return true;
}

struct UnpackState {
    GLint texture = 0, buffer = 0, alignment = 0, rowLength = 0, skipRows = 0, skipPixels = 0;
    UnpackState() noexcept {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &buffer);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
        glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipRows);
        glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipPixels);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    }
    ~UnpackState() {
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture));
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(buffer));
        glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLength);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, skipRows);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, skipPixels);
    }
};

bool upload(Texture& texture, size_t group) noexcept {
    Mirror& mirror = texture.mirrors[group];
    if (mirror.id && !mirror.hasDirty)
        return true;
    ImTextureData& source = *texture.source;
    if (!source.Pixels || source.Format != ImTextureFormat_RGBA32 ||
        source.BytesPerPixel != 4 || source.Width <= 0 || source.Height <= 0 ||
        source.Width > gBackends[group].maxWidth ||
        source.Height > gBackends[group].maxHeight)
        return false;
    if (!glOk("before texture upload"))
        return false;
    {
        UnpackState restore;
        if (!mirror.id) {
            glGenTextures(1, &mirror.id);
            if (!mirror.id)
                return false;
            glBindTexture(GL_TEXTURE_2D, mirror.id);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, source.Width, source.Height,
                         0, GL_RGBA, GL_UNSIGNED_BYTE, source.Pixels);
        } else {
            const ImTextureRect& r = mirror.dirty;
            glBindTexture(GL_TEXTURE_2D, mirror.id);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, source.Width);
            glTexSubImage2D(GL_TEXTURE_2D, 0, r.x, r.y, r.w, r.h, GL_RGBA,
                            GL_UNSIGNED_BYTE, source.GetPixelsAt(r.x, r.y));
        }
    }
    if (!glOk("texture upload"))
        return false;
    mirror.hasDirty = false;
    mirror.dirty = {};
    return true;
}

bool deleteMirror(Mirror& mirror) noexcept {
    if (!mirror.id)
        return true;
    glDeleteTextures(1, &mirror.id);
    if (!glOk("texture deletion"))
        return false;
    mirror = {};
    return true;
}

bool mirrorsEmpty(const Texture& texture) noexcept {
    for (const auto& mirror : texture.mirrors)
        if (mirror.id)
            return false;
    return true;
}

void releaseSource(Texture& texture) noexcept {
    if (!texture.source || texture.source->BackendUserData != &texture)
        return;
    texture.source->BackendUserData = nullptr;
    texture.source->SetTexID(ImTextureID_Invalid);
    texture.source->SetStatus(ImTextureStatus_Destroyed);
}

bool prepareTextures(ImDrawData& data) {
    std::vector<ImTextureData*> live;
    const auto add = [&live](ImTextureData* source) {
        if (source && std::find(live.begin(), live.end(), source) == live.end())
            live.push_back(source);
    };
    for (auto* source : ImGui::GetPlatformIO().Textures)
        add(source);
    if (data.Textures)
        for (auto* source : *data.Textures)
            add(source);
    for (int i = 0; i < data.CmdListsCount; ++i)
        for (const ImDrawCmd& command : data.CmdLists[i]->CmdBuffer)
            add(command.TexRef._TexData);

    for (auto& texture : gTextures)
        if (texture.source &&
            std::find(live.begin(), live.end(), texture.source) == live.end()) {
            // Core may have removed/freed it. Keep only the independent GL IDs;
            // never dereference the old ImTextureData pointer during retirement.
            texture.source = nullptr;
            texture.retiring = true;
        }

    for (ImTextureData* source : live) {
        auto found = std::find_if(gTextures.begin(), gTextures.end(),
            [source](const Texture& texture) { return texture.source == source; });
        if (found != gTextures.end() &&
            (found->uniqueId != source->UniqueID || found->width != source->Width ||
             found->height != source->Height)) {
            if (source->BackendUserData == &*found)
                source->BackendUserData = nullptr;
            found->source = nullptr;
            found->retiring = true;
            found = gTextures.end();
        }
        if (source->Status == ImTextureStatus_Destroyed) {
            if (found != gTextures.end()) {
                if (source->BackendUserData == &*found)
                    source->BackendUserData = nullptr;
                found->source = nullptr;
                found->retiring = true;
            }
            continue;
        }
        if (found == gTextures.end()) {
            if (source->Status == ImTextureStatus_WantDestroy)
                continue; // Never uploaded in any group.
            if (source->Status != ImTextureStatus_WantCreate || source->BackendUserData)
                return false;
            gTextures.emplace_back();
            found = std::prev(gTextures.end());
            found->source = source;
            found->uniqueId = source->UniqueID;
            found->width = source->Width;
            found->height = source->Height;
            source->BackendUserData = &*found;
        } else if (source->BackendUserData != &*found) {
            return false;
        }
        if (source->Status == ImTextureStatus_WantDestroy && source->UnusedFrames > 0) {
            found->retiring = true;
            continue;
        }
        if (source->Status == ImTextureStatus_WantUpdates) {
            // Core clears Updates at the next NewFrame after we acknowledge OK.
            // Capture every group's updates before acknowledging them.
            for (auto& mirror : found->mirrors)
                for (const auto& rectangle : source->Updates)
                    if (!addDirty(mirror, rectangle, source->Width, source->Height))
                        return false;
        }
        if (!upload(*found, gSelected))
            return false;
        source->SetTexID(ImTextureID(found->mirrors[gSelected].id));
        if (source->Status == ImTextureStatus_WantCreate ||
            source->Status == ImTextureStatus_WantUpdates)
            source->SetStatus(ImTextureStatus_OK);
    }

    for (auto it = gTextures.begin(); it != gTextures.end();) {
        if (!it->retiring) { ++it; continue; }
        if (!deleteMirror(it->mirrors[gSelected]))
            return false;
        if (mirrorsEmpty(*it)) {
            releaseSource(*it);
            it = gTextures.erase(it);
        } else {
            if (it->source)
                it->source->SetTexID(ImTextureID_Invalid);
            ++it;
        }
    }
    return true;
}

struct HidePlatformTextures {
    ImVector<ImTextureData*> saved;
    HidePlatformTextures() { saved.swap(ImGui::GetPlatformIO().Textures); }
    ~HidePlatformTextures() { saved.swap(ImGui::GetPlatformIO().Textures); }
};

void finishShutdown() noexcept {
    if (anyBackend() || gCleanupFailed)
        return;
    const auto& live = ImGui::GetPlatformIO().Textures;
    for (auto& texture : gTextures) {
        if (texture.source && contains(live, texture.source))
            releaseSource(texture);
    }
    gTextures.clear();
    gFrontend = nullptr;
    gSelected = kGroupCount;
}

} // namespace

bool initializeGroup(size_t group, const char* glsl) noexcept {
    try {
        if (group >= kGroupCount || gBackends[group].data || gCleanupFailed ||
            !ImGui::GetCurrentContext())
            return false;
        if (!gFrontend)
            gFrontend = ImGui::GetCurrentContext();
        if (!currentFrontend() || !glOk("before backend initialization"))
            return false;
        ImGui::GetIO().BackendRendererUserData = nullptr;
        if (!ImGui_ImplOpenGL3_Init(glsl)) {
            capture(group); // Preserve any partially allocated backend for teardown.
            return false;
        }
        capture(group);
        return ImGui_ImplOpenGL3_CreateDeviceObjects() && glOk("backend initialization");
    } catch (...) {
        LOGE("SF ImGui pool: backend initialization exception");
        if (currentFrontend())
            capture(group);
        return false;
    }
}

bool newFrame(size_t group) noexcept {
    try {
        if (gCleanupFailed || !select(group))
            return false;
        publishIds(group);
        ImGui_ImplOpenGL3_NewFrame();
        return glOk("backend new frame");
    } catch (...) {
        LOGE("SF ImGui pool: new frame exception");
        return false;
    }
}

bool renderDrawData(ImDrawData* data) noexcept {
    try {
        if (!data || gSelected >= kGroupCount || gCleanupFailed || !currentFrontend() ||
            ImGui::GetIO().BackendRendererUserData != gBackends[gSelected].data ||
            !prepareTextures(*data))
            return false;
        // Our mirrors own all dynamic textures. Prevent upstream from consuming
        // another group's pending uploads or deleting that group's texture name.
        struct RestoreTextures {
            ImDrawData& data;
            ImVector<ImTextureData*>* saved;
            ~RestoreTextures() { data.Textures = saved; }
        } restore{*data, data->Textures};
        data->Textures = nullptr;
        ImGui_ImplOpenGL3_RenderDrawData(data);
        return glOk("backend rendering");
    } catch (...) {
        LOGE("SF ImGui pool: rendering exception");
        return false;
    }
}

bool shutdownGroup(size_t group) noexcept {
    try {
        if (group >= kGroupCount || gCleanupFailed)
            return false;
        if (!gBackends[group].data) {
            if (currentFrontend())
                finishShutdown();
            return true;
        }
        if (!select(group) || !glOk("before backend shutdown")) {
            gCleanupFailed = true;
            return false;
        }
        for (auto& texture : gTextures)
            if (!deleteMirror(texture.mirrors[group])) {
                gCleanupFailed = true;
                return false;
            }
        {
            // Shutdown destroys backend VBO/program/samplers, but must not
            // inspect globally published ImTextureData IDs from another group.
            HidePlatformTextures hide;
            ImGui_ImplOpenGL3_Shutdown();
        }
        gBackends[group] = {};
        gSelected = kGroupCount;
        if (!glOk("backend shutdown")) {
            gCleanupFailed = true;
            return false;
        }
        finishShutdown();
        return true;
    } catch (...) {
        LOGE("SF ImGui pool: shutdown exception; retaining frontend state");
        gCleanupFailed = true;
        return false;
    }
}

bool hasInitializedGroups() noexcept {
    return anyBackend() || !gTextures.empty() || gCleanupFailed;
}

} // namespace sf_imgui_backend_pool
