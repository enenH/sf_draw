#include "sf_draw/sf_draw_api.h"
#include "sf_composition.h"
#include "sf_hook_backend.h"
#include "sf_hot_reload.h"
#include "sf_queue_hook.h"
#include "sf_display_info.h"
#include "sf_touch_input.h"
#include "driver.h"
#include "log.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace {

using sf_hot_reload::Failure;
using sf_hot_reload::Operation;
using sf_hot_reload::Stage;
using State = sf_hot_reload::State;

constexpr size_t kMaxArguments = 8192;

std::atomic<State> gState{State::Idle};
std::atomic<bool> gStopRequested{false};
std::atomic<bool> gWorkerDone{true};
std::atomic<bool> gCallbackFailed{false};
std::atomic<uint64_t> gToken{0};
std::atomic<uint64_t> gNextToken{0};
std::atomic<uint64_t> gFrames{0};
std::atomic<uint64_t> gDiagnostic{sf_hot_reload::packDiagnostic(Stage::None)};
std::atomic<uint64_t> gCleanupDiagnostic{sf_hot_reload::packDiagnostic(Stage::None)};
std::atomic<const SfDrawApi*> gApi{nullptr};
std::atomic<uint64_t> gTouchEvents{0}, gTouchState{0};
std::atomic<uint32_t> gTouchDevices{0};

// Only injector control calls touch this registry. The renderer worker never
// takes its mutex, because the injector calls control while SF is stopped.
std::mutex gRegistryMutex;
uintptr_t gResidentHandle = 0;
uintptr_t gActiveHandle = 0;
std::string gIdentity;
std::string gArguments;

void setDiagnostic(Stage stage, Failure failure = Failure::None,
                   int32_t nativeCode = 0) noexcept {
    gDiagnostic.store(sf_hot_reload::packDiagnostic(stage, failure, nativeCode),
                      std::memory_order_release);
}

void setCleanupDiagnostic(Stage stage, Failure failure = Failure::None,
                          int32_t nativeCode = 0) noexcept {
    gCleanupDiagnostic.store(
        sf_hot_reload::packDiagnostic(stage, failure, nativeCode),
        std::memory_order_release);
}

bool validIdentity(const char* identity) noexcept {
    if (!identity || strnlen(identity, sf_hot_reload::kIdentityLength + 1) !=
                         sf_hot_reload::kIdentityLength)
        return false;
    for (size_t index = 0; index < sf_hot_reload::kIdentityLength; ++index) {
        const char ch = identity[index];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
            return false;
    }
    return true;
}

sf_queue_hook::BufferResult renderBuffer(AHardwareBuffer* buffer,
                                         const sf_queue_hook::BufferInfo& info,
                                         int inputFenceFd,
                                         int* outputFenceFd) noexcept {
    using Result = sf_queue_hook::BufferResult;
    if (outputFenceFd)
        *outputFenceFd = -1;

    const SfDrawApi* api = gApi.load(std::memory_order_acquire);
    if (!api)
        return Result::Unchanged;

    const int32_t result = api->render_buffer(
        buffer, inputFenceFd, outputFenceFd, info.transformHint, info.frameNumber);
    switch (result) {
    case SF_DRAW_UNCHANGED:
        return Result::Unchanged;
    case SF_DRAW_SUBMITTED:
        if (!outputFenceFd || *outputFenceFd < 0) {
            gCallbackFailed.store(true, std::memory_order_release);
            return Result::Failed;
        }
        gFrames.fetch_add(1, std::memory_order_relaxed);
        return Result::Submitted;
    case SF_DRAW_COMPLETE:
        if (outputFenceFd && *outputFenceFd >= 0) {
            gCallbackFailed.store(true, std::memory_order_release);
            return Result::Failed;
        }
        gFrames.fetch_add(1, std::memory_order_relaxed);
        return Result::Complete;
    case SF_DRAW_FAILED:
    default:
        gCallbackFailed.store(true, std::memory_order_release);
        return Result::Failed;
    }
}

bool cleanup(const SfDrawApi* api,
             sf_composition::Session& composition,
             bool compositionAttempted, bool rendererAttempted,
             bool hookAttempted) noexcept {
    if (hookAttempted || sf_queue_hook::installed()) {
        setCleanupDiagnostic(Stage::RestoreHook);
        if (!sf_queue_hook::uninstall()) {
            setCleanupDiagnostic(Stage::RestoreHook, Failure::HookRestore);
            LOGE("SF runtime: queue hook restoration failed; retaining renderer");
            return false;
        }
    }

    if (rendererAttempted && api) {
        setCleanupDiagnostic(Stage::StopRenderer);
        if (api->stop() != SF_DRAW_OK) {
            setCleanupDiagnostic(Stage::StopRenderer, Failure::RendererStop);
            LOGE("SF runtime: renderer stop failed; retaining composition mode");
            return false;
        }
    }
    gApi.store(nullptr, std::memory_order_release);
    // The merged DSO owns both this worker and pinned Binder/hook callbacks.
    // Stop releases runtime resources, but must never dlclose its own image.

    if (compositionAttempted) {
        setCleanupDiagnostic(Stage::RestoreComposition);
        const sf_composition::Result result = composition.restore();
        if (!result) {
            setCleanupDiagnostic(Stage::RestoreComposition,
                                 Failure::CompositionRestore, result.code);
            LOGE("SF runtime: composition restore failed at %s (%d)",
                 result.step, result.code);
            return false;
        }
    }
    setCleanupDiagnostic(Stage::RestoreComposition);
    return true;
}

void worker(uint64_t token) noexcept {
    sf_composition::Session composition;
    sf_display_info::Session displaySession;
    sf_display_geometry::DisplayTransform display;
    sf_touch::Input touch;
    bool compositionAttempted = false;
    bool rendererAttempted = false;
    bool hookAttempted = false;
    const SfDrawApi* api = nullptr;

    auto finishFailure = [&](Failure failure, Stage stage,
                             int32_t nativeCode = 0) noexcept {
        setDiagnostic(stage, failure, nativeCode);
        touch.close();
        gTouchDevices.store(0, std::memory_order_relaxed);
        gTouchState.store(0, std::memory_order_relaxed);
        const bool safe = cleanup(api, composition, compositionAttempted,
                                  rendererAttempted, hookAttempted);
        gWorkerDone.store(true, std::memory_order_release);
        gState.store(safe ? State::Failed : State::Unsafe,
                     std::memory_order_release);
    };

    try {
        setDiagnostic(Stage::ClientComposition);
        compositionAttempted = true;
        const sf_composition::Result begin = composition.begin();
        if (!begin) {
            finishFailure(Failure::ClientComposition, Stage::ClientComposition,
                          begin.code);
            return;
        }

        api = sf_draw_get_api(SF_DRAW_ABI_VERSION);
        if (!api || api->abi_version != SF_DRAW_ABI_VERSION ||
            api->struct_size < sizeof(SfDrawApi) || !api->start || !api->stop ||
            !api->set_display_transform || !api->render_buffer ||
            !api->submit_touch || !api->get_input_state) {
            finishFailure(Failure::RendererStart, Stage::Renderer);
            return;
        }

        setDiagnostic(Stage::Display);
        if (!displaySession.query(display)) {
            finishFailure(Failure::DisplayQuery, Stage::Display);
            return;
        }
        setDiagnostic(Stage::Touch);
        if (!touch.open()) {
            // Same restricted, thread-local group grant as the reference SF
            // host. No credential changes to unrelated SF threads.
            long grantResult = 0;
            const bool driverReady = dfm::probe_module(dfm::ModuleRequirement::SurfaceFlinger) ==
                                     dfm::ModuleState::Ready;
            const bool granted = driverReady && dfm::acquire_surfaceflinger_groups(grantResult);
            dfm::close();
            if (!granted || !touch.open()) {
                finishFailure(granted ? Failure::TouchInit : Failure::GroupGrant,
                              Stage::Touch, static_cast<int32_t>(grantResult));
                return;
            }
        }
        gTouchDevices.store(static_cast<uint32_t>(touch.devices()), std::memory_order_relaxed);
        setDiagnostic(Stage::Renderer);
        rendererAttempted = true;
        if (api->start(nullptr) != SF_DRAW_OK) {
            finishFailure(Failure::RendererStart, Stage::Renderer);
            return;
        }
        if (api->set_display_transform(display.logicalWidth, display.logicalHeight,
                display.rotation, display.installOrientation) != SF_DRAW_OK) {
            finishFailure(Failure::RendererStart, Stage::Renderer);
            return;
        }

        gApi.store(api, std::memory_order_release);
        setDiagnostic(Stage::QueueHook);
        hookAttempted = true;
        const bool installed = sf_queue_hook::install(renderBuffer);
        if (!installed) {
            finishFailure(Failure::QueueHookInstall, Stage::QueueHook);
            return;
        }

        const sf_composition::Result refreshed = composition.refresh();
        if (!refreshed) {
            finishFailure(Failure::ClientComposition, Stage::ClientComposition,
                          refreshed.code);
            return;
        }

        LOGI("SF runtime: sf_draw API ready in SurfaceFlinger");
        setDiagnostic(Stage::Running);
        gState.store(State::Ready, std::memory_order_release);
        using Clock = std::chrono::steady_clock;
        auto nextDisplayQuery = Clock::now();
        auto nextRepaint = Clock::now();
        auto repaintUntil = Clock::now() + std::chrono::milliseconds(250);
        while (!gStopRequested.load(std::memory_order_acquire) &&
               gToken.load(std::memory_order_acquire) == token) {
            if (gCallbackFailed.load(std::memory_order_acquire)) {
                setDiagnostic(Stage::Running, Failure::UnexpectedExit);
                break;
            }
            const auto now = Clock::now();
            if (now >= nextDisplayQuery) {
                auto next = display;
                if (displaySession.query(next) &&
                    (next.logicalWidth != display.logicalWidth ||
                     next.logicalHeight != display.logicalHeight ||
                     next.rotation != display.rotation ||
                     next.installOrientation != display.installOrientation)) {
                    touch.cancel(api);
                    display = next;
                    api->set_display_transform(display.logicalWidth, display.logicalHeight,
                                               display.rotation, display.installOrientation);
                    repaintUntil = now + std::chrono::milliseconds(250);
                }
                touch.refresh();
                nextDisplayQuery = now + std::chrono::milliseconds(250);
            }
            const uint64_t events = touch.poll(api, display);
            gTouchEvents.fetch_add(events, std::memory_order_relaxed);
            gTouchDevices.store(static_cast<uint32_t>(touch.devices()), std::memory_order_relaxed);
            if (events)
                repaintUntil = now + std::chrono::milliseconds(250);
            SfDrawInputState input{};
            input.struct_size = sizeof(input);
            api->get_input_state(&input);
            gTouchState.store((uint64_t(input.pending_events) << 32) | input.flags,
                              std::memory_order_relaxed);
            if (now >= nextRepaint && (input.pending_events ||
                (input.flags & SF_DRAW_INPUT_POINTER_DOWN) || now < repaintUntil)) {
                const auto repaint = composition.requestFrame();
                if (!repaint) {
                    LOGE("SF touch: repaint failed at %s (%d)", repaint.step, repaint.code);
                    gCallbackFailed.store(true, std::memory_order_release);
                }
                nextRepaint = now + std::chrono::milliseconds(16);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }

        gState.store(State::Stopping, std::memory_order_release);
        touch.close();
        gTouchDevices.store(0, std::memory_order_relaxed);
        gTouchState.store(0, std::memory_order_relaxed);
        const bool safe = cleanup(api, composition, compositionAttempted,
                                  rendererAttempted, hookAttempted);
        gWorkerDone.store(true, std::memory_order_release);
        gState.store(safe && !gCallbackFailed.load(std::memory_order_acquire)
                         ? State::Idle
                         : safe ? State::Failed : State::Unsafe,
                     std::memory_order_release);
    } catch (...) {
        finishFailure(Failure::WorkerException, Stage::Running);
    }
}

bool requestStop() noexcept {
    const State state = gState.load(std::memory_order_acquire);
    if (state == State::Idle)
        return true;
    if (state == State::Unsafe)
        return false;
    if (state == State::Failed && gWorkerDone.load(std::memory_order_acquire)) {
        gState.store(State::Idle, std::memory_order_release);
        return true;
    }
    gStopRequested.store(true, std::memory_order_release);
    if (state != State::Stopping)
        gState.store(State::Stopping, std::memory_order_release);
    return true;
}

} // namespace

extern "C" __attribute__((visibility("default")))
uintptr_t dfm_sf_launch(const char* arguments) noexcept {
    try {
        if (!arguments || std::strcmp(arguments, "--start") != 0)
            return 0;

        State expected = State::Idle;
        if (!gState.compare_exchange_strong(expected, State::Starting,
                                            std::memory_order_acq_rel)) {
            if (expected != State::Failed ||
                !gWorkerDone.load(std::memory_order_acquire))
                return 0;
            expected = State::Failed;
            if (!gState.compare_exchange_strong(expected, State::Starting,
                                                std::memory_order_acq_rel))
                return 0;
        }

        const uint64_t token = gNextToken.fetch_add(1, std::memory_order_relaxed) + 1;
        gToken.store(token, std::memory_order_release);
        gStopRequested.store(false, std::memory_order_release);
        gWorkerDone.store(false, std::memory_order_release);
        gCallbackFailed.store(false, std::memory_order_release);
        gFrames.store(0, std::memory_order_relaxed);
        gTouchEvents.store(0, std::memory_order_relaxed);
        gTouchState.store(0, std::memory_order_relaxed);
        setDiagnostic(Stage::Launch);
        setCleanupDiagnostic(Stage::None);

        std::thread launchWorker;
        try {
            launchWorker = std::thread([token] {
                worker(token);
            });
            launchWorker.detach();
        } catch (...) {
            gStopRequested.store(true, std::memory_order_release);
            if (launchWorker.joinable()) {
                try {
                    launchWorker.join();
                } catch (...) {
                    try {
                        launchWorker.detach();
                    } catch (...) {
                    }
                    gState.store(State::Unsafe, std::memory_order_release);
                    setDiagnostic(Stage::WorkerScheduling, Failure::WorkerCreate);
                    return 0;
                }
            }
            gWorkerDone.store(true, std::memory_order_release);
            gState.store(State::Failed, std::memory_order_release);
            setDiagnostic(Stage::WorkerScheduling, Failure::WorkerCreate);
            return 0;
        }
        return token;
    } catch (...) {
        gWorkerDone.store(true, std::memory_order_release);
        gState.store(State::Failed, std::memory_order_release);
        setDiagnostic(Stage::WorkerScheduling, Failure::WorkerCreate);
        return 0;
    }
}

extern "C" __attribute__((visibility("default")))
uintptr_t dfm_sf_control(uintptr_t operationValue, uintptr_t first,
                         uintptr_t second) noexcept {
    try {
        const auto operation = static_cast<Operation>(operationValue);
        switch (operation) {
        case Operation::Protocol:
            return sf_hot_reload::kProtocol;
        case Operation::Find: {
            const auto* identity = reinterpret_cast<const char*>(first);
            if (!validIdentity(identity))
                return 0;
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            return gIdentity == identity ? gResidentHandle : 0;
        }
        case Operation::Remember: {
            const auto* identity = reinterpret_cast<const char*>(second);
            if (!first || !validIdentity(identity))
                return 0;
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            if (gResidentHandle)
                return gResidentHandle == first && gIdentity == identity;
            gResidentHandle = first;
            gIdentity = identity;
            return 1;
        }
        case Operation::Active: {
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            return gActiveHandle;
        }
        case Operation::SetActive: {
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            if (first == 0) {
                gActiveHandle = 0;
                return 1;
            }
            const auto* arguments = reinterpret_cast<const char*>(second);
            if (first != gResidentHandle || !arguments ||
                strnlen(arguments, kMaxArguments + 1) > kMaxArguments)
                return 0;
            gArguments = arguments;
            gActiveHandle = first;
            return 1;
        }
        case Operation::Arguments: {
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            return first == gResidentHandle
                ? reinterpret_cast<uintptr_t>(gArguments.c_str()) : 0;
        }
        case Operation::Count: {
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            return gResidentHandle ? 1 : 0;
        }
        case Operation::At: {
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            return first == 0 ? gResidentHandle : 0;
        }
        case Operation::Stop:
            return requestStop() ? 1 : 0;
        case Operation::Status:
            return static_cast<uintptr_t>(gState.load(std::memory_order_acquire));
        case Operation::Frames:
            return gFrames.load(std::memory_order_acquire);
        case Operation::TouchProtocol:
            return 1;
        case Operation::TouchDevices:
            return gTouchDevices.load(std::memory_order_relaxed);
        case Operation::TouchEvents:
            return gTouchEvents.load(std::memory_order_relaxed);
        case Operation::TouchState:
            return gTouchState.load(std::memory_order_relaxed);
        case Operation::Diagnostic:
            return gDiagnostic.load(std::memory_order_acquire);
        case Operation::CleanupDiagnostic:
            return gCleanupDiagnostic.load(std::memory_order_acquire);
        case Operation::QueueHookDiagnostic:
            return first < static_cast<uintptr_t>(sf_hot_reload::HookDiagnosticSlot::Count)
                ? sf_queue_hook::diagnostic(static_cast<size_t>(first)) : 0;
        case Operation::HookBackendProtocol:
            return sf_hook_backend::kProtocol;
        case Operation::HookBackendProvider:
            return sf_hook_backend::ownProvider();
        case Operation::BindHookBackend: {
            const State state = gState.load(std::memory_order_acquire);
            if (first != sf_hook_backend::kProtocol ||
                (state != State::Idle && state != State::Failed) ||
                !gWorkerDone.load(std::memory_order_acquire))
                return 0;
            return sf_hook_backend::useProvider(second) ? 1 : 0;
        }
        case Operation::ReservedComposition:
            return sf_composition::info();
        case Operation::Address:
            return reinterpret_cast<uintptr_t>(&dfm_sf_control);
        case Operation::Identity: {
            std::lock_guard<std::mutex> guard(gRegistryMutex);
            return first == gResidentHandle
                ? reinterpret_cast<uintptr_t>(gIdentity.c_str()) : 0;
        }
        default:
            return 0;
        }
    } catch (...) {
        return 0;
    }
}
