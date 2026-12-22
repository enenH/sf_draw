#pragma once

#include <cstddef>
#include <cstdint>

struct AIBinder;

namespace sf_composition {

struct Result {
    const char* step = "none";
    int32_t code = 0;
    explicit operator bool() const noexcept { return code == 0; }
};

namespace detail {
// Destruction must not undo a patch while an unsafe renderer/hook is live.
class SingleHandPatch {
public:
    SingleHandPatch() = default;
    SingleHandPatch(const SingleHandPatch&) = delete;
    SingleHandPatch& operator=(const SingleHandPatch&) = delete;
    Result install() noexcept;
    Result restore() noexcept;
    bool active() const noexcept { return written_; }
private:
    uintptr_t address_ = 0;
    uintptr_t page_ = 0;
    size_t pageSize_ = 0;
    uint32_t original_ = 0;
    uint32_t replacement_ = 0;
    int protection_ = 0;
    bool written_ = false;
};
} // namespace detail

// Worker-thread only. Uses the host's Binder implementation, never a bundled
// libbinder, private C++ layouts, shell commands, or a new Binder thread pool.
// The owner must restore AFTER draining its renderer/hooks, on every exit path.
// Destruction only releases the Binder reference: an unsafe hook teardown must
// be able to leave client composition enabled rather than change a live pipeline.
class Session {
public:
    Session() = default;
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Result begin() noexcept;
    Result refresh() noexcept;
    Result requestFrame() noexcept; // Worker only; schedule composition after input.
    Result restore() noexcept;
    // Read-only inspection also works from a diagnostic process. begin() only
    // permits a LOCAL SF object, so this API cannot enable an external service.
    Result query(bool& enabled) noexcept;
    bool local() const noexcept { return local_; }

private:
    Result connect() noexcept;
    Result write(bool enabled) noexcept;
    Result waitForReadback(bool expected, bool& enabled) noexcept;
    void publish() const noexcept;

    AIBinder* binder_ = nullptr;
    detail::SingleHandPatch patch_;
    bool patchAttempted_ = false;
    bool enableUnverified_ = false;
    bool local_ = false;
    bool originalKnown_ = false;
    bool original_ = false;
    bool last_ = false;
    bool restorePending_ = false;
    bool ready_ = false;
    bool restored_ = false;
};

// Lock-free, cached observation for injector status calls on a stopped SF
// thread. Never performs Binder I/O from dfm_sf_control().
uint64_t info() noexcept;

} // namespace sf_composition
