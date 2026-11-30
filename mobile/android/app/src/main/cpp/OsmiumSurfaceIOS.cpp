#include "MobilePlatform.h"

#if !defined(__ANDROID__)

#include <map>
#include <mutex>

// On iOS the "surface" is an OsmiumTexture (an Objective-C object owned by
// OsmiumEnginePlugin.mm). The registry only maps ids to borrowed pointers, so
// this translation unit stays plain C++ and never needs the ObjC runtime.

namespace osmium::mobile
{
    namespace
    {
        std::mutex g_SurfaceMutex;
        int64_t g_NextSurfaceId = 1;
        std::map<int64_t, void*> g_Surfaces;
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
        return it->second; // borrowed; the plugin keeps the texture alive
    }

    void ReleaseSurface(SurfaceHandle /*handle*/) {}

    void UnregisterSurface(int64_t id)
    {
        std::lock_guard<std::mutex> lock(g_SurfaceMutex);
        g_Surfaces.erase(id);
    }
}

#endif // !__ANDROID__
