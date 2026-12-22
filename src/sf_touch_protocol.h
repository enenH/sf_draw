#pragma once

#include "sf_draw/sf_draw_api.h"
#include "sf_draw/sf_display_geometry.h"

#include <linux/input.h>
#include <algorithm>
#include <array>
#include <cstddef>

namespace sf_touch {

// Device-independent decoder. Unlike a last-position sampler, every completed
// SYN_REPORT preserves its DOWN/UP edges, even when both arrive in one read().
class Decoder {
public:
    static constexpr int kMaxSlots = 64;
    struct Contact {
        int tracking = -1;
        int x = 0, y = 0;
    };
    struct Range { int minX, maxX, minY, maxY; };

    bool configure(Range range, int slots, int baseId, bool singleTouch = false) {
        if (range.maxX <= range.minX || range.maxY <= range.minY ||
            slots < 1 || slots > kMaxSlots || baseId < 0)
            return false;
        range_ = range;
        count_ = slots;
        base_ = baseId;
        single_ = singleTouch;
        return true;
    }
    void seed(const std::array<Contact, kMaxSlots>& contacts, int slot) {
        current_ = previous_ = contacts;
        slot_ = slot >= 0 && slot < count_ ? slot : -1;
        dropping_ = false;
        for (int i = 0; i < count_; ++i)
            muted_[i] = current_[i].tracking >= 0;
    }
    void mute() {
        previous_ = current_;
        for (int i = 0; i < count_; ++i)
            muted_[i] = current_[i].tracking >= 0;
    }
    static SfDrawTouchEvent cancelEvent() {
        SfDrawTouchEvent event{};
        event.struct_size = sizeof(event);
        event.action = SF_DRAW_TOUCH_CANCEL;
        return event;
    }
    template<class Emit>
    bool consume(const input_event& event,
                 const sf_display_geometry::DisplayTransform& display, Emit&& emit) {
        if (event.type == EV_SYN && event.code == SYN_DROPPED) {
            emit(cancelEvent());
            dropping_ = true;
            return false;
        }
        if (dropping_)
            return event.type == EV_SYN && event.code == SYN_REPORT;
        if (event.type == EV_ABS && event.code == ABS_MT_SLOT && !single_)
            slot_ = event.value >= 0 && event.value < count_ ? event.value : -1;
        else if (slot_ >= 0 && event.type == EV_ABS) {
            auto& contact = current_[slot_];
            if (event.code == (single_ ? ABS_X : ABS_MT_POSITION_X))
                contact.x = event.value;
            if (event.code == (single_ ? ABS_Y : ABS_MT_POSITION_Y))
                contact.y = event.value;
            if (!single_ && event.code == ABS_MT_TRACKING_ID)
                contact.tracking = event.value;
        } else if (single_ && event.type == EV_KEY && event.code == BTN_TOUCH)
            current_[0].tracking = event.value ? 0 : -1;
        if (event.type != EV_SYN || event.code != SYN_REPORT)
            return false;
        for (int i = 0; i < count_; ++i) {
            const auto& now = current_[i];
            const auto& before = previous_[i];
            if (!muted_[i]) {
                if (before.tracking >= 0 && before.tracking != now.tracking)
                    emit(makeEvent(SF_DRAW_TOUCH_UP, i, before, display));
                if (now.tracking >= 0 && before.tracking != now.tracking)
                    emit(makeEvent(SF_DRAW_TOUCH_DOWN, i, now, display));
                else if (now.tracking >= 0 && (now.x != before.x || now.y != before.y))
                    emit(makeEvent(SF_DRAW_TOUCH_MOVE, i, now, display));
            }
            if (now.tracking < 0)
                muted_[i] = false;
        }
        previous_ = current_;
        return false;
    }

private:
    SfDrawTouchEvent makeEvent(uint32_t action, int slot, const Contact& contact,
                              const sf_display_geometry::DisplayTransform& display) const {
        double x = std::clamp((double(contact.x) - range_.minX) /
                             (double(range_.maxX) - range_.minX), 0.0, 1.0);
        double y = std::clamp((double(contact.y) - range_.minY) /
                             (double(range_.maxY) - range_.minY), 0.0, 1.0);
        const double px = x, py = y;
        switch (display.rotation & 3) {
        case 1: x = py; y = 1 - px; break;
        case 2: x = 1 - px; y = 1 - py; break;
        case 3: x = 1 - py; y = px; break;
        default: break;
        }
        // Installation rotation belongs to the compositor, never to evdev.
        return {sizeof(SfDrawTouchEvent), action, base_ + slot,
                float(x * std::max(0, display.logicalWidth - 1)),
                float(y * std::max(0, display.logicalHeight - 1)), 0, 0};
    }
    Range range_{};
    int count_ = 1, base_ = 0, slot_ = 0;
    bool single_ = false, dropping_ = false;
    std::array<Contact, kMaxSlots> current_{}, previous_{};
    std::array<bool, kMaxSlots> muted_{};
};
} // namespace sf_touch
