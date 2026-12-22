#pragma once

#include "sf_draw/sf_display_geometry.h"

#include <cstdint>

struct AIBinder;

namespace sf_display_info {

int primaryInstallOrientation() noexcept;

// Owned by the launch worker. Binder queries must never run on a queue hook
// or the renderer while SurfaceFlinger is waiting for that renderer.
class Session {
public:
    Session() = default;
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Leaves the caller's last valid transform intact on a transient failure.
    bool query(sf_display_geometry::DisplayTransform& display) noexcept;

private:
    bool queryWithOffset(sf_display_geometry::DisplayTransform& display,
                         uint32_t transactionOffset) noexcept;

    AIBinder* composer_ = nullptr;
    AIBinder* display_ = nullptr;
    int64_t displayId_ = 0;
    uint32_t transactionOffset_ = 0;
    int installOrientation_ = 0;
    bool installOrientationKnown_ = false;
};

} // namespace sf_display_info
