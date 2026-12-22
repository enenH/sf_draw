#include "sf_display_info.h"
#include "log.h"

#include <android/api-level.h>
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <sys/system_properties.h>

#include <array>
#include <cstdint>
#include <cstring>

namespace sf_display_info {
namespace {

constexpr char kLegacyDescriptor[] = "android.ui.ISurfaceComposer";
constexpr char kAidlDescriptor[] = "android.gui.ISurfaceComposer";
constexpr int kMaxDisplays = 16;
constexpr int kMaxParcelableBytes = 16384;

struct Api {
    int sdk = android_get_device_api_level();
    AIBinder* (*checkService)(const char*) = nullptr;
    decltype(&AIBinder_Class_define) defineClass = nullptr;
    decltype(&AIBinder_associateClass) associateClass = nullptr;
    decltype(&AIBinder_decStrong) decStrong = nullptr;
    decltype(&AIBinder_prepareTransaction) prepare = nullptr;
    decltype(&AIBinder_transact) transact = nullptr;
    decltype(&AParcel_writeInt64) writeInt64 = nullptr;
    decltype(&AParcel_readInt64) readInt64 = nullptr;
    decltype(&AParcel_readInt32) readInt32 = nullptr;
    decltype(&AParcel_writeStrongBinder) writeBinder = nullptr;
    decltype(&AParcel_readStrongBinder) readBinder = nullptr;
    decltype(&AParcel_readStatusHeader) readStatus = nullptr;
    decltype(&AStatus_isOk) statusOk = nullptr;
    decltype(&AStatus_delete) deleteStatus = nullptr;
    decltype(&AParcel_getDataPosition) position = nullptr;
    decltype(&AParcel_setDataPosition) seek = nullptr;
    // API 31 export, resolved only for the API 33+ AIDL path. Keep API 30 builds.
    int32_t (*dataSize)(const AParcel*) = nullptr;
    decltype(&AParcel_delete) deleteParcel = nullptr;
    AIBinder_Class* clazz = nullptr;
    AIBinder_Class* legacyClass = nullptr;

    bool aidl() const { return sdk >= 33; }
    // AOSP 11/12 use the legacy protocol; 13 moves these getters to AIDL.
    // AOSP 14-17 share the following AIDL transaction ordering.
    transaction_code_t idsCode() const { return sdk >= 34 ? 6 : aidl() ? 3 : 35; }
    transaction_code_t tokenCode() const { return sdk >= 34 ? 7 : aidl() ? 5 : 7; }
    transaction_code_t stateCode() const { return sdk >= 34 ? 11 : aidl() ? 8 : 13; }
};

void* onCreate(void* args) { return args; }
void onDestroy(void*) {}
binder_status_t onTransact(AIBinder*, transaction_code_t, const AParcel*, AParcel*) {
    return STATUS_UNKNOWN_TRANSACTION;
}

Api loadApi() noexcept {
    Api api;
    if (api.sdk < 30 || api.sdk > 37)
        return api;
    void* library = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_LOCAL);
    if (!library)
        return api;
    // Pin the DSO and its Binder class callbacks across payload generations.
#define RESOLVE(member, symbol)                                                  \
    api.member = reinterpret_cast<decltype(api.member)>(dlsym(library, symbol));  \
    if (!api.member) return api;
    RESOLVE(checkService, "AServiceManager_checkService")
    RESOLVE(defineClass, "AIBinder_Class_define")
    RESOLVE(associateClass, "AIBinder_associateClass")
    RESOLVE(decStrong, "AIBinder_decStrong")
    RESOLVE(prepare, "AIBinder_prepareTransaction")
    RESOLVE(transact, "AIBinder_transact")
    RESOLVE(writeInt64, "AParcel_writeInt64")
    RESOLVE(readInt64, "AParcel_readInt64")
    RESOLVE(readInt32, "AParcel_readInt32")
    RESOLVE(writeBinder, "AParcel_writeStrongBinder")
    RESOLVE(readBinder, "AParcel_readStrongBinder")
    RESOLVE(readStatus, "AParcel_readStatusHeader")
    RESOLVE(statusOk, "AStatus_isOk")
    RESOLVE(deleteStatus, "AStatus_delete")
    RESOLVE(position, "AParcel_getDataPosition")
    RESOLVE(seek, "AParcel_setDataPosition")
    RESOLVE(deleteParcel, "AParcel_delete")
    if (api.aidl()) {
        RESOLVE(dataSize, "AParcel_getDataSize")
    }
#undef RESOLVE
    api.legacyClass = api.defineClass(kLegacyDescriptor, onCreate, onDestroy, onTransact);
    api.clazz = api.aidl()
        ? api.defineClass(kAidlDescriptor, onCreate, onDestroy, onTransact)
        : api.legacyClass;
    return api;
}

const Api& binderApi() noexcept {
    static const Api api = loadApi();
    return api;
}

struct Binder {
    AIBinder* value = nullptr;
    ~Binder() { if (value) binderApi().decStrong(value); }
};

struct Parcel {
    AParcel* value = nullptr;
    ~Parcel() { if (value) binderApi().deleteParcel(value); }
};

AIBinder* connect(const char* service, AIBinder_Class* clazz) {
    if (!clazz)
        return nullptr;
    const auto& api = binderApi();
    AIBinder* binder = api.checkService(service);
    if (binder && !api.associateClass(binder, clazz)) {
        api.decStrong(binder);
        return nullptr;
    }
    return binder;
}

bool transact(AIBinder* binder, transaction_code_t code, Parcel& input,
              Parcel& reply, bool aidl) {
    const auto& api = binderApi();
    if (api.transact(binder, code, &input.value, &reply.value, 0) != STATUS_OK ||
        !reply.value)
        return false;
    if (!aidl)
        return true;
    AStatus* status = nullptr;
    const bool read = api.readStatus(reply.value, &status) == STATUS_OK;
    const bool ok = read && status && api.statusOk(status);
    if (status)
        api.deleteStatus(status);
    return ok;
}

bool readInt(const Parcel& parcel, int32_t& value) {
    return binderApi().readInt32(parcel.value, &value) == STATUS_OK;
}

// AIDL structured parcelables carry their own size, including the size word.
// Bound nested sizes before skipping optional product information or extensions.
bool beginObject(const Parcel& parcel, int32_t& end, int32_t parentEnd) {
    const int32_t start = binderApi().position(parcel.value);
    int32_t size = 0;
    if (!readInt(parcel, size) || size < 4 || size > kMaxParcelableBytes ||
        start < 0 || start > parentEnd || size > parentEnd - start)
        return false;
    end = start + size;
    return true;
}

bool readState(AIBinder* composer, AIBinder* token,
               sf_display_geometry::DisplayTransform& display,
               uint32_t transactionOffset) {
    const auto& api = binderApi();
    Parcel input, reply;
    if (api.prepare(composer, &input.value) != STATUS_OK ||
        api.writeBinder(input.value, token) != STATUS_OK ||
        !transact(composer, api.stateCode() + transactionOffset, input, reply, api.aidl()))
        return false;
    int32_t marker = 0, end = 0, sizeEnd = 0;
    int32_t layerStack = -1, rotation = -1, width = 0, height = 0;
    if (!readInt(reply, marker))
        return false;
    if (api.aidl()) {
        // writeParcelable's non-null marker precedes DisplayState/Size.
        if (marker != 1 || !beginObject(reply, end, api.dataSize(reply.value)) ||
            !readInt(reply, layerStack) || !readInt(reply, rotation) ||
            !readInt(reply, marker) || marker != 1 ||
            !beginObject(reply, sizeEnd, end) ||
            !readInt(reply, width) || !readInt(reply, height) ||
            api.position(reply.value) > sizeEnd)
            return false;
    } else if (marker != STATUS_OK || !readInt(reply, layerStack) ||
               !readInt(reply, rotation) || !readInt(reply, width) ||
               !readInt(reply, height)) {
        return false;
    }
    // Match Display.DEFAULT_DISPLAY's layer stack, not an external/mirror display.
    if (layerStack != 0 || rotation < 0 || rotation > 3 ||
        width <= 0 || height <= 0 || width > 32768 || height > 32768)
        return false;
    display.logicalWidth = width;
    display.logicalHeight = height;
    display.rotation = rotation;
    return true;
}

bool readInstallOrientation(AIBinder* composer, AIBinder* token,
                            int64_t id, int& orientation,
                            uint32_t transactionOffset) {
    const auto& api = binderApi();
    Parcel input, reply;
    int32_t value = -1;
    if (api.sdk >= 34) {
        if (api.prepare(composer, &input.value) != STATUS_OK ||
            api.writeInt64(input.value, id) != STATUS_OK ||
            !transact(composer, 12 + transactionOffset, input, reply, true))
            return false;
        int32_t marker = 0, end = 0, productEnd = 0, ignored = 0;
        if (!readInt(reply, marker) || marker != 1 ||
            !beginObject(reply, end, api.dataSize(reply.value)) ||
            !readInt(reply, ignored) || // connection type
            (api.sdk >= 36 && !readInt(reply, ignored)) || // port added in 16
            !readInt(reply, ignored) || // density (float bits)
            !readInt(reply, ignored) || // secure
            !readInt(reply, marker) || (marker != 0 && marker != 1))
            return false;
        if (marker == 1 && (!beginObject(reply, productEnd, end) ||
                            api.seek(reply.value, productEnd) != STATUS_OK))
            return false;
        if (!readInt(reply, value) || api.position(reply.value) > end)
            return false;
    } else if (api.sdk == 33) {
        // Android 13 still exposes StaticDisplayInfo through the legacy service.
        // Its LightFlattenable ends with a packed int32 installOrientation.
        Binder legacy{connect("SurfaceFlinger", api.legacyClass)};
        int32_t result = -1, bytes = 0;
        if (!legacy.value || api.prepare(legacy.value, &input.value) != STATUS_OK ||
            api.writeBinder(input.value, token) != STATUS_OK ||
            !transact(legacy.value, 3, input, reply, false) ||
            !readInt(reply, result) || result != STATUS_OK ||
            !readInt(reply, bytes) || bytes < 14 || bytes > kMaxParcelableBytes)
            return false;
        std::array<int32_t, kMaxParcelableBytes / 4> flattened{};
        for (int i = 0; i < (bytes + 3) / 4; ++i) {
            if (!readInt(reply, flattened[i]))
                return false;
        }
        std::memcpy(&value, reinterpret_cast<const char*>(flattened.data()) + bytes - 4, 4);
    } else {
        // Android 11/12 have no installOrientation in their display-info schema.
        value = primaryInstallOrientation();
    }
    if (value < 0 || value > 3)
        return false;
    orientation = value;
    return true;
}

} // namespace

int primaryInstallOrientation() noexcept {
    char property[PROP_VALUE_MAX]{};
    __system_property_get("ro.surface_flinger.primary_display_orientation", property);
    return std::strcmp(property, "ORIENTATION_90") == 0 ? 1 :
           std::strcmp(property, "ORIENTATION_180") == 0 ? 2 :
           std::strcmp(property, "ORIENTATION_270") == 0 ? 3 : 0;
}

Session::~Session() {
    if (!display_ && !composer_)
        return;
    const auto& api = binderApi();
    if (display_)
        api.decStrong(display_);
    if (composer_)
        api.decStrong(composer_);
}

bool Session::query(sf_display_geometry::DisplayTransform& display) noexcept {
    if (queryWithOffset(display, 0))
        return true;
    // Nubia NP06J / Android 16 retains six extra AIDL methods before the
    // display getters (verified in its libgui BpSurfaceComposer). Keep AOSP
    // first on every query, including after this compatibility path succeeds.
    // The alternate ID getter has no arguments; validate its entire result
    // before issuing any token/state query with the alternate transaction IDs.
    return binderApi().sdk == 36 && queryWithOffset(display, 6);
}

bool Session::queryWithOffset(sf_display_geometry::DisplayTransform& display,
                              uint32_t transactionOffset) noexcept {
    const auto& api = binderApi();
    if (!composer_)
        composer_ = connect(api.aidl() ? "SurfaceFlingerAIDL" : "SurfaceFlinger", api.clazz);
    if (!composer_)
        return false;
    sf_display_geometry::DisplayTransform next;
    // A cached token must only be used with the transaction layout that
    // discovered it. In the alternate layout, AOSP's state code is a different
    // method; do not send the cached token while testing the AOSP path again.
    if (display_ && transactionOffset_ == transactionOffset) {
        if (readState(composer_, display_, next, transactionOffset)) {
            if (!installOrientationKnown_)
                installOrientationKnown_ = readInstallOrientation(
                    composer_, display_, displayId_, installOrientation_, transactionOffset);
            next.installOrientation = installOrientation_;
            display = next;
            return true;
        }
        api.decStrong(display_);
        display_ = nullptr;
    }

    Parcel input, reply;
    int32_t count = 0;
    if (api.prepare(composer_, &input.value) != STATUS_OK ||
        !transact(composer_, api.idsCode() + transactionOffset, input, reply, api.aidl()) ||
        !readInt(reply, count) || count <= 0 || count > kMaxDisplays)
        return false;
    std::array<int64_t, kMaxDisplays> ids{};
    for (int i = 0; i < count; ++i) {
        if (api.readInt64(reply.value, &ids[i]) != STATUS_OK)
            return false;
    }
    if (transactionOffset != 0 && api.position(reply.value) != api.dataSize(reply.value))
        return false;
    for (int i = 0; i < count; ++i) {
        Parcel tokenInput, tokenReply;
        Binder token;
        if (api.prepare(composer_, &tokenInput.value) != STATUS_OK ||
            api.writeInt64(tokenInput.value, ids[i]) != STATUS_OK ||
            !transact(composer_, api.tokenCode() + transactionOffset,
                      tokenInput, tokenReply, api.aidl()) ||
            api.readBinder(tokenReply.value, &token.value) != STATUS_OK || !token.value ||
            !readState(composer_, token.value, next, transactionOffset))
            continue;
        next.installOrientation = primaryInstallOrientation();
        installOrientationKnown_ = readInstallOrientation(
            composer_, token.value, ids[i], next.installOrientation, transactionOffset);
        if (!installOrientationKnown_) {
            LOGW("SF native display: install orientation unavailable; using property=%d",
                 next.installOrientation);
        }
        if (display_)
            api.decStrong(display_);
        display_ = token.value;
        token.value = nullptr;
        displayId_ = ids[i];
        transactionOffset_ = transactionOffset;
        installOrientation_ = next.installOrientation;
        display = next;
        LOGD("SF native display: logical=%dx%d rotation=%d installOrientation=%d transactionOffset=%u",
             next.logicalWidth, next.logicalHeight, next.rotation, next.installOrientation,
             transactionOffset);
        return true;
    }
    return false;
}

} // namespace sf_display_info
