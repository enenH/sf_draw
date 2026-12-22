#ifndef SF_DRAW_SF_IMPORT_CACHE_H
#define SF_DRAW_SF_IMPORT_CACHE_H

#include "sf_draw/sf_buffer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace sf_import_cache {

// Owned exclusively by the private EGL thread. Call clear() with that context
// current before destroying it: a static destructor cannot safely release GL.
// The retained AHB reference makes pointer identity safe against address reuse.
template <typename Resource, size_t Capacity = 8,
          uint64_t ByteBudget = 128ull * 1024 * 1024,
          uint64_t ColdAfterRequests = Capacity * 4>
class Cache {
    static_assert(Capacity > 0 && ByteBudget > 0 && ColdAfterRequests > 0);
    static_assert(std::is_nothrow_default_constructible_v<Resource> &&
                  std::is_nothrow_move_assignable_v<Resource>);

public:
    using Create = bool (*)(AHardwareBuffer*, Resource&) noexcept;
    using Destroy = void (*)(Resource&) noexcept;
    struct Acquisition {
        Resource* resource = nullptr;
        bool importFailed = false;
    };

    Cache() = default;
    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;

    Acquisition acquire(AHardwareBuffer* buffer,
                        const sf_buffer::BufferInfo& info,
                        Create create) noexcept {
        ++serial_;
        uint64_t bytes = 0;
        if (!buffer || !create || !charge(info, bytes) || hasRetired())
            return {};

        for (auto& entry : entries_) {
            if (entry.buffer != buffer)
                continue;
            if (!sameLayout(entry.info, info)) {
                // An unexpected description change must never reuse old GL
                // attachments. Retire first; retry only after collection.
                entry.retired = true;
                return {};
            }
            entry.lastUse = serial_;
            return {&entry.resource, false};
        }

        if (size_ < Capacity && bytes <= ByteBudget - bytes_) {
            for (auto& entry : entries_) {
                if (entry.buffer)
                    continue;
                AHardwareBuffer_acquire(buffer);
                entry.buffer = buffer;
                entry.info = info;
                entry.bytes = bytes;
                entry.lastUse = serial_;
                ++size_;
                bytes_ += bytes;
                if (create(buffer, entry.resource))
                    return {&entry.resource, false};
                // Partial EGL/GL objects also require deferred destruction.
                entry.retired = true;
                return {nullptr, true};
            }
        }

        // Do not turn an active pool larger than the cache into per-frame
        // import/destruction churn. Bypass new buffers while every entry is
        // hot. Cold entries can be reclaimed after the response is published.
        std::array<bool, Capacity> victims{};
        size_t freeSlots = Capacity - size_;
        uint64_t remainingBytes = bytes_;
        while (freeSlots == 0 || bytes > ByteBudget - remainingBytes) {
            size_t oldest = Capacity;
            for (size_t index = 0; index < Capacity; ++index) {
                const auto& entry = entries_[index];
                if (!entry.buffer || victims[index] ||
                    serial_ - entry.lastUse < ColdAfterRequests)
                    continue;
                if (oldest == Capacity ||
                    entry.lastUse < entries_[oldest].lastUse)
                    oldest = index;
            }
            if (oldest == Capacity)
                return {}; // Commit no partial eviction plan.
            victims[oldest] = true;
            ++freeSlots;
            remainingBytes -= entries_[oldest].bytes;
        }
        for (size_t index = 0; index < Capacity; ++index)
            if (victims[index])
                entries_[index].retired = true;
        // No uncached one-frame fallback: it would reintroduce the stall.
        // Retired entries still count toward BOTH bounds until collected.
        return {};
    }

    bool hasRetired() const noexcept {
        for (const auto& entry : entries_)
            if (entry.retired)
                return true;
        return false;
    }

    void collectRetired(Destroy destroy) noexcept {
        for (auto& entry : entries_)
            if (entry.retired)
                release(entry, destroy);
    }

    void clear(Destroy destroy) noexcept {
        for (auto& entry : entries_)
            if (entry.buffer)
                release(entry, destroy);
        serial_ = 0;
    }

    size_t size() const noexcept { return size_; }
    uint64_t bytes() const noexcept { return bytes_; }

private:
    struct Entry {
        AHardwareBuffer* buffer = nullptr;
        sf_buffer::BufferInfo info{};
        Resource resource{};
        uint64_t bytes = 0;
        uint64_t lastUse = 0;
        bool retired = false;
    };

    static bool sameLayout(const sf_buffer::BufferInfo& a,
                           const sf_buffer::BufferInfo& b) noexcept {
        return a.width == b.width && a.height == b.height &&
               a.stride == b.stride && a.format == b.format && a.usage == b.usage;
        // Frame number/rotation change content/coordinates, not the allocation.
    }

    static bool charge(const sf_buffer::BufferInfo& info,
                       uint64_t& bytes) noexcept {
        if (!info.width || !info.height || info.stride < info.width ||
            (info.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM &&
             info.format != AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM &&
             info.format != AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM))
            return false;
        // Logical RGBA pixel-storage budget, not vendor GPU accounting.
        // Multiply by four only after checking the budget to avoid overflow.
        const uint64_t pixels = uint64_t{info.stride} * info.height;
        if (pixels > ByteBudget / 4)
            return false;
        bytes = pixels * 4;
        return true;
    }

    void release(Entry& entry, Destroy destroy) noexcept {
        destroy(entry.resource);
        AHardwareBuffer_release(entry.buffer); // GL/EGL references go first.
        bytes_ -= entry.bytes;
        --size_;
        entry = {};
    }

    std::array<Entry, Capacity> entries_{};
    uint64_t serial_ = 0;
    uint64_t bytes_ = 0;
    size_t size_ = 0;
};

} // namespace sf_import_cache

#endif
