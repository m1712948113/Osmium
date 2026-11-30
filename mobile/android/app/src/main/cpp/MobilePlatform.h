#pragma once

// Platform seam for the mobile engine. Everything that differs between
// Android (NDK/MediaCodec/AAudio) and iOS (VideoToolbox/AVAudioEngine)
// funnels through this header so the shared implementation files
// (OsmiumMobileApi.cpp, MobileTransport.cpp, MobileCrypto.cpp,
// VideoReassembler.cpp) stay platform-neutral.

#include <stdint.h>
#include <stddef.h>

#if defined(__ANDROID__)
#include <android/log.h>
#include <android/native_window.h>
#include <jni.h>
#else
#include <os/log.h>
#endif

#if defined(__ANDROID__)
#include <sys/resource.h>
#include <unistd.h>
#else
#include <pthread.h>
#include <pthread/qos.h>
#endif

#if defined(__ANDROID__)
#define OSMIUM_LOGI(tag, ...) __android_log_print(ANDROID_LOG_INFO, tag, __VA_ARGS__)
#define OSMIUM_LOGW(tag, ...) __android_log_print(ANDROID_LOG_WARN, tag, __VA_ARGS__)
#define OSMIUM_LOGE(tag, ...) __android_log_print(ANDROID_LOG_ERROR, tag, __VA_ARGS__)
#else
#define OSMIUM_LOGI(tag, ...) os_log_info(OS_LOG_DEFAULT, "[" tag "] " __VA_ARGS__)
#define OSMIUM_LOGW(tag, ...) os_log_error(OS_LOG_DEFAULT, "[" tag "] " __VA_ARGS__)
#define OSMIUM_LOGE(tag, ...) os_log_fault(OS_LOG_DEFAULT, "[" tag "] " __VA_ARGS__)
#endif

#ifdef __cplusplus
namespace osmium::mobile
{
#if defined(__ANDROID__)
    // Android: an ANativeWindow produced from the Flutter SurfaceProducer.
    using SurfaceHandle = ANativeWindow*;
#else
    // iOS: an opaque handle owned by OsmiumSurfaceIOS.mm (it wraps the
    // FlutterTexture-backed render target).
    using SurfaceHandle = void*;
#endif

    // Registers a render target and returns the id handed to Dart as
    // "surfaceHandleId". Android registers from Kotlin, iOS from ObjC++.
    int64_t RegisterSurface(SurfaceHandle handle);

    // Looks the handle up and takes a platform reference for the caller;
    // every AcquireSurface must be paired with ReleaseSurface.
    SurfaceHandle AcquireSurface(int64_t id);

    void ReleaseSurface(SurfaceHandle handle);

    void UnregisterSurface(int64_t id);

    // Raises the calling thread's scheduling priority. Android maps the value
    // onto a nice level, iOS onto a QoS class (negative = higher priority).
    inline void BoostThreadPriority(int niceDelta)
    {
#if defined(__ANDROID__)
        setpriority(PRIO_PROCESS, 0, niceDelta);
#else
        const qos_class_t qos = niceDelta <= -8 ? QOS_CLASS_USER_INTERACTIVE
                              : niceDelta <= -3 ? QOS_CLASS_USER_INITIATED
                                                : QOS_CLASS_DEFAULT;
        pthread_set_qos_class_self_np(qos, 0);
#endif
    }
}
#endif // __cplusplus
