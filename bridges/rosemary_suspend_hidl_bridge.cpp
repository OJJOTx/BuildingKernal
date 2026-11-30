// Standalone HIDL @1.0 -> AIDL ISystemSuspend bridge daemon for Redmi Note 10S (rosemary).
// Keeps Android 17's native /system/bin/hw/android.system.suspend-service untouched while
// serving legacy VNDK 31 HIDL clients (mtk_hal_audio, mtk_hal_sensors, rild, etc.).

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>

#include "binder_ndk_platform.h"
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hwbinder_mini.h"

#define LOG_TAG "rosemary_suspend_bridge"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr const char* kAidlSuspendInstance = "android.system.suspend.ISystemSuspend/default";
constexpr const char* kAidlSuspendDesc = "android.system.suspend.ISystemSuspend";
constexpr const char* kAidlWakeLockDesc = "android.system.suspend.IWakeLock";

constexpr const char* kHidlSuspendDesc = "android.system.suspend@1.0::ISystemSuspend";
constexpr const char* kHidlWakeLockDesc = "android.system.suspend@1.0::IWakeLock";

constexpr uintptr_t kSuspendBinderPtr = 0x1001u;
constexpr uintptr_t kSuspendCookie = 0x53555350u; // 'SUSP'
constexpr uintptr_t kWakeLockCookie = 0x57414B45u; // 'WAKE'

// Exact verified 32-byte HIDL type hashes from android.system.suspend@1.0.so
const uint8_t kSuspendHashes[2][32] = {
    {
        0x33, 0x91, 0x7c, 0x1e, 0xc8, 0xce, 0x30, 0x0d,
        0x5f, 0x50, 0xcf, 0x4b, 0x00, 0xce, 0xd1, 0x33,
        0x3d, 0x77, 0xd1, 0x1d, 0x8b, 0x83, 0x14, 0xa7,
        0x0f, 0xc7, 0xad, 0xab, 0x00, 0x85, 0x53, 0xfc,
    },
    {
        0xec, 0x7f, 0xd7, 0x9e, 0xd0, 0x2d, 0xfa, 0x85,
        0xbc, 0x49, 0x94, 0x26, 0xad, 0xae, 0x3e, 0xbe,
        0x23, 0xef, 0x05, 0x24, 0xf3, 0xcd, 0x69, 0x57,
        0x13, 0x93, 0x24, 0xb8, 0x3b, 0x18, 0xca, 0x4c,
    },
};

const uint8_t kWakeLockHashes[2][32] = {
    {
        0x02, 0xcb, 0xb0, 0xd1, 0x2e, 0x29, 0xf3, 0x9b,
        0x98, 0x51, 0x51, 0xe1, 0x65, 0xd0, 0x16, 0xac,
        0x4a, 0x28, 0x8d, 0x43, 0x9a, 0xdd, 0xc1, 0xa1,
        0xc5, 0x8d, 0x55, 0x49, 0x5f, 0x4f, 0x1e, 0x56,
    },
    {
        0xec, 0x7f, 0xd7, 0x9e, 0xd0, 0x2d, 0xfa, 0x85,
        0xbc, 0x49, 0x94, 0x26, 0xad, 0xae, 0x3e, 0xbe,
        0x23, 0xef, 0x05, 0x24, 0xf3, 0xcd, 0x69, 0x57,
        0x13, 0x93, 0x24, 0xb8, 0x3b, 0x18, 0xca, 0x4c,
    },
};

const char* const kSuspendChain[2] = {kHidlSuspendDesc, rosemary_hw::kIBaseDescriptor};
const char* const kWakeLockChain[2] = {kHidlWakeLockDesc, rosemary_hw::kIBaseDescriptor};

struct WakeLockNode {
    uintptr_t token;
    AIBinder* aidl_wl;
    WakeLockNode* next;
};

struct BridgeState {
    pthread_mutex_t aidl_mu = PTHREAD_MUTEX_INITIALIZER;
    AIBinder* aidl_suspend = nullptr;
    AIBinder_Class* suspend_remote_cls = nullptr;
    AIBinder_Class* wakelock_remote_cls = nullptr;

    pthread_mutex_t wl_mu = PTHREAD_MUTEX_INITIALIZER;
    WakeLockNode* wl_head = nullptr;
    uintptr_t next_token = 0x2000u;

    rosemary_hw::HwBinderTransport hw;
};

void* remoteOnCreate(void* arg) { return arg; }
void remoteOnDestroy(void*) {}
binder_status_t remoteOnTransact(AIBinder*, transaction_code_t, const AParcel*, AParcel*) {
    return STATUS_UNKNOWN_TRANSACTION;
}

void ensureRemoteClasses(BridgeState* st) {
    if (!st->suspend_remote_cls) {
        st->suspend_remote_cls = AIBinder_Class_define(
            kAidlSuspendDesc, remoteOnCreate, remoteOnDestroy, remoteOnTransact);
    }
    if (!st->wakelock_remote_cls) {
        st->wakelock_remote_cls = AIBinder_Class_define(
            kAidlWakeLockDesc, remoteOnCreate, remoteOnDestroy, remoteOnTransact);
    }
}

AIBinder* getAidlSuspendLocked(BridgeState* st) {
    ensureRemoteClasses(st);
    if (st->aidl_suspend && AIBinder_isAlive(st->aidl_suspend)) {
        return st->aidl_suspend;
    }
    if (st->aidl_suspend) {
        AIBinder_decStrong(st->aidl_suspend);
        st->aidl_suspend = nullptr;
    }
    AIBinder* b = AServiceManager_waitForService(kAidlSuspendInstance);
    if (b && st->suspend_remote_cls && !AIBinder_associateClass(b, st->suspend_remote_cls)) {
        ALOGE("AIBinder_associateClass failed for %s", kAidlSuspendDesc);
    }
    st->aidl_suspend = b;
    return b;
}

AIBinder* callAidlAcquireWakeLock(BridgeState* st, int32_t wl_type, const char* name, size_t name_len) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        pthread_mutex_lock(&st->aidl_mu);
        AIBinder* svc = getAidlSuspendLocked(st);
        if (svc) AIBinder_incStrong(svc);
        pthread_mutex_unlock(&st->aidl_mu);
        if (!svc) return nullptr;

        AParcel* in = nullptr;
        AParcel* out = nullptr;
        AIBinder* result_wl = nullptr;
        binder_status_t bst = AIBinder_prepareTransaction(svc, &in);
        if (bst == STATUS_OK) {
            AParcel_writeInt32(in, wl_type);
            AParcel_writeString(in, name ? name : "hidl_wl", name ? static_cast<int32_t>(name_len) : 7);
            bst = AIBinder_transact(svc, FIRST_CALL_TRANSACTION, &in, &out, 0);
        } else if (in) {
            AParcel_delete(in);
        }
        if (bst == STATUS_OK && out) {
            AStatus* status = nullptr;
            if (AParcel_readStatusHeader(out, &status) == STATUS_OK && status && AStatus_isOk(status)) {
                AParcel_readStrongBinder(out, &result_wl);
                if (result_wl && st->wakelock_remote_cls && !AIBinder_associateClass(result_wl, st->wakelock_remote_cls)) {
                    ALOGE("AIBinder_associateClass failed for %s", kAidlWakeLockDesc);
                    AIBinder_decStrong(result_wl);
                    result_wl = nullptr;
                }
            } else if (status) {
                ALOGW("AIDL acquireWakeLock status=%d msg=%s",
                      AStatus_getStatus(status),
                      AStatus_getMessage(status) ? AStatus_getMessage(status) : "");
            }
            if (status) AStatus_delete(status);
        } else {
            ALOGW("AIDL acquireWakeLock transact err=%d", bst);
        }
        if (out) AParcel_delete(out);
        AIBinder_decStrong(svc);

        if (result_wl) return result_wl;
        if (bst == STATUS_DEAD_OBJECT) {
            pthread_mutex_lock(&st->aidl_mu);
            if (st->aidl_suspend) {
                AIBinder_decStrong(st->aidl_suspend);
                st->aidl_suspend = nullptr;
            }
            pthread_mutex_unlock(&st->aidl_mu);
            continue;
        }
        break;
    }
    return nullptr;
}

void releaseAidlWakeLock(AIBinder* aidl_wl) {
    if (!aidl_wl) return;
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(aidl_wl, &in) == STATUS_OK) {
        AIBinder_transact(aidl_wl, FIRST_CALL_TRANSACTION, &in, &out, FLAG_ONEWAY);
    } else if (in) {
        AParcel_delete(in);
    }
    if (out) AParcel_delete(out);
    AIBinder_decStrong(aidl_wl);
}

uintptr_t insertWakeLock(BridgeState* st, AIBinder* aidl_wl) {
    auto* node = static_cast<WakeLockNode*>(calloc(1, sizeof(WakeLockNode)));
    if (!node) return 0;
    pthread_mutex_lock(&st->wl_mu);
    uintptr_t tok = st->next_token++;
    node->token = tok;
    node->aidl_wl = aidl_wl;
    node->next = st->wl_head;
    st->wl_head = node;
    pthread_mutex_unlock(&st->wl_mu);
    return tok;
}

AIBinder* removeWakeLock(BridgeState* st, uintptr_t token) {
    pthread_mutex_lock(&st->wl_mu);
    WakeLockNode** cur = &st->wl_head;
    while (*cur) {
        if ((*cur)->token == token) {
            WakeLockNode* victim = *cur;
            *cur = victim->next;
            AIBinder* aidl_wl = victim->aidl_wl;
            free(victim);
            pthread_mutex_unlock(&st->wl_mu);
            return aidl_wl;
        }
        cur = &(*cur)->next;
    }
    pthread_mutex_unlock(&st->wl_mu);
    return nullptr;
}

void onHidlTxn(void* ctx,
               const struct binder_transaction_data* tr,
               rosemary_hw::HidlReader* reader,
               rosemary_hw::HidlWriter* reply,
               bool* out_send_reply) {
    auto* st = static_cast<BridgeState*>(ctx);
    int32_t pid = static_cast<int32_t>(getpid());

    if (tr->cookie == kSuspendCookie) {
        if (rosemary_hw::handleIBaseTransaction(tr->code,
                                                kHidlSuspendDesc,
                                                kSuspendChain, 2,
                                                kSuspendHashes, 2,
                                                pid, kSuspendBinderPtr,
                                                reader, reply, out_send_reply)) {
            return;
        }
        if (tr->code == 1u) { // ISystemSuspend::acquireWakeLock(type, name) -> IWakeLock
            *out_send_reply = true;
            if (!reader->enforceInterface(kHidlSuspendDesc)) {
                reply->writeInt32(-22);
                return;
            }
            int32_t wl_type = 0;
            const char* wl_name = nullptr;
            uint32_t wl_name_len = 0;
            if (!reader->readInt32(&wl_type) || !reader->readHidlString(&wl_name, &wl_name_len)) {
                reply->writeInt32(-22);
                return;
            }
            AIBinder* aidl_wl = callAidlAcquireWakeLock(st, wl_type, wl_name, wl_name_len);
            reply->writeStatusOk();
            if (aidl_wl) {
                uintptr_t tok = insertWakeLock(st, aidl_wl);
                if (tok != 0) {
                    reply->writeStrongBinderLocal(tok, kWakeLockCookie);
                } else {
                    releaseAidlWakeLock(aidl_wl);
                    reply->writeNullBinder();
                }
            } else {
                reply->writeNullBinder();
            }
            return;
        }
        *out_send_reply = true;
        reply->writeInt32(-38);
        return;
    }

    if (tr->cookie == kWakeLockCookie) {
        if (rosemary_hw::handleIBaseTransaction(tr->code,
                                                kHidlWakeLockDesc,
                                                kWakeLockChain, 2,
                                                kWakeLockHashes, 2,
                                                pid, static_cast<uintptr_t>(tr->target.ptr),
                                                reader, reply, out_send_reply)) {
            return;
        }
        if (tr->code == 1u) { // IWakeLock::release()
            AIBinder* aidl_wl = removeWakeLock(st, static_cast<uintptr_t>(tr->target.ptr));
            releaseAidlWakeLock(aidl_wl);
            if ((tr->flags & TF_ONE_WAY) == 0) {
                *out_send_reply = true;
                reply->writeStatusOk();
            } else {
                *out_send_reply = false;
            }
            return;
        }
        if ((tr->flags & TF_ONE_WAY) == 0) {
            *out_send_reply = true;
            reply->writeInt32(-38);
        } else {
            *out_send_reply = false;
        }
        return;
    }

    if ((tr->flags & TF_ONE_WAY) == 0) {
        *out_send_reply = true;
        reply->writeInt32(-38);
    } else {
        *out_send_reply = false;
    }
}

void onHidlRefDrop(void* ctx, uintptr_t binder_ptr, uintptr_t cookie) {
    if (cookie != kWakeLockCookie) return;
    auto* st = static_cast<BridgeState*>(ctx);
    AIBinder* aidl_wl = removeWakeLock(st, binder_ptr);
    if (aidl_wl) {
        ALOGI("Auto-released dropped HIDL wake lock token=%#lx", static_cast<unsigned long>(binder_ptr));
        releaseAidlWakeLock(aidl_wl);
    }
}

void* looperThreadMain(void* arg) {
    auto* st = static_cast<BridgeState*>(arg);
    st->hw.runLooper(st, onHidlTxn, onHidlRefDrop, true);
    return nullptr;
}

} // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_startThreadPool();

    static BridgeState st;
    if (!st.hw.open(4)) {
        ALOGE("Failed to open /dev/hwbinder: %s", strerror(errno));
        return 1;
    }

    // Start HIDL looper before registering so hwservicemanager callbacks never block.
    pthread_t looper_th;
    if (pthread_create(&looper_th, nullptr, looperThreadMain, &st) != 0) {
        ALOGE("Failed to create HIDL looper thread");
        return 1;
    }

    // Wait for AIDL suspend service before publishing HIDL @1.0 interface.
    pthread_mutex_lock(&st.aidl_mu);
    AIBinder* svc = getAidlSuspendLocked(&st);
    pthread_mutex_unlock(&st.aidl_mu);
    if (!svc) {
        ALOGE("Timed out / failed connecting to %s", kAidlSuspendInstance);
        return 1;
    }
    ALOGI("Connected to AIDL %s (%s / %s)", kAidlSuspendInstance, kAidlSuspendDesc, kAidlWakeLockDesc);

    for (int attempt = 0; attempt < 50; ++attempt) {
        if (st.hw.addServiceWithChain("default", kSuspendBinderPtr, kSuspendCookie, kSuspendChain, 2)) {
            ALOGI("Registered %s/default with hwservicemanager", kHidlSuspendDesc);
            pthread_join(looper_th, nullptr);
            return 0;
        }
        usleep(100000);
    }

    ALOGE("Failed to register %s/default with hwservicemanager", kHidlSuspendDesc);
    return 1;
}
