#include "MobilePlatform.h"

#if defined(__ANDROID__)

#include <map>
#include <mutex>

namespace osmium::mobile
{
    namespace
    {
        std::mutex g_SurfaceMutex;
        int64_t g_NextSurfaceId = 1;
        std::map<int64_t, ANativeWindow*> g_Surfaces;
    }

    int64_t RegisterSurface(SurfaceHandle handle)
    {
        if (!handle) return 0;
        std::lock_guard<std::mutex> lock(g_SurfaceMutex);
        const int64_t id = g_NextSurfaceId++;
        g_Surfaces[id] = handle;
        return id;
    }

    SurfaceHandle AcquireSurface(int64_t id)
    {
        if (id <= 0) return nullptr;
        std::lock_guard<std::mutex> lock(g_SurfaceMutex);
        auto it = g_Surfaces.find(id);
        if (it == g_Surfaces.end() || !it->second) return nullptr;
        ANativeWindow_acquire(it->second);
        return it->second;
    }

    void ReleaseSurface(SurfaceHandle handle)
    {
        if (handle) ANativeWindow_release(handle);
    }

    void UnregisterSurface(int64_t id)
    {
        ANativeWindow* window = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_SurfaceMutex);
            auto it = g_Surfaces.find(id);
            if (it != g_Surfaces.end())
            {
                window = it->second;
                g_Surfaces.erase(it);
            }
        }
        if (window) ANativeWindow_release(window);
    }
}

// ---------------------------------------------------------------------------
// JNI surface bridge (called from Kotlin VideoSurfaceBridge.kt)
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jlong JNICALL
Java_com_osmium_osmium_1mobile_VideoSurfaceBridge_nativeRegisterSurface(
    JNIEnv* env,
    jobject /*thiz*/,
    jobject surface)
{
    if (!surface) return 0;
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (!window) return 0;
    const int64_t id = osmium::mobile::RegisterSurface(window);
    OSMIUM_LOGI("OsmiumSurface", "registered window id=%lld (%dx%d)",
                static_cast<long long>(id),
                ANativeWindow_getWidth(window),
                ANativeWindow_getHeight(window));
    return id;
}

extern "C" JNIEXPORT void JNICALL
Java_com_osmium_osmium_1mobile_VideoSurfaceBridge_nativeUnregisterSurface(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jlong handleId)
{
    osmium::mobile::UnregisterSurface(handleId);
}

#endif // __ANDROID__
