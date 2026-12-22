#include <sf_draw/sf_draw_api.h>

#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Fit the upstream Demo's initial position (650, 20) and size (550, 680). */
enum { TEST_WIDTH = 1280, TEST_HEIGHT = 800 };

static int check(int condition, const char* message) {
    if (!condition)
        fprintf(stderr, "FAIL: %s\n", message);
    return condition;
}

static int probe(const SfDrawApi* api, SfDrawGetApiFn get_api) {
    SfDrawOptions invalid = {0};
    SfDrawInputState input = {0};
    input.struct_size = sizeof(input);
    int32_t output_fence = 123;
    return check(get_api(0) == NULL && get_api(SF_DRAW_ABI_VERSION + 1) == NULL,
                 "unsupported ABI must be rejected") &&
           check(api->ready() == 0, "dlopen must not start a renderer") &&
           check(api->submit_touch(NULL) == SF_DRAW_NOT_STARTED,
                 "stopped renderer rejects input") &&
           check(api->get_input_state(&input) == SF_DRAW_OK && input.flags == 0 &&
                 input.pending_events == 0, "idle input snapshot") &&
           check(api->start(&invalid) == SF_DRAW_INVALID_ARGUMENT,
                 "undersized options must be rejected") &&
           check(api->set_display_transform(-1, 360, 0, 0) == SF_DRAW_INVALID_ARGUMENT,
                 "invalid geometry must be rejected") &&
           check(api->render_buffer(NULL, -1, &output_fence, -1, 0) == SF_DRAW_UNCHANGED &&
                 output_fence == -1, "invalid buffer must not submit or return a fence") &&
           check(api->stop() == SF_DRAW_OK && api->stop() == SF_DRAW_OK,
                 "stop before start must be idempotent");
}

static int fill_buffer(AHardwareBuffer* buffer, int* input_fence) {
    AHardwareBuffer_Desc desc = {0};
    AHardwareBuffer_describe(buffer, &desc);
    void* memory = NULL;
    *input_fence = -1;
    if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                             -1, NULL, &memory) != 0)
        return 0;
    unsigned char* pixels = memory;
    for (uint32_t y = 0; y < desc.height; ++y) {
        for (uint32_t x = 0; x < desc.width; ++x) {
            unsigned char* p = pixels + ((size_t)y * desc.stride + x) * 4;
            p[0] = 18; p[1] = 22; p[2] = 30; p[3] = 255;
        }
    }
    return AHardwareBuffer_unlock(buffer, input_fence) == 0;
}

/* Consumes the output fence. Reading also confirms GPU completion. */
static int verify_and_write(const char* path, AHardwareBuffer* buffer, int fence) {
    AHardwareBuffer_Desc desc = {0};
    AHardwareBuffer_describe(buffer, &desc);
    void* memory = NULL;
    int locked = AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                                      fence, NULL, &memory);
    if (fence >= 0)
        close(fence);
    if (locked != 0)
        return 0;

    const unsigned char* pixels = memory;
    size_t changed = 0;
    FILE* file = fopen(path, "wb");
    int ok = file != NULL;
    if (file) {
        ok = fprintf(file, "P6\n%u %u\n255\n", desc.width, desc.height) > 0;
        for (uint32_t y = 0; y < desc.height; ++y) {
            for (uint32_t x = 0; x < desc.width; ++x) {
                const unsigned char* p = pixels + ((size_t)y * desc.stride + x) * 4;
                if (p[0] != 18 || p[1] != 22 || p[2] != 30)
                    ++changed;
                if (ok)
                    ok = fwrite(p, 1, 3, file) == 3;
            }
        }
        if (fclose(file) != 0)
            ok = 0;
    }
    ok = check(changed > 1000, "overlay must change the test buffer") && ok;
    ok = check(pixels[0] == 18 && pixels[1] == 22 && pixels[2] == 30,
               "background outside overlay must remain intact") && ok;
    if (AHardwareBuffer_unlock(buffer, NULL) != 0)
        ok = 0;
    return ok;
}

/* A stop failure means dlclose is unsafe. Exit this isolated test process
 * without running destructors or releasing buffers of unknown completion. */
static void stop_or_exit(const SfDrawApi* api) {
    if (api->stop() != SF_DRAW_OK) {
        fprintf(stderr, "Renderer cleanup failed; retaining module until process exit\n");
        _Exit(1);
    }
}

static int input_frames(const SfDrawApi* api, AHardwareBuffer* buffer, int count) {
    for (int i = 0; i < count; ++i) {
        int fence = -1;
        if (!fill_buffer(buffer, &fence))
            return 0;
        int result = api->render_buffer(buffer, fence, NULL, -1, 0);
        if (fence >= 0)
            close(fence);
        if (result == SF_DRAW_FAILED)
            _Exit(1);
        if (result != SF_DRAW_COMPLETE)
            return 0;
    }
    return 1;
}

static int input_test(const SfDrawApi* api, AHardwareBuffer* buffer) {
    SfDrawTouchEvent event = {sizeof(event), SF_DRAW_TOUCH_DOWN, 3, 800, 100, 0, 0};
    SfDrawTouchEvent invalid = event;
    invalid.x = NAN;
    if (!check(api->submit_touch(&invalid) == SF_DRAW_INVALID_ARGUMENT,
               "nonfinite touch coordinates rejected") ||
        !check(api->submit_touch(&event) == SF_DRAW_OK && input_frames(api, buffer, 3),
               "C ABI touch down"))
        return 0;
    SfDrawInputState state = {0};
    state.struct_size = sizeof(state);
    if (!check(api->get_input_state(&state) == SF_DRAW_OK &&
               (state.flags & SF_DRAW_INPUT_POINTER_DOWN) &&
               (state.flags & SF_DRAW_INPUT_CAPTURE_MOUSE) &&
               state.mouse_x == 800 && state.mouse_y == 100,
               "ImGui receives the C ABI touch and captures Demo"))
        return 0;
    event.pointer_id = 4; event.x = 200; event.y = 200;
    if (api->submit_touch(&event) != SF_DRAW_OK)
        return 0;
    event.action = SF_DRAW_TOUCH_UP;
    if (api->submit_touch(&event) != SF_DRAW_OK || !input_frames(api, buffer, 3))
        return 0;
    if (!check(api->get_input_state(&state) == SF_DRAW_OK &&
               (state.flags & SF_DRAW_INPUT_POINTER_DOWN) && state.mouse_x == 800,
               "secondary touch cannot release/move primary"))
        return 0;
    event.action = SF_DRAW_TOUCH_CANCEL;
    if (api->submit_touch(&event) != SF_DRAW_OK || !input_frames(api, buffer, 4))
        return 0;
    if (!check(api->get_input_state(&state) == SF_DRAW_OK && state.pending_events == 0 &&
               !(state.flags & SF_DRAW_INPUT_POINTER_DOWN), "cancel drains input without latching"))
        return 0;
    /* Leave a queued DOWN for stop/restart to discard. */
    event.action = SF_DRAW_TOUCH_DOWN;
    return api->submit_touch(&event) == SF_DRAW_OK;
}

static int render_test(const SfDrawApi* api, const char* path) {
    SfDrawOptions missing_font = {sizeof(SfDrawOptions), 1, 25.0f,
                                  "/__sf_draw_load_test_missing_font__.ttf"};
    int failed_start_ok = check(api->start(&missing_font) == SF_DRAW_START_FAILED &&
                               api->ready() == 0, "failed startup must report failure");
    stop_or_exit(api);
    if (!failed_start_ok)
        return 0;

    AHardwareBuffer_Desc request = {0};
    request.width = TEST_WIDTH;
    request.height = TEST_HEIGHT;
    request.layers = 1;
    request.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    request.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                    AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                    AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                    AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    AHardwareBuffer* buffer = NULL;
    if (!check(AHardwareBuffer_allocate(&request, &buffer) == 0,
               "allocate owned test buffer"))
        return 0;

    int ok = 1;
    /* Exercise stop/restart plus asynchronous and synchronous completion. */
    for (int cycle = 0; ok && cycle < 2; ++cycle) {
        SfDrawOptions options = {sizeof(SfDrawOptions), 1, 25.0f, NULL};
        int32_t started = api->start(cycle == 0 ? NULL : &options);
        ok = check(started == SF_DRAW_OK, "renderer startup (see logcat -s sf_draw)");
        if (ok)
            ok = check(api->ready() == 1 && api->start(NULL) == SF_DRAW_ALREADY_STARTED,
                       "ready state and duplicate start");
        if (ok)
            ok = check(api->set_display_transform(TEST_WIDTH, TEST_HEIGHT, 0, 0) == SF_DRAW_OK,
                       "set display geometry");

        int input_fence = -1;
        if (ok)
            ok = check(fill_buffer(buffer, &input_fence), "initialize test buffer");
        int32_t output_fence = -1;
        if (ok) {
            int32_t result = api->render_buffer(buffer, input_fence,
                cycle == 0 ? &output_fence : NULL, -1, (uint64_t)cycle + 1);
            if (result == SF_DRAW_FAILED) {
                fprintf(stderr, "Completion unknown; retaining buffer until process exit\n");
                _Exit(1);
            }
            if (input_fence >= 0)
                ok = check(fcntl(input_fence, F_GETFD) != -1, "input fence is borrowed");
            ok = check((result == SF_DRAW_SUBMITTED && cycle == 0 && output_fence >= 0) ||
                       (result == SF_DRAW_COMPLETE && output_fence == -1),
                       "render completion and output fence") && ok;
            if (ok)
                printf("frame %d: %s, output fence %s\n", cycle + 1,
                       result == SF_DRAW_SUBMITTED ? "Submitted" : "Complete",
                       output_fence >= 0 ? "present" : "none");
        }
        if (input_fence >= 0)
            close(input_fence);
        if (ok) {
            ok = verify_and_write(path, buffer, output_fence);
            output_fence = -1;
        }
        if (output_fence >= 0)
            close(output_fence);
        if (ok)
            ok = input_test(api, buffer);
        stop_or_exit(api);
        ok = check(api->ready() == 0, "renderer stopped") && ok;
    }
    AHardwareBuffer_release(buffer);
    return ok;
}

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "Usage: %s /absolute/path/libsf_draw.so [output.ppm | --probe]\n",
                argv[0]);
        return 2;
    }
    const int probe_only = argc == 3 && strcmp(argv[2], "--probe") == 0;
    const char* output_path = argc == 3 ? argv[2] : "sf_draw.ppm";

    /* Reopen after shutdown to verify that the module returns to an idle state. */
    for (int load = 0; load < 2; ++load) {
        void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!library) {
            fprintf(stderr, "dlopen: %s\n", dlerror());
            return 1;
        }
        dlerror();
        void* symbol = dlsym(library, SF_DRAW_ENTRY_SYMBOL);
        const char* error = dlerror();
        if (error || !symbol) {
            fprintf(stderr, "dlsym: %s\n", error ? error : "null entry");
            dlclose(library);
            return 1;
        }
        SfDrawGetApiFn get_api = NULL;
        _Static_assert(sizeof(get_api) == sizeof(symbol), "Android function pointer size");
        memcpy(&get_api, &symbol, sizeof(get_api));
        const SfDrawApi* api = get_api(SF_DRAW_ABI_VERSION);
        int valid = api && api->abi_version == SF_DRAW_ABI_VERSION &&
                    api->struct_size >= sizeof(SfDrawApi) && api->start && api->stop &&
                    api->ready && api->set_display_transform && api->render_buffer &&
                    api->submit_touch && api->get_input_state;
        if (!check(valid, "complete compatible API table")) {
            dlclose(library);
            return 1;
        }
        int ok = probe(api, get_api);
        if (ok && !probe_only && load == 0)
            ok = render_test(api, output_path);
        stop_or_exit(api);
        if (dlclose(library) != 0) {
            fprintf(stderr, "dlclose: %s\n", dlerror());
            return 1;
        }
        if (!ok)
            return 1;
    }
    puts(probe_only ? "PASS: dlopen / ABI / idle lifecycle / dlclose / reload" :
         "PASS: dlopen / ABI / failed-start cleanup / render / fences / touch / restart / dlclose / reload");
    return 0;
}
