#pragma once
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

// Implemented by OsmiumTexture (OsmiumEnginePlugin.mm). The decoder calls this
// on its decode thread; implementations must be thread-safe and must not
// retain the pixel buffer beyond the Flutter frame callback.
@protocol OsmiumFrameSink <NSObject>
- (void)pushPixelBuffer:(CVPixelBufferRef)pixelBuffer captureTimeUs:(uint64_t)captureTimeUs;
@end
