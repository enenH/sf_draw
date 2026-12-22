#ifndef SF_DRAW_GPU_TEX_H
#define SF_DRAW_GPU_TEX_H

/* Internal header — the GL texture objects that sit behind tex::Handle. Kept
 * apart from tex.h so callers pull in neither <imgui.h> nor <GLES3/gl3.h>.
 *
 * Threading contract: every GL call in this module happens inside
 * flushPending(), which is render-thread-only and requires the EGL context to
 * be current. enqueueCreate / enqueueDestroy / nativeId / ready are callable
 * from any thread. The renderer alone configures/selects its EGL share group;
 * decode workers hand pixels over without knowing which group will use them. */

#include <cstdint>

namespace gpu_tex {

/* Slot id handed out by enqueueCreate. Stable until enqueueDestroy() /
 * invalidateAll(); 0 means "no slot". A slot exists before its GL texture
 * does, which is what lets a worker thread create a texture without the EGL
 * context. */
using Slot = uint32_t;
constexpr Slot kNoSlot = 0;

/* Render thread, before the first texture upload in this graphics lifetime.
 * Supports one (default/standalone) or two independent EGL share groups.
 * CPU-only queued creates are retargeted to all configured groups. Changing
 * the count after a GPU upload is rejected until invalidateAll(). */
bool configureContextGroups(unsigned count) noexcept;

/* Render thread, immediately after making a context current. flushPending()
 * and nativeId() use this selected group; existing names from another group
 * must never be submitted to the current GL context. Invalid selection leaves
 * the previous group selected and returns false. */
bool selectContextGroup(unsigned index) noexcept;

/* Render thread, EGL context current. Drains the pending create/destroy
 * queues. Call once per frame after making the rendering context current.
 * Cheap no-op when both queues
 * are empty (atomic counters, no lock taken). */
void flushPending();

/* Any thread. Takes ownership of `rgba` (w*h*4 bytes, straight/
 * non-premultiplied alpha, tightly packed). The single CPU allocation is freed
 * once every configured group has attempted its glTexImage2D upload; with the
 * default one group this is immediately after that upload. Returns kNoSlot
 * (and frees `rgba`) on bad arguments. */
Slot enqueueCreate(unsigned char *rgba, int w, int h);

/* Any thread. Forgets the slot; the glDeleteTextures is deferred to the next
 * flushPending(). Safe on a slot whose upload never happened (the queued CPU
 * pixels are freed instead). */
void enqueueDestroy(Slot slot);

/* Any thread. The selected share group's raw GL texture name for a slot, or 0
 * while that group's upload is pending / after the slot is gone. The result
 * is valid only for that group, not across a renderer group switch. This gets
 * widened into an ImTextureID for the current frame's draw commands. */
uint32_t nativeId(Slot slot);

/* Any thread. Shorthand for nativeId(slot) != 0. */
bool ready(Slot slot);

/* After destroying the private EGL contexts, forget every slot and GL name
 * WITHOUT calling
 * glDeleteTextures — the names die with the context and deleting them against
 * a destroyed/foreign context is undefined behaviour. Queued CPU pixel buffers
 * are still free()d (they are plain heap). Must be invoked during teardown,
 * or every GL name we hold dangles. After this every nativeId() returns 0, so tex:: users
 * fall back to their vector path instead of drawing a stale texture. Resets
 * group configuration/selection to the standalone default (one group, zero).
 * Stop producers first; do not call while flushPending() is executing. */
void invalidateAll();

} // namespace gpu_tex

#endif /* SF_DRAW_GPU_TEX_H */
