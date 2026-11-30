// Standalone AIDL android.hardware.memtrack.IMemtrack/default -> HIDL
// android.hardware.memtrack@1.0::IMemtrack/default bridge for Redmi Note 10S (rosemary).
// Restores Mali Valhall GPU memory accounting on Android 17 without modifying vendor_a.

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>

#include "binder_ndk_platform.h"
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hwbinder_mini.h"

#define LOG_TAG "rosemary_memtrack_bridge"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr const char* kAidlMemtrackDesc = "android.hardware.memtrack.IMemtrack";
constexpr const char* kAidlMemtrackInstance = "android.hardware.memtrack.IMemtrack/default";
constexpr const char* kAidlMemtrackHash = "25438132a462bf5b6f4334d966c95b70824e66c0";
constexpr int32_t kAidlMemtrackVersion = 1;

// AIDL transaction codes (verified from HOS4 android.hardware.memtrack-V1-ndk.so)
enum : transaction_code_t {
    AIDL_TXN_GET_MEMORY = FIRST_CALL_TRANSACTION + 0,          // 1
    AIDL_TXN_GET_GPU_DEVICE_INFO = FIRST_CALL_TRANSACTION + 1, // 2
    AIDL_TXN_GET_INTERFACE_HASH = FIRST_CALL_TRANSACTION + 16777213,    // 16777214
    AIDL_TXN_GET_INTERFACE_VERSION = FIRST_CALL_TRANSACTION + 16777214, // 16777215
};

// HIDL android.hardware.memtrack@1.0::IMemtrack transaction codes & structs
constexpr const char* kHidlMemtrackDesc = "android.hardware.memtrack@1.0::IMemtrack";
constexpr uint32_t HIDL_MT_TXN_GET_MEMORY = 1u;

enum : int32_t {
    HIDL_MT_SUCCESS = 0,
    HIDL_MT_MEMORY_TRACKING_PROHIBITED = 1,
    HIDL_MT_TYPE_NOT_SUPPORTED = 3,
};

struct HidlMemtrackRecord {
    uint64_t sizeInBytes;
    uint32_t flags;
    uint32_t pad;
};
static_assert(sizeof(HidlMemtrackRecord) == 16, "HidlMemtrackRecord must be 16 bytes");

struct MtBridgeState {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    rosemary_hw::HwBinderTransport hw;
    bool hw_open = false;
    bool has_handle = false;
    uint32_t mt_handle = 0;
};

bool ensureHidlMtHandleLocked(MtBridgeState* st) {
    if (!st->hw_open) {
        if (!st->hw.open(1)) {
            ALOGE("Failed to open /dev/hwbinder: %s", strerror(errno));
            return false;
        }
        st->hw_open = true;
    }
    if (!st->has_handle) {
        uint32_t h = 0;
        if (!st->hw.getServiceHandle(kHidlMemtrackDesc, "default", &h)) {
            ALOGW("HIDL %s/default not yet available", kHidlMemtrackDesc);
            return false;
        }
        st->mt_handle = h;
        st->has_handle = true;
    }
    return true;
}

void dropHidlMtHandleLocked(MtBridgeState* st) {
    if (st->has_handle) {
        st->hw.decRefs(st->mt_handle);
        st->has_handle = false;
        st->mt_handle = 0;
    }
}

struct RecordArrayCtx {
    const HidlMemtrackRecord* items;
    size_t count;
};

// AIDL MemtrackRecord field order (verified from android.hardware.memtrack-V1-ndk.so):
// nonNull=1 prefix, then parcelable size, int32 flags, int64 sizeInBytes
binder_status_t writeRecordElement(AParcel* parcel, const void* arrayData, size_t index) {
    const auto* ctx = static_cast<const RecordArrayCtx*>(arrayData);
    binder_status_t s = AParcel_writeInt32(parcel, 1); // nonNull flag for AIDL typed array element
    if (s != STATUS_OK) return s;
    int32_t start_pos = AParcel_getDataPosition(parcel);
    s = AParcel_writeInt32(parcel, 0);
    if (s == STATUS_OK) s = AParcel_writeInt32(parcel, static_cast<int32_t>(ctx->items[index].flags));
    if (s == STATUS_OK) s = AParcel_writeInt64(parcel, static_cast<int64_t>(ctx->items[index].sizeInBytes));
    int32_t end_pos = AParcel_getDataPosition(parcel);
    if (s == STATUS_OK) s = AParcel_setDataPosition(parcel, start_pos);
    if (s == STATUS_OK) s = AParcel_writeInt32(parcel, end_pos - start_pos);
    if (s == STATUS_OK) s = AParcel_setDataPosition(parcel, end_pos);
    return s;
}

binder_status_t handleGetMemory(MtBridgeState* st, const AParcel* in, AParcel* out) {
    int32_t pid = 0;
    int32_t type = 0;
    if (AParcel_readInt32(in, &pid) != STATUS_OK || AParcel_readInt32(in, &type) != STATUS_OK) {
        return STATUS_BAD_VALUE;
    }

    struct ReplyBuf {
        bool parsed = false;
        int32_t retval = -1;
        HidlMemtrackRecord records[64];
        size_t count = 0;
    } rep;

    for (int attempt = 0; attempt < 2; ++attempt) {
        pthread_mutex_lock(&st->mu);
        if (!ensureHidlMtHandleLocked(st)) {
            pthread_mutex_unlock(&st->mu);
            break;
        }
        uint32_t handle = st->mt_handle;
        rosemary_hw::HidlWriter req;
        req.writeInterfaceToken(kHidlMemtrackDesc);
        req.writeInt32(pid);
        req.writeInt32(type);
        bool dead = false;
        auto cb = [](void* p, const uint8_t* data, size_t sz, const binder_size_t* offs, size_t off_sz) {
            auto* r = static_cast<ReplyBuf*>(p);
            rosemary_hw::HidlReader rd(data, sz, offs, off_sz);
            int32_t status = -1;
            int32_t retval = -1;
            const HidlMemtrackRecord* vec = nullptr;
            uint32_t cnt = 0;
            if (rd.readInt32(&status) && status == 0 && rd.readInt32(&retval) && rd.readHidlVec(&vec, &cnt)) {
                r->parsed = true;
                r->retval = retval;
                r->count = cnt < 64 ? cnt : 64;
                if (r->count > 0 && vec) {
                    memcpy(r->records, vec, r->count * sizeof(HidlMemtrackRecord));
                }
            }
        };
        bool tx_ok = st->hw.transactSync(handle, HIDL_MT_TXN_GET_MEMORY, req, false, &rep, cb, &dead);
        if (dead) dropHidlMtHandleLocked(st);
        pthread_mutex_unlock(&st->mu);
        if (tx_ok && rep.parsed) break;
        ALOGW("getMemory(pid=%d, type=%d) attempt=%d handle=%u tx_ok=%d dead=%d parsed=%d retval=%d",
              pid, type, attempt, handle, tx_ok ? 1 : 0, dead ? 1 : 0, rep.parsed ? 1 : 0, rep.retval);
        if (!dead) break;
    }

    if (!rep.parsed) {
        AStatus* err = AStatus_fromExceptionCodeWithMessage(EX_SERVICE_SPECIFIC, "HIDL IMemtrack unavailable");
        AParcel_writeStatusHeader(out, err);
        AStatus_delete(err);
        return STATUS_OK;
    }

    if (rep.retval == HIDL_MT_MEMORY_TRACKING_PROHIBITED) {
        AStatus* err = AStatus_fromExceptionCode(EX_SECURITY);
        AParcel_writeStatusHeader(out, err);
        AStatus_delete(err);
        return STATUS_OK;
    }

    if (rep.retval != HIDL_MT_SUCCESS && rep.retval != HIDL_MT_TYPE_NOT_SUPPORTED) {
        AStatus* err = AStatus_fromServiceSpecificError(rep.retval);
        AParcel_writeStatusHeader(out, err);
        AStatus_delete(err);
        return STATUS_OK;
    }

    size_t emit_cnt = (rep.retval == HIDL_MT_SUCCESS) ? rep.count : 0;
    AStatus* ok = AStatus_newOk();
    binder_status_t s = AParcel_writeStatusHeader(out, ok);
    AStatus_delete(ok);
    if (s != STATUS_OK) return s;

    RecordArrayCtx rctx{rep.records, emit_cnt};
    return AParcel_writeParcelableArray(out, &rctx, static_cast<int32_t>(emit_cnt), writeRecordElement);
}

binder_status_t handleGetGpuDeviceInfo(AParcel* out) {
    AStatus* ok = AStatus_newOk();
    binder_status_t s = AParcel_writeStatusHeader(out, ok);
    AStatus_delete(ok);
    if (s == STATUS_OK) s = AParcel_writeInt32(out, 0); // empty DeviceInfo[]
    return s;
}

void* onCreate(void* arg) { return arg; }
void onDestroy(void*) {}

binder_status_t onTransact(AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    auto* st = static_cast<MtBridgeState*>(AIBinder_getUserData(binder));
    switch (code) {
        case AIDL_TXN_GET_MEMORY:
            return handleGetMemory(st, in, out);
        case AIDL_TXN_GET_GPU_DEVICE_INFO:
            return handleGetGpuDeviceInfo(out);
        case AIDL_TXN_GET_INTERFACE_VERSION: {
            AStatus* ok = AStatus_newOk();
            binder_status_t s = AParcel_writeStatusHeader(out, ok);
            AStatus_delete(ok);
            if (s == STATUS_OK) s = AParcel_writeInt32(out, kAidlMemtrackVersion);
            return s;
        }
        case AIDL_TXN_GET_INTERFACE_HASH: {
            AStatus* ok = AStatus_newOk();
            binder_status_t s = AParcel_writeStatusHeader(out, ok);
            AStatus_delete(ok);
            if (s == STATUS_OK) s = AParcel_writeString(out, kAidlMemtrackHash, 40);
            return s;
        }
        default:
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

} // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    static MtBridgeState st;

    AIBinder_Class* clazz = AIBinder_Class_define(kAidlMemtrackDesc, onCreate, onDestroy, onTransact);
    if (!clazz) {
        ALOGE("AIBinder_Class_define failed");
        return 1;
    }
    AIBinder* binder = AIBinder_new(clazz, &st);
    if (!binder) {
        ALOGE("AIBinder_new failed");
        return 1;
    }
    AIBinder_markVintfStability(binder);

    binder_status_t st_add = AServiceManager_addService(binder, kAidlMemtrackInstance);
    if (st_add != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", kAidlMemtrackInstance, st_add);
        AIBinder_decStrong(binder);
        return 1;
    }
    ALOGI("Registered %s", kAidlMemtrackInstance);
    ABinderProcess_joinThreadPool();
    AIBinder_decStrong(binder);
    return 0;
}
