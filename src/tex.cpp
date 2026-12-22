#include "sf_draw/tex.h"

#include "gpu_tex.h"
#include "log.h"
#include "stb_image.h"

#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <vector>

/* Handle table + decode + downsample + budget.
 *
 * Split of responsibilities: this file knows nothing about GL, gpu_tex.cpp
 * knows nothing about files or budgets. A Handle is a stable id into the table
 * here; the table stores the gpu_tex::Slot that will eventually carry a GL
 * name.
 *
 * Locking rule: g_mutex is NEVER held across a call into gpu_tex. Slots to
 * create/destroy are computed under the lock and the gpu_tex call happens
 * after unlocking, so the two modules can never deadlock against each other
 * no matter which thread arrives first. */

namespace tex {

namespace {

struct Entry {
    Handle handle = kInvalid;
    gpu_tex::Slot slot = gpu_tex::kNoSlot;
    int w = 0;
    int h = 0;
    size_t bytes = 0;
    uint64_t lastUse = 0;
};

/* Bound source dimensions before decoding; compressed size alone cannot
 * bound the allocation required for an RGBA bitmap. */
constexpr int     kMaxSourceEdgePx = 2048;
constexpr int64_t kMaxSourcePixels = 4 * 1024 * 1024;   /* 16 MB at RGBA8888 */

std::mutex g_mutex;
std::vector<Entry> g_entries;
Handle g_nextHandle = 1;
uint64_t g_useClock = 1;      /* monotonic tick, cheaper than a real clock */
size_t g_resident = 0;

/* g_mutex must be held. Table peaks in the low dozens, so a linear scan is
 * both faster and smaller than a hash map. */
Entry *findLocked(Handle h) {
    for (auto &e : g_entries) {
        if (e.handle == h) return &e;
    }
    return nullptr;
}

/* Box filter with alpha-weighted RGB. Weighting matters: PNG icons routinely
 * carry garbage (usually black) RGB under fully transparent pixels, and a
 * plain average would bleed that into every edge texel. Integer only — this
 * runs on the decode thread but there is no reason to pay for floats. */
unsigned char *downsampleBox(const unsigned char *src, int sw, int sh,
                             int dw, int dh) {
    unsigned char *dst = (unsigned char *)malloc((size_t)dw * (size_t)dh * 4u);
    if (!dst) return nullptr;
    for (int y = 0; y < dh; ++y) {
        int sy0 = (int)((int64_t)y * sh / dh);
        int sy1 = (int)((int64_t)(y + 1) * sh / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;
        for (int x = 0; x < dw; ++x) {
            int sx0 = (int)((int64_t)x * sw / dw);
            int sx1 = (int)((int64_t)(x + 1) * sw / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;

            uint64_t sumR = 0, sumG = 0, sumB = 0, sumA = 0;
            uint32_t n = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                const unsigned char *p = src + ((size_t)sy * (size_t)sw +
                                                (size_t)sx0) * 4u;
                for (int sx = sx0; sx < sx1; ++sx, p += 4) {
                    uint64_t a = p[3];
                    sumR += (uint64_t)p[0] * a;
                    sumG += (uint64_t)p[1] * a;
                    sumB += (uint64_t)p[2] * a;
                    sumA += a;
                    ++n;
                }
            }
            unsigned char *o = dst + ((size_t)y * (size_t)dw + (size_t)x) * 4u;
            if (n == 0 || sumA == 0) {
                o[0] = o[1] = o[2] = o[3] = 0;
            } else {
                o[0] = (unsigned char)(sumR / sumA);
                o[1] = (unsigned char)(sumG / sumA);
                o[2] = (unsigned char)(sumB / sumA);
                o[3] = (unsigned char)(sumA / n);
            }
        }
    }
    return dst;
}

/* g_mutex must be held. Appends the slots of the evicted entries to `outDead`
 * instead of destroying them here — see the locking rule at the top. */
void evictForLocked(size_t incomingBytes, std::vector<gpu_tex::Slot> &outDead) {
    while (!g_entries.empty() &&
           ((int)g_entries.size() + 1 > kMaxTextures ||
            g_resident + incomingBytes > kMaxResidentBytes)) {
        size_t victim = 0;
        for (size_t i = 1; i < g_entries.size(); ++i) {
            if (g_entries[i].lastUse < g_entries[victim].lastUse) victim = i;
        }
        outDead.push_back(g_entries[victim].slot);
        g_resident -= g_entries[victim].bytes;
        g_entries.erase(g_entries.begin() + (long)victim);
    }
}

} // namespace

Handle create(const void *fileBytes, size_t len, int maxEdgePx) {
    if (!fileBytes || len == 0 || len > (size_t)INT32_MAX) return kInvalid;
    /* Header-only probe before committing to a decode: stbi_info parses the
     * dimensions without allocating a single pixel, so an absurd IHDR is
     * rejected for the cost of reading its 25 bytes. */
    int iw = 0, ih = 0, icomp = 0;
    if (!stbi_info_from_memory((const stbi_uc *)fileBytes, (int)len,
                               &iw, &ih, &icomp)) {
        LOGW("tex: header probe failed (%s)", stbi_failure_reason());
        return kInvalid;
    }
    if (iw <= 0 || ih <= 0 || iw > kMaxSourceEdgePx || ih > kMaxSourceEdgePx ||
        (int64_t)iw * (int64_t)ih > kMaxSourcePixels) {
        LOGW("tex: source %dx%d out of range, rejected before decode", iw, ih);
        return kInvalid;
    }

    int w = 0, h = 0, comp = 0;
    /* desired_channels = 4 gives straight (non-premultiplied) RGBA8888, which
     * is what both glTexImage2D(GL_RGBA) and the canvas packing expect; alpha
     * passes through untouched, and stb synthesises 0xFF for opaque formats
     * like JPEG. */
    unsigned char *px = stbi_load_from_memory((const stbi_uc *)fileBytes,
                                              (int)len, &w, &h, &comp, 4);
    if (!px || w <= 0 || h <= 0) {
        /* stbi_failure_reason() is a plain global unless STBI_THREAD_LOCAL is
         * defined, so a concurrent decode can steal the message. Only the log
         * line is affected — the pointers are to string literals. */
        LOGW("tex: decode failed (%s)", stbi_failure_reason());
        if (px) stbi_image_free(px);
        return kInvalid;
    }

    if (maxEdgePx > 0 && (w > maxEdgePx || h > maxEdgePx)) {
        int dw, dh;
        if (w >= h) {
            dw = maxEdgePx;
            dh = (int)((int64_t)h * maxEdgePx / w);
        } else {
            dh = maxEdgePx;
            dw = (int)((int64_t)w * maxEdgePx / h);
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        unsigned char *small = downsampleBox(px, w, h, dw, dh);
        stbi_image_free(px);
        if (!small) return kInvalid;
        px = small;
        w = dw;
        h = dh;
    }

    const size_t bytes = (size_t)w * (size_t)h * 4u;
    if (bytes > kMaxResidentBytes) {
        LOGW("tex: %dx%d exceeds the whole budget, rejected", w, h);
        free(px);
        return kInvalid;
    }

    /* Ownership of px moves into gpu_tex here; it frees it after the upload
     * (or immediately, on a bad-argument rejection). Calling this before
     * taking g_mutex keeps the no-nesting rule. */
    const gpu_tex::Slot slot = gpu_tex::enqueueCreate(px, w, h);
    if (slot == gpu_tex::kNoSlot) return kInvalid;

    std::vector<gpu_tex::Slot> dead;
    Handle handle;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        evictForLocked(bytes, dead);
        Entry e;
        e.handle = g_nextHandle++;
        if (g_nextHandle == kInvalid) g_nextHandle = 1;  /* 0 stays reserved */
        e.slot = slot;
        e.w = w;
        e.h = h;
        e.bytes = bytes;
        e.lastUse = g_useClock++;
        g_entries.push_back(e);
        g_resident += bytes;
        handle = e.handle;
    }
    for (gpu_tex::Slot s : dead) gpu_tex::enqueueDestroy(s);
    return handle;
}

bool ready(Handle h) {
    gpu_tex::Slot slot;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const Entry *e = findLocked(h);
        if (!e) return false;
        slot = e->slot;
    }
    return gpu_tex::ready(slot);
}

bool size(Handle h, int &w, int &hgt) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const Entry *e = findLocked(h);
    if (!e) return false;
    w = e->w;
    hgt = e->h;
    return true;
}

uint32_t nativeId(Handle h) {
    gpu_tex::Slot slot;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        Entry *e = findLocked(h);
        if (!e) return 0;
        /* Drawing counts as a use, so the LRU evicts the portrait nobody is
         * looking at rather than the one on screen. */
        e->lastUse = g_useClock++;
        slot = e->slot;
    }
    return gpu_tex::nativeId(slot);
}

void release(Handle h) {
    if (h == kInvalid) return;
    gpu_tex::Slot slot = gpu_tex::kNoSlot;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (size_t i = 0; i < g_entries.size(); ++i) {
            if (g_entries[i].handle != h) continue;
            slot = g_entries[i].slot;
            g_resident -= g_entries[i].bytes;
            g_entries.erase(g_entries.begin() + (long)i);
            break;
        }
    }
    if (slot != gpu_tex::kNoSlot) gpu_tex::enqueueDestroy(slot);
}

void releaseAll() {
    std::vector<gpu_tex::Slot> dead;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        dead.reserve(g_entries.size());
        for (const auto &e : g_entries) dead.push_back(e.slot);
        g_entries.clear();
        g_resident = 0;
    }
    for (gpu_tex::Slot s : dead) gpu_tex::enqueueDestroy(s);
}

size_t residentBytes() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_resident;
}

int count() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return (int)g_entries.size();
}

} // namespace tex
