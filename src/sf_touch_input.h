#pragma once

#include "sf_touch_protocol.h"
#include <string>
#include <vector>

namespace sf_touch {
// Owned exclusively by the SF launch worker. Passive evdev reader, matching
// the reference project: no EVIOCGRAB, input injection, or OS input suppression.
class Input {
public:
    ~Input() { close(); }
    Input() = default;
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;
    bool open();
    bool refresh();
    void close();
    size_t devices() const;
    uint64_t poll(const SfDrawApi* api,
                  const sf_display_geometry::DisplayTransform& display);
    void cancel(const SfDrawApi* api);
private:
    struct Device {
        int fd = -1, slots = 1;
        bool single = false;
        std::string path;
        Decoder decoder;
        bool resync();
    };
    std::vector<Device> devices_;
    int32_t pointer_ = -1;
};
} // namespace sf_touch
