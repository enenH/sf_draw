#include "sf_touch_input.h"
#include "log.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <sys/ioctl.h>
#include <unistd.h>
#include <string>
#include <utility>

namespace sf_touch {
namespace {
bool bit(const unsigned long* bits, unsigned index) {
    constexpr unsigned size = sizeof(unsigned long) * 8;
    return (bits[index / size] >> (index % size)) & 1;
}
} // namespace

bool Input::Device::resync() {
    std::array<Decoder::Contact, Decoder::kMaxSlots> contacts{};
    input_absinfo x{}, y{}, slot{};
    if (single) {
        unsigned long keys[(KEY_MAX + 1) / (sizeof(long) * 8) + 1]{};
        if (ioctl(fd, EVIOCGABS(ABS_X), &x) || ioctl(fd, EVIOCGABS(ABS_Y), &y) ||
            ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
            return false;
        contacts[0] = {bit(keys, BTN_TOUCH) ? 0 : -1, x.value, y.value};
    } else {
        std::array<int, Decoder::kMaxSlots + 1> ids{}, xs{}, ys{};
        ids[0] = ABS_MT_TRACKING_ID;
        xs[0] = ABS_MT_POSITION_X;
        ys[0] = ABS_MT_POSITION_Y;
        const size_t bytes = size_t(slots + 1) * sizeof(int);
        if (ioctl(fd, EVIOCGMTSLOTS(bytes), ids.data()) < 0 ||
            ioctl(fd, EVIOCGMTSLOTS(bytes), xs.data()) < 0 ||
            ioctl(fd, EVIOCGMTSLOTS(bytes), ys.data()) < 0 ||
            ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slot) < 0)
            return false;
        for (int i = 0; i < slots; ++i)
            contacts[i] = {ids[i + 1], xs[i + 1], ys[i + 1]};
    }
    decoder.seed(contacts, single ? 0 : slot.value);
    return true;
}

bool Input::open() {
    close();
    return refresh();
}

bool Input::refresh() {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir("/dev/input"), closedir);
    if (!dir)
        return false;
    std::vector<std::string> paths;
    errno = 0;
    while (dirent* entry = readdir(dir.get()))
        if (std::strncmp(entry->d_name, "event", 5) == 0)
            paths.emplace_back(std::string("/dev/input/") + entry->d_name);
    if (errno != 0)
        return false;
    std::sort(paths.begin(), paths.end());
    // Keep each live decoder and its base pointer ID while discovering devices.
    // The vector index is the stable ID namespace; a disconnected index is reused.
    devices_.reserve(8);
    for (const auto& path : paths) {
        if (std::any_of(devices_.begin(), devices_.end(), [&](const Device& candidate) {
                return candidate.fd >= 0 && candidate.path == path;
            }))
            continue;
        size_t index = 0;
        while (index < devices_.size() && devices_[index].fd >= 0)
            ++index;
        if (index == 8)
            break;
        Device device;
        device.path = path;
        device.fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (device.fd < 0)
            continue;
        unsigned long abs[(ABS_MAX + 1) / (sizeof(long) * 8) + 1]{};
        unsigned long keys[(KEY_MAX + 1) / (sizeof(long) * 8) + 1]{};
        unsigned long props[(INPUT_PROP_MAX + 1) / (sizeof(long) * 8) + 1]{};
        input_absinfo x{}, y{}, slot{};
        const bool caps = ioctl(device.fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) >= 0 &&
                          ioctl(device.fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0;
        const bool direct = ioctl(device.fd, EVIOCGPROP(sizeof(props)), props) >= 0 &&
                            bit(props, INPUT_PROP_DIRECT);
        const bool mt = caps && bit(abs, ABS_MT_SLOT) && bit(abs, ABS_MT_TRACKING_ID) &&
                        bit(abs, ABS_MT_POSITION_X) && bit(abs, ABS_MT_POSITION_Y);
        device.single = !mt && caps && bit(abs, ABS_X) && bit(abs, ABS_Y) && bit(keys, BTN_TOUCH);
        bool valid = (direct || bit(keys, BTN_TOUCH)) && (mt || device.single);
        if (mt) {
            valid = valid && ioctl(device.fd, EVIOCGABS(ABS_MT_SLOT), &slot) == 0 &&
                    slot.minimum == 0 && slot.maximum < Decoder::kMaxSlots;
            device.slots = slot.maximum + 1;
        }
        valid = valid && ioctl(device.fd, EVIOCGABS(device.single ? ABS_X : ABS_MT_POSITION_X), &x) == 0 &&
                ioctl(device.fd, EVIOCGABS(device.single ? ABS_Y : ABS_MT_POSITION_Y), &y) == 0 &&
                device.decoder.configure({x.minimum, x.maximum, y.minimum, y.maximum},
                    device.slots, static_cast<int>(index) * Decoder::kMaxSlots, device.single) &&
                device.resync();
        if (!valid) {
            ::close(device.fd);
            continue;
        }
        LOGI("SF touch: opened %s slots=%d range=[%d,%d]x[%d,%d]", path.c_str(),
             device.slots, x.minimum, x.maximum, y.minimum, y.maximum);
        if (index == devices_.size())
            devices_.push_back(std::move(device));
        else
            devices_[index] = std::move(device);
    }
    return devices() != 0;
}

void Input::close() {
    for (auto& device : devices_)
        if (device.fd >= 0)
            ::close(device.fd);
    devices_.clear();
    pointer_ = -1;
}

size_t Input::devices() const {
    return static_cast<size_t>(std::count_if(devices_.begin(), devices_.end(),
        [](const Device& device) { return device.fd >= 0; }));
}

void Input::cancel(const SfDrawApi* api) {
    const auto event = Decoder::cancelEvent();
    api->submit_touch(&event);
    pointer_ = -1;
    for (auto& device : devices_)
        device.decoder.mute();
}

uint64_t Input::poll(const SfDrawApi* api,
                     const sf_display_geometry::DisplayTransform& display) {
    if (display.logicalWidth <= 0 || display.logicalHeight <= 0)
        return 0;
    uint64_t submitted = 0;
    for (size_t deviceIndex = 0; deviceIndex < devices_.size(); ++deviceIndex) {
        auto& device = devices_[deviceIndex];
        if (device.fd < 0)
            continue;
        bool failed = false, overflow = false;
        input_event events[64];
        // Bound each pass so an event flood cannot starve stop or geometry updates.
        for (int batch = 0; batch < 8; ++batch) {
            const ssize_t bytes = ::read(device.fd, events, sizeof(events));
            if (bytes < 0 && errno == EINTR)
                continue;
            if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                break;
            if (bytes <= 0 || size_t(bytes) > sizeof(events) || size_t(bytes) % sizeof(input_event)) {
                failed = true;
                break;
            }
            for (size_t i = 0; i < size_t(bytes) / sizeof(input_event); ++i) {
                const bool resync = device.decoder.consume(events[i], display,
                    [&](const SfDrawTouchEvent& event) {
                        if (overflow)
                            return;
                        if (event.action == SF_DRAW_TOUCH_CANCEL) {
                            cancel(api);
                            return;
                        }
                        const int32_t result = api->submit_touch(&event);
                        if (result == SF_DRAW_OK) {
                            ++submitted;
                            if (event.action == SF_DRAW_TOUCH_DOWN && pointer_ < 0)
                                pointer_ = event.pointer_id;
                            if (event.action == SF_DRAW_TOUCH_UP && pointer_ == event.pointer_id)
                                pointer_ = -1;
                        } else
                            overflow = true;
                    });
                if (resync && !device.resync()) {
                    failed = true;
                    break;
                }
            }
            if (failed || overflow)
                break;
        }
        if (failed || overflow) {
            const int32_t first = static_cast<int32_t>(deviceIndex) * Decoder::kMaxSlots;
            if (overflow || (pointer_ >= first && pointer_ < first + Decoder::kMaxSlots))
                cancel(api);
            else
                device.decoder.mute();
            if (failed) {
                LOGW("SF touch: device disconnected/unreadable; cancelling gesture");
                ::close(device.fd);
                device.fd = -1;
            }
        }
    }
    return submitted;
}
} // namespace sf_touch
