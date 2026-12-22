#ifndef SF_DRAW_API_H
#define SF_DRAW_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SF_DRAW_ABI_VERSION 1u
#define SF_DRAW_ENTRY_SYMBOL "sf_draw_get_api"

struct AHardwareBuffer;

/* Fixed-width return values; no C++ objects or exceptions cross this ABI. */
enum {
    SF_DRAW_OK = 0,
    SF_DRAW_INVALID_ARGUMENT = -1,
    SF_DRAW_ALREADY_STARTED = -2,
    SF_DRAW_START_FAILED = -3,
    SF_DRAW_STOP_FAILED = -4,
    SF_DRAW_INTERNAL_ERROR = -5,
    SF_DRAW_NOT_STARTED = -6,
    SF_DRAW_INPUT_OVERFLOW = -7 /* Queue reset; current gesture cancelled. */
};

enum {
    SF_DRAW_UNCHANGED = 0, /* No target writes. Keep the original input fence. */
    SF_DRAW_SUBMITTED = 1, /* output_fence_fd owns a new completion fence. */
    SF_DRAW_COMPLETE = 2,  /* Writes completed; output_fence_fd is -1. */
    SF_DRAW_FAILED = 3     /* Completion unknown: do not present/reuse buffer. */
};

typedef struct SfDrawOptions {
    uint32_t struct_size;     /* Set to sizeof(SfDrawOptions). */
    uint32_t context_count;   /* 0: automatic, 1..16: explicit. */
    float font_size;          /* Pixels, > 0 and <= 512. */
    const char* font_path;    /* Copied; NULL: /system/fonts/NotoSansCJK-Regular.ttc. */
} SfDrawOptions;

enum {
    SF_DRAW_TOUCH_DOWN = 0,
    SF_DRAW_TOUCH_MOVE = 1,
    SF_DRAW_TOUCH_UP = 2,
    SF_DRAW_TOUCH_CANCEL = 3,
    SF_DRAW_TOUCH_SCROLL = 4
};

/* Logical display pixels, after input rotation, NOT panel installation rotation.
 * Stable nonnegative pointer IDs; the first finger owns the ImGui pointer until
 * UP/CANCEL. Other fingers never move or release that pointer. A host should
 * cancel on focus loss, device removal, dropped events and geometry changes.
 * SCROLL uses wheel_x/y in wheel notches (positive y scrolls up).
 * CANCEL ignores all fields except struct_size/action and never clicks a widget. */
typedef struct SfDrawTouchEvent {
    uint32_t struct_size;
    uint32_t action;
    int32_t pointer_id;
    float x, y;
    float wheel_x, wheel_y;
} SfDrawTouchEvent;

enum {
    SF_DRAW_INPUT_POINTER_DOWN = 1u << 0,
    SF_DRAW_INPUT_CAPTURE_MOUSE = 1u << 1,
    SF_DRAW_INPUT_CAPTURE_KEYBOARD = 1u << 2,
    SF_DRAW_INPUT_WANT_TEXT = 1u << 3
};

/* Snapshot from the most recent ImGui frame. Capture flags are advisory: the
 * host owns input routing. Pending events need more host-rendered frames,
 * including after UP (ImGui preserves fast DOWN/UP across separate frames). */
typedef struct SfDrawInputState {
    uint32_t struct_size;
    uint32_t flags;
    uint32_t pending_events;
    uint32_t reserved;
    float mouse_x, mouse_y;
    int32_t display_width, display_height;
    uint64_t accepted_events;
    uint64_t dropped_events;
} SfDrawInputState;

typedef struct SfDrawApi {
    uint32_t abi_version;
    uint32_t struct_size;

    /* NULL options: one context, 25px, NotoSansCJK-Regular.ttc (SC face 2).
     * Starts the library-owned Dear ImGui Demo. No rendering starts in dlopen().
     * Call stop() after every attempted start, including a failed start. */
    int32_t (*start)(const SfDrawOptions* options);

    /* For a C-API-only host: stop all callers, stop(), then dlclose() on OK.
     * If launched through the SF runtime, use its loader to stop and retain
     * this DSO for SF's lifetime (Binder/hook callbacks may still reference it).
     * Failure requires retaining the library and unresolved buffers/resources.
     * The API serializes calls, but cannot protect calls after dlclose(). */
    int32_t (*stop)(void);

    /* 1: ready, 0: stopped/unhealthy, negative: internal error. */
    int32_t (*ready)(void);

    /* Clockwise quarter turns (0..3). width=height=0 selects buffer geometry.
     * start() resets geometry; set it after start for each active display.
     * One renderer/display configuration per loaded library. */
    int32_t (*set_display_transform)(int32_t width, int32_t height,
                                     int32_t rotation, int32_t install_orientation);

    /* Host-owned, single-layer, non-protected RGBA8888/RGBX8888 buffer with
     * GPU_COLOR_OUTPUT. Borrows buffer and input fence until return.
     * input_fence_fd is never closed here. output_fence_fd is initialized to -1;
     * NULL requests synchronous completion. A returned fd belongs to the host.
     * transform_hint: HAL_TRANSFORM_* bits (0..7), or -1 if unavailable.
     * frame_number: optional host sequence, 0 if unavailable.
     * Invalid/stopped submissions are UNCHANGED. This call waits for submission
     * even with an output fence; it is not guaranteed to return in bounded time. */
    int32_t (*render_buffer)(struct AHardwareBuffer* buffer, int32_t input_fence_fd,
                            int32_t* output_fence_fd, int32_t transform_hint,
                            uint64_t frame_number);

    /* Optional append-only ABI 1 extension. Check struct_size before accessing
     * these fields when loading an older library. No ImGui calls on the caller
     * thread. MOVE events may coalesce; DOWN/UP ordering is preserved. */
    int32_t (*submit_touch)(const SfDrawTouchEvent* event);
    int32_t (*get_input_state)(SfDrawInputState* state);
} SfDrawApi;

typedef const SfDrawApi* (*SfDrawGetApiFn)(uint32_t abi_version);

/* Rendering API entry. The merged DSO also exports its SF launch/control entry.
 * NULL means unsupported ABI. The immutable table
 * and its functions remain valid only while the dlopen handle is retained. */
__attribute__((visibility("default")))
const SfDrawApi* sf_draw_get_api(uint32_t abi_version);

#ifdef __cplusplus
}
#endif

#endif
