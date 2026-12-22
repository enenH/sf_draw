#include "gpu_tex.h"
#include "log.h"

#include <GLES3/gl3.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <vector>

/* GL texture objects behind tex::Handle.
 *
 * The whole reason this module exists as a queue rather than a plain
 * "create a texture" call: the EGL context is only ever current on the render
 * thread, so a decode
 * worker cannot touch GL at all. Workers hand over decoded RGBA, the render
 * thread does glTexImage2D inside flushPending().
 *
 * Upload parameters follow the imgui GL backend rather than a minimal
 * hand-roll: GL_LINEAR / GL_CLAMP_TO_EDGE plus the two things a hand-roll
 * usually forgets — glPixelStorei(GL_UNPACK_ALIGNMENT, 1) with
 * GL_UNPACK_ROW_LENGTH = 0 (our rows are tightly packed and 4*w is not always
 * 4-byte aligned for odd widths once a caller passes maxEdgePx=0), and
 * save/restore of GL_TEXTURE_BINDING_2D so we do not corrupt whatever the
 * imgui backend had bound. */

namespace gpu_tex {

namespace {

constexpr unsigned kMaxContextGroups = 2;

struct SlotEntry {
    Slot slot = kNoSlot;
    std::array<GLuint, kMaxContextGroups> names{};
    unsigned pendingGroups = 0;
    unsigned char *pixels = nullptr; /* one copy until all group uploads */
    int w = 0;
    int h = 0;
};

/* Sanity bound applied on the producer side so a corrupt header cannot make us
 * sit on a gigabyte of pixels; the real device limit is GL_MAX_TEXTURE_SIZE,
 * checked on the render thread where a GL query is legal. */
constexpr int kSaneMaxEdgePx = 8192;

/* g_slotMx guards slots and pending uploads, g_destroyMx the deferred deletes.
 * The frame/producer paths never nest these locks. Lifecycle configuration
 * takes both with scoped_lock; no producer may overlap final invalidation. */
std::mutex g_slotMx;
std::mutex g_destroyMx;

std::vector<SlotEntry> g_slots;
std::array<std::vector<GLuint>, kMaxContextGroups> g_deadNames;
Slot g_nextSlot = 1;
std::atomic<unsigned> g_groupCount{1};
std::atomic<unsigned> g_selectedGroup{0};
bool g_configurationLocked = false; // guarded by g_slotMx
std::array<GLint, kMaxContextGroups> g_maxTextureEdge{};

/* Frame-cost guard: flushPending() runs once per frame and is almost always a
 * no-op, so make the empty case two relaxed loads instead of two lock/unlock
 * pairs. Only ever written while the matching mutex is held. */
std::array<std::atomic<int>, kMaxContextGroups> g_pendingUploads{};
std::array<std::atomic<int>, kMaxContextGroups> g_pendingDeletes{};

/* g_slotMx must be held. The bounded slot table uses a linear scan. */
SlotEntry *findLocked(Slot slot) {
    for (auto &e : g_slots) {
        if (e.slot == slot) return &e;
    }
    return nullptr;
}

/* Render thread. 0 until the first successful query, then cached — the value
 * cannot change for the lifetime of a context, and re-querying per upload
 * costs a driver round trip. */
GLint maxTextureEdge(unsigned group) {
    GLint& cached = g_maxTextureEdge[group];
    if (cached == 0) {
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &cached);
        /* GLES 3.0 guarantees at least 2048; assume that if the query fails
         * so we still upload the 128px assets this pipeline actually uses. */
        if (cached <= 0) cached = 2048;
    }
    return cached;
}

} // namespace

bool configureContextGroups(unsigned count) noexcept {
    if (count == 0 || count > kMaxContextGroups)
        return false;
    try {
        std::scoped_lock lock(g_slotMx, g_destroyMx);
        if (count == g_groupCount.load(std::memory_order_relaxed))
            return true;
        if (g_configurationLocked)
            return false;
        for (const auto& names : g_deadNames)
            if (!names.empty())
                return false;
        for (auto& pending : g_pendingUploads)
            pending.store(0, std::memory_order_relaxed);
        // A decoded texture can arrive before graphics startup. No upload
        // has happened yet, so the same pixels can target the new group set.
        const unsigned mask = (1u << count) - 1u;
        for (auto& entry : g_slots) {
            entry.pendingGroups = entry.pixels ? mask : 0;
            if (entry.pixels)
                for (unsigned group = 0; group < count; ++group)
                    g_pendingUploads[group].fetch_add(1, std::memory_order_relaxed);
        }
        g_maxTextureEdge = {};
        g_selectedGroup.store(0, std::memory_order_relaxed);
        g_groupCount.store(count, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

bool selectContextGroup(unsigned index) noexcept {
    if (index >= g_groupCount.load(std::memory_order_acquire))
        return false;
    g_selectedGroup.store(index, std::memory_order_relaxed);
    return true;
}

void flushPending() {
    const unsigned group = g_selectedGroup.load(std::memory_order_relaxed);
    if (g_pendingUploads[group].load(std::memory_order_relaxed) == 0 &&
        g_pendingDeletes[group].load(std::memory_order_relaxed) == 0) {
        return;
    }

    if (g_pendingUploads[group].load(std::memory_order_relaxed) != 0) {
        /* The lock is held across glTexImage2D on purpose. A 128x128 RGBA
         * upload is microseconds, and holding it removes the whole class of
         * races where a worker destroys a slot between "copy out the pixel
         * pointer" and "store the GL name back". */
        std::lock_guard<std::mutex> lock(g_slotMx);
        g_configurationLocked = true;

        GLint prevTex = 0;
        GLint prevAlign = 4;
        GLint prevRowLen = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlign);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prevRowLen);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

        const GLint maxEdge = maxTextureEdge(group);
        const unsigned groupBit = 1u << group;
        for (auto &e : g_slots) {
            if (!e.pixels || !(e.pendingGroups & groupBit)) continue;
            if (e.w > maxEdge || e.h > maxEdge) {
                /* Drop the pixels but keep the slot: nativeId() stays 0, so
                 * the caller keeps drawing its vector fallback instead of a
                 * black quad. */
                LOGW("gpu_tex: %dx%d exceeds GL_MAX_TEXTURE_SIZE %d, dropped",
                     e.w, e.h, (int)maxEdge);
            } else {
                GLuint name = 0;
                glGenTextures(1, &name);
                if (name != 0) {
                    glBindTexture(GL_TEXTURE_2D, name);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, e.w, e.h, 0,
                                 GL_RGBA, GL_UNSIGNED_BYTE, e.pixels);
                    e.names[group] = name;
                } else {
                    LOGW("gpu_tex: glGenTextures failed (0x%x)", glGetError());
                }
            }
            e.pendingGroups &= ~groupBit;
            // Each independent group needs its own texture, but both uploads
            // consume the same CPU allocation. Single-group behavior is unchanged.
            if (e.pendingGroups == 0) {
                free(e.pixels);
                e.pixels = nullptr;
            }
        }

        glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, prevAlign);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, prevRowLen);
        g_pendingUploads[group].store(0, std::memory_order_relaxed);
    }

    std::vector<GLuint> dead;
    {
        std::lock_guard<std::mutex> lock(g_destroyMx);
        dead.swap(g_deadNames[group]);
        g_pendingDeletes[group].store(0, std::memory_order_relaxed);
    }
    if (!dead.empty()) {
        glDeleteTextures((GLsizei)dead.size(), dead.data());
    }
}

Slot enqueueCreate(unsigned char *rgba, int w, int h) {
    if (!rgba) return kNoSlot;
    if (w <= 0 || h <= 0 || w > kSaneMaxEdgePx || h > kSaneMaxEdgePx) {
        free(rgba);
        return kNoSlot;
    }

    std::lock_guard<std::mutex> lock(g_slotMx);
    SlotEntry e;
    e.slot = g_nextSlot++;
    /* 0 is reserved for kNoSlot; the counter only wraps after 4 billion
     * textures, but a stale handle comparing equal to a live one is the kind
     * of bug nobody ever finds, so keep the invariant explicit. */
    if (g_nextSlot == kNoSlot) g_nextSlot = 1;
    e.pixels = rgba;
    const unsigned count = g_groupCount.load(std::memory_order_relaxed);
    e.pendingGroups = (1u << count) - 1u;
    e.w = w;
    e.h = h;
    g_slots.push_back(e);
    for (unsigned group = 0; group < count; ++group)
        g_pendingUploads[group].fetch_add(1, std::memory_order_relaxed);
    return e.slot;
}

void enqueueDestroy(Slot slot) {
    if (slot == kNoSlot) return;

    std::array<GLuint, kMaxContextGroups> names{};
    {
        std::lock_guard<std::mutex> lock(g_slotMx);
        for (size_t i = 0; i < g_slots.size(); ++i) {
            if (g_slots[i].slot != slot) continue;
            if (g_slots[i].pixels) {
                /* Destroyed before it was ever uploaded. */
                free(g_slots[i].pixels);
                for (unsigned group = 0; group < kMaxContextGroups; ++group)
                    if (g_slots[i].pendingGroups & (1u << group))
                        g_pendingUploads[group].fetch_sub(1, std::memory_order_relaxed);
            }
            names = g_slots[i].names;
            g_slots.erase(g_slots.begin() + (long)i);
            break;
        }
    }
    std::lock_guard<std::mutex> lock(g_destroyMx);
    for (unsigned group = 0; group < kMaxContextGroups; ++group) {
        if (names[group] == 0) continue;
        g_deadNames[group].push_back(names[group]);
        g_pendingDeletes[group].fetch_add(1, std::memory_order_relaxed);
    }
}

uint32_t nativeId(Slot slot) {
    if (slot == kNoSlot) return 0;
    std::lock_guard<std::mutex> lock(g_slotMx);
    const SlotEntry *e = findLocked(slot);
    const unsigned group = g_selectedGroup.load(std::memory_order_relaxed);
    return e ? (uint32_t)e->names[group] : 0u;
}

bool ready(Slot slot) {
    return nativeId(slot) != 0;
}

void invalidateAll() {
    {
        std::lock_guard<std::mutex> lock(g_slotMx);
        for (auto &e : g_slots) {
            /* Names are deliberately NOT deleted: the context that owns them
             * is going away (or already gone), and glDeleteTextures against a
             * dead context is undefined behaviour. Pixels are plain heap and
             * must still be released. */
            if (e.pixels) free(e.pixels);
        }
        g_slots.clear();
        for (auto& pending : g_pendingUploads)
            pending.store(0, std::memory_order_relaxed);
        g_maxTextureEdge = {};
        g_configurationLocked = false;
        g_groupCount.store(1, std::memory_order_release);
        g_selectedGroup.store(0, std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lock(g_destroyMx);
    for (unsigned group = 0; group < kMaxContextGroups; ++group) {
        g_deadNames[group].clear();
        g_pendingDeletes[group].store(0, std::memory_order_relaxed);
    }
}

} // namespace gpu_tex
