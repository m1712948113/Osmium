#import <Foundation/Foundation.h>

#include "MobilePlatform.h"

#include <map>
#include <mutex>

// On iOS the "surface" is a retained Objective-C render target (see
// OsmiumTexture in OsmiumEnginePlugin.mm). The registry keeps the only
// strong reference so the decoder can hold a borrowed pointer.

namespace osmium::mobile
{
    namespace
    {
        std::mutex g_SurfaceMutex;
        int64_t g_NextSurfaceId = 1;
        std::map<int64_t, void*> g_Surfaces; // values are __bridge_retained objects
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
        return it->second; // borrowed; the registry keeps it alive
    }

    void ReleaseSurface(SurfaceHandle /*handle*/)
    {
        // Ownership stays with the registry on iOS.
    }

    void UnregisterSurface(int64_t id)
    {
        void* handle = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_SurfaceMutex);
            auto it = g_Surfaces.find(id);
            if (it != g_Surfaces.end())
            {
                handle = it->second;
                g_Surfaces.erase(it);
            }
        }
        if (handle)
        {
            // Balance the __bridge_retained performed by the plugin.
            id obj = (__bridge_transfer id)handle;
            (void)obj;
        }
    }
}
