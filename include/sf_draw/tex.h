#ifndef SF_DRAW_TEX_H
#define SF_DRAW_TEX_H

/* Backend-facing texture handles. stb_image decodes PNG/JPEG into straight
 * RGBA8888; uploads are deferred to the GPU render thread. Callers should
 * provide a vector/text fallback while an image is unavailable.
 * Nothing here pulls in imgui or GLES. */

#include <cstddef>
#include <cstdint>

namespace tex {

/* Opaque; stable until release() or LRU eviction. 0 == invalid. */
using Handle = uint32_t;
constexpr Handle kInvalid = 0;

/* Default longest-edge cap for small UI images; 0 in create() keeps native size. */
constexpr int kDefaultMaxEdgePx = 128;

/* Exceeding either bound evicts least-recently-used textures, so a Handle can
 * stop being ready() even without an explicit release(). */
constexpr int    kMaxTextures = 128;
constexpr size_t kMaxResidentBytes = 24u * 1024u * 1024u;

/* Decode an in-memory PNG/JPEG and queue a GPU upload. Callable from ANY
 * thread: the decode runs inline on the calling thread, only the glTexImage2D
 * is deferred to the next gpu_tex::flushPending() on the render thread.
 * maxEdgePx > 0 box-downsamples so the longest edge is at most that many
 * pixels; 0 keeps the native size.
 * Returns kInvalid on a decode failure or bad arguments. */
Handle create(const void *fileBytes, size_t len,
              int maxEdgePx = kDefaultMaxEdgePx);

/* false until the deferred upload has actually happened (and again after the
 * EGL context was torn down, see gpu_tex::invalidateAll). Callers should draw
 * their fallback while this is false. */
bool ready(Handle h);

/* Post-downsample dimensions. false for an unknown/invalid handle. */
bool size(Handle h, int &w, int &hgt);

/* For draw:: only — the raw GL texture name.
 * 0 when the handle is invalid or not uploaded yet. Also counts as a
 * use for the LRU. Use draw::image() in application code. */
uint32_t nativeId(Handle h);

/* Any thread. The glDeleteTextures is deferred to the render thread. */
void release(Handle h);
void releaseAll();

/* Budget introspection, for the self-test / debug UI. */
size_t residentBytes();
int    count();

} // namespace tex

#endif /* SF_DRAW_TEX_H */
