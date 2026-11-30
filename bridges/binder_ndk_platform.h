#pragma once

// Runtime resolver for Android platform/LL-NDK libbinder_ndk.so symbols that are
// present on device (/system/lib64/libbinder_ndk.so) but omitted from public
// Android NDK r27c sysroot headers.

#include <android/binder_ibinder.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <stdint.h>

namespace rosemary_ndk {

inline void* libbinderNdkHandle() {
    static void* handle = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
    return handle;
}

template <typename Fn>
inline Fn resolveSym(const char* name) {
    void* h = libbinderNdkHandle();
    if (!h) return nullptr;
    return reinterpret_cast<Fn>(dlsym(h, name));
}

} // namespace rosemary_ndk

inline void AIBinder_markVintfStability(AIBinder* binder) {
    using Fn = void (*)(AIBinder*);
    static Fn fn = rosemary_ndk::resolveSym<Fn>("AIBinder_markVintfStability");
    if (fn) fn(binder);
}

inline binder_exception_t AServiceManager_addService(AIBinder* binder, const char* instance) {
    using Fn = binder_exception_t (*)(AIBinder*, const char*);
    static Fn fn = rosemary_ndk::resolveSym<Fn>("AServiceManager_addService");
    return fn ? fn(binder, instance) : EX_UNSUPPORTED_OPERATION;
}

inline AIBinder* AServiceManager_waitForService(const char* instance) {
    using Fn = AIBinder* (*)(const char*);
    static Fn fn = rosemary_ndk::resolveSym<Fn>("AServiceManager_waitForService");
    return fn ? fn(instance) : nullptr;
}

inline bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads) {
    using Fn = bool (*)(uint32_t);
    static Fn fn = rosemary_ndk::resolveSym<Fn>("ABinderProcess_setThreadPoolMaxThreadCount");
    return fn ? fn(numThreads) : false;
}

inline void ABinderProcess_startThreadPool() {
    using Fn = void (*)();
    static Fn fn = rosemary_ndk::resolveSym<Fn>("ABinderProcess_startThreadPool");
    if (fn) fn();
}

inline void ABinderProcess_joinThreadPool() {
    using Fn = void (*)();
    static Fn fn = rosemary_ndk::resolveSym<Fn>("ABinderProcess_joinThreadPool");
    if (fn) fn();
}
