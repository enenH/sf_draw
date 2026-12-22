#ifndef SF_DRAW_SF_FENCE_SYNC_H
#define SF_DRAW_SF_FENCE_SYNC_H

#include "sf_draw/sf_buffer.h"
#include "log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <utility>

namespace sf_fence_sync {

class UniqueFd {
public:
    explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
    ~UniqueFd() { if (fd_ >= 0) close(fd_); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    int get() const noexcept { return fd_; }
    int release() noexcept { return std::exchange(fd_, -1); }
private:
    int fd_;
};

/* Only POLLIN is success. EINTR must not restart the entire timeout. */
inline bool waitFd(int fd, int timeoutMs = 3000) noexcept {
    if (fd == -1)
        return true;
    if (fd < -1 || timeoutMs < 0) {
        errno = EINVAL;
        return false;
    }
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    pollfd descriptor{fd, POLLIN, 0};
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - Clock::now()).count();
        descriptor.revents = 0;
        const int result = poll(&descriptor, 1,
                                remaining > 0 ? static_cast<int>(remaining) : 0);
        if (result < 0) {
            if (errno != EINTR && errno != EAGAIN)
                return false;
            if (Clock::now() < deadline)
                continue;
            errno = ETIMEDOUT;
            return false;
        }
        if (result == 0) {
            errno = ETIMEDOUT;
            return false;
        }
        if (descriptor.revents & (POLLERR | POLLNVAL | POLLHUP)) {
            errno = (descriptor.revents & POLLNVAL) ? EBADF : EIO;
            return false;
        }
        if (descriptor.revents & POLLIN)
            return true;
        errno = EIO;
        return false;
    }
}

inline bool hasExtension(const char* list, const char* name) noexcept {
    if (!list || !name || !*name || std::strchr(name, ' '))
        return false;
    const size_t length = std::strlen(name);
    for (const char* match = list; (match = std::strstr(match, name));
         match += length) {
        if ((match == list || match[-1] == ' ') &&
            (match[length] == '\0' || match[length] == ' '))
            return true;
    }
    return false;
}

/* A lost context can report errors persistently. Never drain indefinitely. */
inline bool clearGlErrors() noexcept {
    for (int attempt = 0; attempt < 16; ++attempt) {
        const GLenum error = glGetError();
        if (error == GL_NO_ERROR)
            return true;
        if (error == GL_CONTEXT_LOST_KHR)
            return false;
    }
    return false;
}

/* Owned and called exclusively by the private EGL renderer thread. */
class FenceSync {
public:
    void initialize(EGLDisplay display) noexcept {
        display_ = display;
        create_ = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
            eglGetProcAddress("eglCreateSyncKHR"));
        destroy_ = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
            eglGetProcAddress("eglDestroySyncKHR"));
        wait_ = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(
            eglGetProcAddress("eglWaitSyncKHR"));
        dup_ = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
            eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        const char* extensions = eglQueryString(display_, EGL_EXTENSIONS);
        const bool native = create_ && destroy_ &&
            hasExtension(extensions, "EGL_KHR_fence_sync") &&
            hasExtension(extensions, "EGL_ANDROID_native_fence_sync");
        gpuWait_ = native && wait_ &&
            hasExtension(extensions, "EGL_KHR_wait_sync");
        nativeOutput_ = native && dup_;
        LOGD("SF sync: GPU input wait=%d native output=%d",
             gpuWait_ ? 1 : 0, nativeOutput_ ? 1 : 0);
    }

    /* Borrow inputFd. The host caller keeps it open until this request returns.
     * EGL receives only a duplicate, including on eglCreateSyncKHR failure:
     * EGL_ANDROID_native_fence_sync transfers ownership at the call boundary. */
    bool waitInput(int inputFd) noexcept {
        if (inputFd == -1)
            return true;
        if (gpuWait_ && inputFd >= 0) {
            const int copy = fcntl(inputFd, F_DUPFD_CLOEXEC, 0);
            if (copy >= 0) {
                const EGLint attributes[] = {
                    EGL_SYNC_NATIVE_FENCE_FD_ANDROID, copy, EGL_NONE,
                };
                EGLSyncKHR sync = create_(display_,
                    EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
                if (sync != EGL_NO_SYNC_KHR) {
                    eglGetError();
                    const EGLint result = wait_(display_, sync, 0);
                    const EGLint error = eglGetError();
                    destroy_(display_, sync);
                    if (result == EGL_TRUE && error == EGL_SUCCESS)
                        return true;
                }
                gpuWait_ = false;
                LOGW("SF sync: native input wait failed; using CPU wait");
            }
        }
        return waitFd(inputFd);
    }

    /* Call after the LAST write to the imported buffer, even if that draw
     * reported a GL error. A failed draw is not permission to reuse inputFd. */
    sf_buffer::BufferResult complete(bool allowAsync, int& outputFd) noexcept {
        using Result = sf_buffer::BufferResult;
        outputFd = allowAsync ? exportOutput() : -1;
        if (outputFd >= 0)
            return Result::Submitted;

        // GLES3 sync is also available without EGL native-fence extensions.
        // Bound the usual CPU fallback; do not report a timeout as completion.
        if (!clearGlErrors())
            return Result::Failed;
        GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (sync) {
            const GLenum result = glClientWaitSync(sync,
                GL_SYNC_FLUSH_COMMANDS_BIT, 3000000000ULL);
            glDeleteSync(sync);
            if (result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED)
                return Result::Complete;
            LOGE("SF sync: CPU completion failed/timeout (0x%x)", result);
            return Result::Failed;
        }
        // Last resort if even creating a GL sync failed. glFinish has no
        // timeout; this path is not used during normal native-fence rendering.
        if (!clearGlErrors())
            return Result::Failed;
        glFinish();
        return glGetError() == GL_NO_ERROR ? Result::Complete : Result::Failed;
    }

    // The caller owns the returned native fence fd, if one was exported.
    int exportOutput() noexcept {
        if (!nativeOutput_)
            return -1;
        EGLSyncKHR sync = create_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        if (sync != EGL_NO_SYNC_KHR) {
            glFlush(); // Materializes the native fence before duplicating it.
            const int fd = dup_(display_, sync);
            destroy_(display_, sync);
            if (fd >= 0)
                return fd;
        }
        nativeOutput_ = false;
        LOGW("SF sync: native output export failed");
        return -1;
    }

private:
    EGLDisplay display_ = EGL_NO_DISPLAY;
    PFNEGLCREATESYNCKHRPROC create_ = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_ = nullptr;
    PFNEGLWAITSYNCKHRPROC wait_ = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_ = nullptr;
    bool gpuWait_ = false;
    bool nativeOutput_ = false;
};

} // namespace sf_fence_sync

#endif /* SF_DRAW_SF_FENCE_SYNC_H */
