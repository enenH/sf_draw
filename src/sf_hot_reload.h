#pragma once

#include <cstddef>
#include <cstdint>

// Wire ABI between independently built injectors and resident payloads. Never
// pass C++ objects across this boundary. The first image remains the registry
// owner for the lifetime of SurfaceFlinger; every started image stays mapped.
namespace sf_hot_reload {
constexpr uintptr_t kProtocol = 0x44464d5346480001ULL;
constexpr size_t kIdentityLength = 64; // SHA-256 of the complete packaged DSO
constexpr size_t kMaxArguments = 8192;

enum class Operation : uintptr_t {
    Protocol = 0,
    Find = 1,
    Remember = 2,
    Active = 3,
    SetActive = 4,
    Arguments = 5,
    Count = 6,
    Stop = 7,
    Status = 8,
    Frames = 9,
    Address = 10,
    Identity = 11,
    At = 12,
    // Optional extensions. Old v1 residents return 0 for unknown operations;
    // keep kProtocol unchanged so they can still be stopped/reused safely.
    Diagnostic = 13,
    CleanupDiagnostic = 14,
    ReservedComposition = 15, // Removed forced-composition query; new payloads return 0.
    QueueHookDiagnostic = 16, // first = HookDiagnosticSlot; optional snapshot
    // A single pinned provider owns ELF-gap allocation across all generations.
    HookBackendProtocol = 17,
    HookBackendProvider = 18,
    BindHookBackend = 19, // first = backend protocol, second = provider address
    TouchProtocol = 20, // 1: evdev input extension, 0: unsupported old resident
    TouchDevices = 21,
    TouchEvents = 22,
    TouchState = 23, // low 32: SfDrawInputState.flags; high 32: pending_events
};

enum class State : uintptr_t {
    Unknown = 0,
    Idle = 1,
    Starting = 2,
    Ready = 3,
    Stopping = 4,
    Failed = 5,
    Unsafe = 6,
};

// Wire values are append-only, like Operation/State above.
enum class Stage : uint8_t {
    None, Launch, WorkerScheduling, ParseArguments, WaitWorker, Driver,
    Groups, DebugProbe, Jvm, Display, Touch, Renderer, QueueHook,
    Authentication, GameDetection, GameBind, Settings, CollisionMap,
    WorldOrigin, Application, UpdateWorker, AimWorker, AuthWorker, Running,
    RestoreHook, JoinUpdateWorker, JoinAimWorker, JoinAuthWorker,
    StopBackground, StopRenderer,
    ClientComposition, RestoreComposition, // Legacy diagnostic IDs; never renumber.
    NativeComposition, StopNativeComposition, // Reserved for older resident payloads.
    WaitNativeComposition, // Legacy diagnostic; new payloads do not wait for slot activity.
    LayerProcessing, StopLayerProcessing,
};

enum class Failure : uint8_t {
    None, NullArguments, ArgumentsTooLong, InvalidArguments, UnsupportedMode,
    DriverUnavailable, GroupGrant, RendererStart, QueueHookInstall,
    Authentication, UnknownGame, GameNotFound, GameBind, CollisionUnsupported,
    CollisionLoad, CollisionOrigin, WorkerScheduling, WorkerCreate,
    WorkerException, UnexpectedExit, HookRestore, WorkerJoin, RendererStop,
    AuthMaintenance,
    ClientComposition, CompositionRestore, // Legacy diagnostic IDs; never renumber.
    HookInvalidCallback, HookLibguiNotLoaded, HookFileOpen, HookFileStat,
    HookFileType, HookFileSize, HookFileRead, HookFileTruncated, HookElfHeader,
    HookElfSections, HookSymbolMissing, HookInvalidAddress, HookTargetChanged,
    HookInstructionUnsupported, HookPageSize, HookAllocateNear,
    HookContinuationRange, HookGatewayProtect, HookEntryRange,
    HookTargetWritable, HookTargetRestoreProtection, HookTargetVerify,
    DriverUpgradeRequired,
    HookBackendPrepare,
    NativeCompositionStart, NativeCompositionStop, // Reserved for older resident payloads.
    NativeCompositionUnsupported,
    NativeCompositionReadinessTimeout, // Reserved for diagnostics from older resident payloads.
    NativeCompositionDegraded, NativeCompositionUnsafe,
    LayerProcessingStart, LayerProcessingStop, LayerProcessingRuntime,
    DisplayQuery, TouchInit,
};

// Independent cached snapshots retain both queue ABIs and keep teardown from
// replacing the original installation error. Old residents return 0.
enum class HookDiagnosticSlot : uintptr_t {
    Resolve = 0,
    Current = 1,
    Deprecated = 2,
    RestoreCurrent = 3,
    RestoreDeprecated = 4,
    Count = 5,
};

inline const char* hookDiagnosticSlotName(HookDiagnosticSlot slot) {
    switch (slot) {
    case HookDiagnosticSlot::Resolve: return "resolve";
    case HookDiagnosticSlot::Current: return "current-install";
    case HookDiagnosticSlot::Deprecated: return "deprecated-install";
    case HookDiagnosticSlot::RestoreCurrent: return "current-restore";
    case HookDiagnosticSlot::RestoreDeprecated: return "deprecated-restore";
    case HookDiagnosticSlot::Count: break;
    }
    return "unrecognized";
}

// A single atomic snapshot: tag/version + stage + failure + signed native code.
// No locks, pointers, C++ objects or credential-bearing strings cross the ABI.
constexpr uint64_t kDiagnosticTag = 0xdf01000000000000ULL;
constexpr uint64_t packDiagnostic(Stage stage, Failure failure = Failure::None,
                                  int32_t nativeCode = 0) {
    return kDiagnosticTag | (static_cast<uint64_t>(stage) << 40) |
           (static_cast<uint64_t>(failure) << 32) | static_cast<uint32_t>(nativeCode);
}
constexpr bool hasDiagnostic(uint64_t value) {
    return (value & 0xffff000000000000ULL) == kDiagnosticTag;
}
constexpr Stage diagnosticStage(uint64_t value) {
    return static_cast<Stage>((value >> 40) & 0xff);
}
constexpr Failure diagnosticFailure(uint64_t value) {
    return static_cast<Failure>((value >> 32) & 0xff);
}
constexpr int32_t diagnosticNativeCode(uint64_t value) {
    return static_cast<int32_t>(static_cast<uint32_t>(value));
}

inline const char* stateName(State state) {
    switch (state) {
    case State::Unknown: return "Unknown";
    case State::Idle: return "Idle";
    case State::Starting: return "Starting";
    case State::Ready: return "Ready";
    case State::Stopping: return "Stopping";
    case State::Failed: return "Failed";
    case State::Unsafe: return "Unsafe";
    }
    return "Unrecognized";
}

inline const char* stageName(Stage stage) {
    switch (stage) {
    case Stage::None: return "none";
    case Stage::Launch: return "launch";
    case Stage::WorkerScheduling: return "worker-scheduling";
    case Stage::ParseArguments: return "parse-arguments";
    case Stage::WaitWorker: return "wait-worker-slot";
    case Stage::Driver: return "driver-init";
    case Stage::Groups: return "input-inet-group-grant";
    case Stage::DebugProbe: return "debug-probe";
    case Stage::Jvm: return "jvm-init";
    case Stage::Display: return "display-query";
    case Stage::Touch: return "touch-init";
    case Stage::Renderer: return "renderer-start";
    case Stage::QueueHook: return "queue-hook-install";
    case Stage::Authentication: return "authentication";
    case Stage::GameDetection: return "game-detection";
    case Stage::GameBind: return "game-bind";
    case Stage::Settings: return "settings-load";
    case Stage::CollisionMap: return "collision-map-load";
    case Stage::WorldOrigin: return "collision-world-origin";
    case Stage::Application: return "application-init";
    case Stage::UpdateWorker: return "update-worker-start";
    case Stage::AimWorker: return "aim-worker-start";
    case Stage::AuthWorker: return "auth-worker-start";
    case Stage::Running: return "running";
    case Stage::RestoreHook: return "queue-hook-restore";
    case Stage::JoinUpdateWorker: return "update-worker-join";
    case Stage::JoinAimWorker: return "aim-worker-join";
    case Stage::JoinAuthWorker: return "auth-worker-join";
    case Stage::StopBackground: return "background-stop";
    case Stage::StopRenderer: return "renderer-stop";
    case Stage::ClientComposition: return "client-composition";
    case Stage::RestoreComposition: return "composition-restore";
    case Stage::NativeComposition: return "native-composition-start";
    case Stage::StopNativeComposition: return "native-composition-stop";
    case Stage::WaitNativeComposition: return "native-composition-wait";
    case Stage::LayerProcessing: return "game-layer-start";
    case Stage::StopLayerProcessing: return "game-layer-stop";
    }
    return "unrecognized";
}

inline const char* failureDescription(Failure failure) {
    switch (failure) {
    case Failure::None: return "no failure recorded";
    case Failure::DisplayQuery: return "primary display geometry unavailable";
    case Failure::TouchInit: return "no readable supported touchscreen";
    case Failure::NullArguments: return "launch argument pointer is null";
    case Failure::ArgumentsTooLong: return "launch arguments exceed 8192 bytes";
    case Failure::InvalidArguments: return "invalid argument syntax or path";
    case Failure::UnsupportedMode: return "requested mode is not supported in SF";
    case Failure::DriverUnavailable: return "DFM driver could not be opened by payload";
    case Failure::DriverUpgradeRequired: return "内核模块版本过旧，请重启设备后加载新模块";
    case Failure::GroupGrant: return "restricted input/inet group grant failed";
    case Failure::RendererStart: return "renderer initialization failed";
    case Failure::QueueHookInstall: return "queue hook installation failed";
    case Failure::LayerProcessingStart: return "game layer bridge installation failed";
    case Failure::LayerProcessingStop: return "game layer destinations could not be drained";
    case Failure::LayerProcessingRuntime: return "game layer buffer ownership became unverified";
    case Failure::Authentication: return "startup authentication failed (see SF toast/logcat)";
    case Failure::UnknownGame: return "unknown --game backend";
    case Failure::GameNotFound: return "game process not found after retries; open the game first";
    case Failure::GameBind: return "game found but initialization/binding failed after retries";
    case Failure::CollisionUnsupported: return "game backend does not support collision maps";
    case Failure::CollisionLoad: return "collision map file could not be loaded";
    case Failure::CollisionOrigin: return "collision map world origin could not be read";
    case Failure::WorkerScheduling: return "worker scheduler normalization failed";
    case Failure::WorkerCreate: return "launch worker creation failed";
    case Failure::WorkerException: return "worker threw an exception";
    case Failure::UnexpectedExit: return "worker exited without a stop request";
    case Failure::HookRestore: return "queue hook restoration failed; replacement is unsafe";
    case Failure::WorkerJoin: return "worker join failed; replacement is unsafe";
    case Failure::RendererStop: return "renderer stop failed; replacement is unsafe";
    case Failure::AuthMaintenance: return "authentication maintenance failed (see SF toast/logcat)";
    case Failure::ClientComposition: return "in-process Binder composition setup/readback failed";
    case Failure::CompositionRestore: return "original composition state could not be restored";
    case Failure::HookInvalidCallback: return "queue hook callback is null";
    case Failure::HookLibguiNotLoaded: return "libgui.so was not found among loaded modules";
    case Failure::HookFileOpen: return "libgui.so ELF file could not be opened";
    case Failure::HookFileStat: return "libgui.so ELF file metadata could not be read";
    case Failure::HookFileType: return "libgui.so ELF path is not a regular file";
    case Failure::HookFileSize: return "libgui.so ELF file size is outside supported bounds";
    case Failure::HookFileRead: return "libgui.so ELF file read failed";
    case Failure::HookFileTruncated: return "libgui.so ELF file ended before the expected size";
    case Failure::HookElfHeader: return "libgui.so ELF header is invalid or unsupported";
    case Failure::HookElfSections: return "libgui.so ELF section table is invalid or unavailable";
    case Failure::HookSymbolMissing: return "queueBuffer symbol was not found in libgui.so";
    case Failure::HookInvalidAddress: return "queue hook target or replacement address is invalid";
    case Failure::HookTargetChanged: return "queue hook target address or instruction changed; refusing to overwrite it";
    case Failure::HookInstructionUnsupported: return "queue hook first instruction cannot be relocated; see SF logcat for opcode";
    case Failure::HookPageSize: return "queue hook page-size query failed";
    case Failure::HookAllocateNear: return "queue hook gateway allocation within branch range failed";
    case Failure::HookContinuationRange: return "queue hook gateway continuation is outside branch range";
    case Failure::HookGatewayProtect: return "queue hook gateway could not be made executable";
    case Failure::HookEntryRange: return "queue hook entry branch cannot reach the gateway";
    case Failure::HookTargetWritable: return "queue hook target page could not be made writable";
    case Failure::HookTargetRestoreProtection: return "queue hook target page RX protection could not be restored";
    case Failure::HookTargetVerify: return "queue hook target instruction readback did not match the write";
    case Failure::HookBackendPrepare: return "ShadowHook trampoline preparation failed; see dfm_sf_hook logcat";
    case Failure::NativeCompositionStart: return "native RenderEngine pool installation failed; see SF logcat";
    case Failure::NativeCompositionStop: return "native RenderEngine pool shutdown failed; replacement is unsafe";
    case Failure::NativeCompositionUnsupported: return "native RenderEngine backend or ABI is unsupported; see SF logcat";
    case Failure::NativeCompositionReadinessTimeout: return "native RenderEngine pool did not complete a draw on all 16 slots before the deadline";
    case Failure::NativeCompositionDegraded: return "native RenderEngine pool lost full capability; see SF logcat";
    case Failure::NativeCompositionUnsafe: return "native RenderEngine state could not be verified; replacement is unsafe";
    }
    return "unrecognized failure code";
}

using Control = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t);
} // namespace sf_hot_reload

extern "C" __attribute__((visibility("default")))
uintptr_t dfm_sf_control(uintptr_t operation, uintptr_t first,
                         uintptr_t second) noexcept;
