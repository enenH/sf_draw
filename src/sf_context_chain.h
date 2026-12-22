#ifndef SF_DRAW_SF_CONTEXT_CHAIN_H
#define SF_DRAW_SF_CONTEXT_CHAIN_H

#include "log.h"

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

namespace sf_context_chain {

/* Called only by the renderer thread, with a context from its private share
 * group current. Every access to mutable shared GL resources belongs between
 * begin() and end(), including frames that leave the imported target untouched.
 * A server-side wait orders the new context after the preceding context without
 * blocking the CPU. The caller must rebind shared resources in the new context.
 *
 * Failure is sticky: do not submit another frame or reclaim shared resources
 * after a false return. reset() releases bookkeeping for teardown; it is NOT a
 * substitute for successful drain() and must not be used to resume a failed
 * share group. No destructor calls GL because static destruction has no context.
 */
class Chain {
public:
    Chain() = default;
    Chain(const Chain&) = delete;
    Chain& operator=(const Chain&) = delete;

    bool begin() noexcept {
        if (failed_ || active_ || unfenced_)
            return fail("invalid frame begin");
        if (!checkErrors("before frame begin"))
            return false;
        if (pending_) {
            glWaitSync(pending_, 0, GL_TIMEOUT_IGNORED);
            // On failure retain the fence: no ordering was established.
            if (!checkErrors("cross-context wait"))
                return false;
            glDeleteSync(pending_);
            pending_ = nullptr;
            if (!checkErrors("release preceding fence")) {
                // The queued wait has no retained completion marker now.
                unfenced_ = true;
                return false;
            }
        }
        active_ = true;
        unfenced_ = true;
        return true;
    }

    bool end() noexcept {
        if (failed_ || !active_)
            return fail("invalid frame end");
        active_ = false;
        if (!checkErrors("before frame fence"))
            return false;
        pending_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!checkErrors("create frame fence") || !pending_)
            return fail("missing frame fence");
        // A wait in a different context cannot flush this producer context.
        glFlush();
        if (!checkErrors("flush frame fence"))
            return false;
        unfenced_ = false;
        return true;
    }

    /* Between frames, before cross-context resource maintenance or teardown.
     * Already flushed by end(), so no flush of the current consumer is needed.
     * In particular, a failed end() with no fence is not an idle chain. */
    bool drain() noexcept {
        if (failed_ || active_ || unfenced_)
            return fail("cannot drain untracked work");
        if (!checkErrors("before chain drain"))
            return false;
        if (!pending_)
            return true;
        const GLenum result = glClientWaitSync(pending_, 0, kDrainTimeoutNs);
        if (!checkErrors("chain drain") ||
            (result != GL_ALREADY_SIGNALED &&
             result != GL_CONDITION_SATISFIED)) {
            LOGE("SF context chain: completion failed/timeout (0x%x)", result);
            return fail("chain completion not confirmed");
        }
        glDeleteSync(pending_);
        pending_ = nullptr;
        return checkErrors("release drained fence");
    }

    // A valid share-group context must be current while a fence is retained.
    void reset() noexcept {
        if (pending_) {
            glDeleteSync(pending_);
        }
        abandon();
    }

    // CPU-only teardown, after ALL contexts in the private share group have
    // been destroyed (or before any was created). Never use this for recovery.
    void abandon() noexcept {
        pending_ = nullptr;
        active_ = false;
        unfenced_ = false;
        failed_ = false;
    }

private:
    static constexpr GLuint64 kDrainTimeoutNs = 3000000000ULL;

    bool fail(const char* reason) noexcept {
        if (!failed_)
            LOGE("SF context chain: %s", reason);
        failed_ = true;
        return false;
    }

    bool checkErrors(const char* stage) noexcept {
        // Do not erase a rendering error and then report a successful fence.
        // Drain a bounded number so a lost context cannot spin the SF thread.
        bool clean = true;
        for (int attempt = 0; attempt < 16; ++attempt) {
            const GLenum error = glGetError();
            if (error == GL_NO_ERROR)
                return clean;
            if (clean)
                LOGE("SF context chain: %s failed (0x%x)", stage, error);
            clean = false;
            failed_ = true;
            if (error == GL_CONTEXT_LOST_KHR)
                return false;
        }
        return fail("persistent GL errors");
    }

    GLsync pending_ = nullptr;
    bool active_ = false;
    bool unfenced_ = false;
    bool failed_ = false;
};

} // namespace sf_context_chain

#endif /* SF_DRAW_SF_CONTEXT_CHAIN_H */
