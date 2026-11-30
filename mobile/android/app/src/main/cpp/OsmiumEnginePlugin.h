#pragma once
#import <Flutter/Flutter.h>

// Registers the "com.osmium.mobile/native" method channel, the
// "com.osmium.mobile/input_events" event channel and the FlutterTexture that
// the native decoder renders into. Mirrors MainActivity.kt + VideoSurfaceBridge.kt.
@interface OsmiumEnginePlugin : NSObject <FlutterPlugin, FlutterStreamHandler>
@end
