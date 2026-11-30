// Standalone AIDL android.hardware.ir.IConsumerIr/default -> HIDL
// android.hardware.ir@1.0::IConsumerIr/default bridge for Redmi Note 10S (rosemary).
// Restores IR Blaster / Mi Remote on Android 17 without modifying services.jar or vendor_a.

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
#include <unistd.h>

#include "hwbinder_mini.h"

#define LOG_TAG "rosemary_ir_bridge"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr const char* kAidlIrDesc = "android.hardware.ir.IConsumerIr";
constexpr const char* kAidlIrInstance = "android.hardware.ir.IConsumerIr/default";
constexpr const char* kAidlIrHash = "3e04aed366e96850c6164287eaf78a8e4ab071b0";
constexpr int32_t kAidlIrVersion = 1;

// AIDL transaction codes (verified from HOS4 services.jar IConsumerIr$Stub)
enum : transaction_code_t {
    AIDL_TXN_GET_CARRIER_FREQS = FIRST_CALL_TRANSACTION + 0, // 1
    AIDL_TXN_TRANSMIT = FIRST_CALL_TRANSACTION + 1,          // 2
    AIDL_TXN_GET_INTERFACE_HASH = FIRST_CALL_TRANSACTION + 16777213,    // 16777214
    AIDL_TXN_GET_INTERFACE_VERSION = FIRST_CALL_TRANSACTION + 16777214, // 16777215
};

// HIDL android.hardware.ir@1.0::IConsumerIr transaction codes
// (verified from HOS3 android.hardware.ir@1.0.so BpHwConsumerIr)
constexpr const char* kHidlIrDesc = "android.hardware.ir@1.0::IConsumerIr";
enum : uint32_t {
    HIDL_IR_TXN_TRANSMIT = 1u,
    HIDL_IR_TXN_GET_CARRIER_FREQS = 2u,
};

struct HidlConsumerIrFreqRange {
    uint32_t min;
    uint32_t max;
};
static_assert(sizeof(HidlConsumerIrFreqRange) == 8, "HidlConsumerIrFreqRange must be 8 bytes");

struct IrBridgeState {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    rosemary_hw::HwBinderTransport hw;
    bool hw_open = false;
    bool has_handle = false;
    uint32_t ir_handle = 0;
};

bool ensureHidlIrHandleLocked(IrBridgeState* st) {
    if (!st->hw_open) {
        if (!st->hw.open(1)) {
            ALOGE("Failed to open /dev/hwbinder: %s", strerror(errno));
            return false;
        }
        st->hw_open = true;
    }
    if (!st->has_handle) {
        uint32_t h = 0;
        if (!st->hw.getServiceHandle(kHidlIrDesc, "default", &h)) {
            ALOGW("HIDL %s/default not yet available", kHidlIrDesc);
            return false;
        }
        st->ir_handle = h;
        st->has_handle = true;
    }
    return true;
}

void dropHidlIrHandleLocked(IrBridgeState* st) {
    if (st->has_handle) {
        st->hw.decRefs(st->ir_handle);
        st->has_handle = false;
        st->ir_handle = 0;
    }
}

struct FreqArrayCtx {
    const HidlConsumerIrFreqRange* items;
    size_t count;
};

binder_status_t writeFreqElement(AParcel* parcel, const void* arrayData, size_t index) {
    const auto* ctx = static_cast<const FreqArrayCtx*>(arrayData);
    binder_status_t s = AParcel_writeInt32(parcel, 1); // nonNull flag for AIDL typed array element
    if (s != STATUS_OK) return s;
    int32_t start_pos = AParcel_getDataPosition(parcel);
    s = AParcel_writeInt32(parcel, 0);
    if (s == STATUS_OK) s = AParcel_writeInt32(parcel, static_cast<int32_t>(ctx->items[index].min));
    if (s == STATUS_OK) s = AParcel_writeInt32(parcel, static_cast<int32_t>(ctx->items[index].max));
    int32_t end_pos = AParcel_getDataPosition(parcel);
    if (s == STATUS_OK) s = AParcel_setDataPosition(parcel, start_pos);
    if (s == STATUS_OK) s = AParcel_writeInt32(parcel, end_pos - start_pos);
    if (s == STATUS_OK) s = AParcel_setDataPosition(parcel, end_pos);
    return s;
}

binder_status_t handleGetCarrierFreqs(IrBridgeState* st, AParcel* out) {
    struct ReplyBuf {
        bool parsed = false;
        bool hw_ok = false;
        HidlConsumerIrFreqRange ranges[64];
        size_t count = 0;
    } rep;

    for (int attempt = 0; attempt < 2; ++attempt) {
        pthread_mutex_lock(&st->mu);
        if (!ensureHidlIrHandleLocked(st)) {
            pthread_mutex_unlock(&st->mu);
            break;
        }
        uint32_t handle = st->ir_handle;
        rosemary_hw::HidlWriter req;
        req.writeInterfaceToken(kHidlIrDesc);
        bool dead = false;
        auto cb = [](void* p, const uint8_t* data, size_t sz, const binder_size_t* offs, size_t off_sz) {
            auto* r = static_cast<ReplyBuf*>(p);
            rosemary_hw::HidlReader rd(data, sz, offs, off_sz);
            int32_t status = -1;
            bool ok = false;
            const HidlConsumerIrFreqRange* vec = nullptr;
            uint32_t cnt = 0;
            if (rd.readInt32(&status) && status == 0 && rd.readBool(&ok) && rd.readHidlVec(&vec, &cnt)) {
                r->parsed = true;
                r->hw_ok = ok;
                r->count = cnt < 64 ? cnt : 64;
                if (r->count > 0 && vec) {
                    memcpy(r->ranges, vec, r->count * sizeof(HidlConsumerIrFreqRange));
                }
            }
        };
        bool tx_ok = st->hw.transactSync(handle, HIDL_IR_TXN_GET_CARRIER_FREQS, req, false, &rep, cb, &dead);
        if (dead) dropHidlIrHandleLocked(st);
        pthread_mutex_unlock(&st->mu);
        if (tx_ok && rep.parsed) break;
        ALOGW("getCarrierFreqs attempt=%d handle=%u tx_ok=%d dead=%d parsed=%d hw_ok=%d",
              attempt, handle, tx_ok ? 1 : 0, dead ? 1 : 0, rep.parsed ? 1 : 0, rep.hw_ok ? 1 : 0);
        if (!dead) break;
    }

    if (!rep.parsed || !rep.hw_ok) {
        AStatus* st_err = AStatus_fromExceptionCodeWithMessage(EX_SERVICE_SPECIFIC, "HIDL IConsumerIr getCarrierFreqs failed");
        AParcel_writeStatusHeader(out, st_err);
        AStatus_delete(st_err);
        return STATUS_OK;
    }

    AStatus* ok_st = AStatus_newOk();
    binder_status_t s = AParcel_writeStatusHeader(out, ok_st);
    AStatus_delete(ok_st);
    if (s != STATUS_OK) return s;

    FreqArrayCtx fctx{rep.ranges, rep.count};
    return AParcel_writeParcelableArray(out, &fctx, static_cast<int32_t>(rep.count), writeFreqElement);
}

binder_status_t handleTransmit(IrBridgeState* st, const AParcel* in, AParcel* out) {
    int32_t carrier_freq = 0;
    if (AParcel_readInt32(in, &carrier_freq) != STATUS_OK) return STATUS_BAD_VALUE;

    struct PatternVec {
        int32_t* data = nullptr;
        size_t len = 0;
    } pat;
    auto alloc_fn = [](void* vec_ptr, int32_t len, int32_t** out_buf) -> bool {
        auto* p = static_cast<PatternVec*>(vec_ptr);
        if (len < 0 || len > 4096) return false;
        if (len == 0) {
            *out_buf = nullptr;
            p->data = nullptr;
            p->len = 0;
            return true;
        }
        p->data = static_cast<int32_t*>(calloc(static_cast<size_t>(len), sizeof(int32_t)));
        if (!p->data) return false;
        p->len = static_cast<size_t>(len);
        *out_buf = p->data;
        return true;
    };
    binder_status_t s = AParcel_readInt32Array(in, &pat, alloc_fn);
    if (s != STATUS_OK) {
        free(pat.data);
        return s;
    }
    if (carrier_freq <= 0 || pat.len == 0) {
        free(pat.data);
        AStatus* arg_err = AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        AParcel_writeStatusHeader(out, arg_err);
        AStatus_delete(arg_err);
        return STATUS_OK;
    }

    struct TxReply {
        bool parsed = false;
        bool hw_ok = false;
    } rep;

    for (int attempt = 0; attempt < 2; ++attempt) {
        pthread_mutex_lock(&st->mu);
        if (!ensureHidlIrHandleLocked(st)) {
            pthread_mutex_unlock(&st->mu);
            break;
        }
        uint32_t handle = st->ir_handle;
        rosemary_hw::HidlWriter req;
        req.writeInterfaceToken(kHidlIrDesc);
        req.writeInt32(carrier_freq);
        req.writeHidlVec(pat.data, pat.len, sizeof(int32_t));
        bool dead = false;
        auto cb = [](void* p, const uint8_t* data, size_t sz, const binder_size_t* offs, size_t off_sz) {
            auto* r = static_cast<TxReply*>(p);
            rosemary_hw::HidlReader rd(data, sz, offs, off_sz);
            int32_t status = -1;
            bool ok = false;
            if (rd.readInt32(&status) && status == 0 && rd.readBool(&ok)) {
                r->parsed = true;
                r->hw_ok = ok;
            }
        };
        bool tx_ok = st->hw.transactSync(handle, HIDL_IR_TXN_TRANSMIT, req, false, &rep, cb, &dead);
        if (dead) dropHidlIrHandleLocked(st);
        pthread_mutex_unlock(&st->mu);
        if (tx_ok && rep.parsed) break;
        if (!dead) break;
    }
    free(pat.data);

    if (!rep.parsed || !rep.hw_ok) {
        AStatus* err = AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        AParcel_writeStatusHeader(out, err);
        AStatus_delete(err);
        return STATUS_OK;
    }

    AStatus* ok_st = AStatus_newOk();
    s = AParcel_writeStatusHeader(out, ok_st);
    AStatus_delete(ok_st);
    return s;
}

void* onCreate(void* arg) { return arg; }
void onDestroy(void*) {}

binder_status_t onTransact(AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    auto* st = static_cast<IrBridgeState*>(AIBinder_getUserData(binder));
    switch (code) {
        case AIDL_TXN_GET_CARRIER_FREQS:
            return handleGetCarrierFreqs(st, out);
        case AIDL_TXN_TRANSMIT:
            return handleTransmit(st, in, out);
        case AIDL_TXN_GET_INTERFACE_VERSION: {
            AStatus* ok = AStatus_newOk();
            binder_status_t s = AParcel_writeStatusHeader(out, ok);
            AStatus_delete(ok);
            if (s == STATUS_OK) s = AParcel_writeInt32(out, kAidlIrVersion);
            return s;
        }
        case AIDL_TXN_GET_INTERFACE_HASH: {
            AStatus* ok = AStatus_newOk();
            binder_status_t s = AParcel_writeStatusHeader(out, ok);
            AStatus_delete(ok);
            if (s == STATUS_OK) s = AParcel_writeString(out, kAidlIrHash, 40);
            return s;
        }
        default:
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

} // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    static IrBridgeState st;

    AIBinder_Class* clazz = AIBinder_Class_define(kAidlIrDesc, onCreate, onDestroy, onTransact);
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

    binder_status_t st_add = AServiceManager_addService(binder, kAidlIrInstance);
    if (st_add != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", kAidlIrInstance, st_add);
        AIBinder_decStrong(binder);
        return 1;
    }
    ALOGI("Registered %s", kAidlIrInstance);
    ABinderProcess_joinThreadPool();
    AIBinder_decStrong(binder);
    return 0;
}
