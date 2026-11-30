#import <Flutter/Flutter.h>
#import <UIKit/UIKit.h>
#import <CoreVideo/CoreVideo.h>

#include "OsmiumEnginePlugin.h"
#include "MobilePlatform.h"
#include "OsmiumFrameSink.h"

#include <atomic>
#include <mutex>

// ---------------------------------------------------------------------------
// OsmiumTexture: one FlutterTexture per remote session surface. The decoder
// pushes CVPixelBuffers here on its decode thread, Flutter samples them on the
// raster thread.
// ---------------------------------------------------------------------------
@interface OsmiumTexture : NSObject <FlutterTexture, OsmiumFrameSink>
@property (nonatomic, assign) int64_t textureId;
@property (nonatomic, weak) id<FlutterTextureRegistry> registry;
- (void)invalidate;
@end

@implementation OsmiumTexture
{
    CVPixelBufferRef _latest;
    std::mutex _mutex;
    std::atomic<uint64_t> _pushCount;
    std::atomic<uint64_t> _dropCount;
}

- (instancetype)init
{
    if (self = [super init])
    {
        _latest = nullptr;
        _pushCount.store(0);
        _dropCount.store(0);
    }
    return self;
}

- (void)pushPixelBuffer:(CVPixelBufferRef)pixelBuffer captureTimeUs:(uint64_t)captureTimeUs
{
    (void)captureTimeUs;
    if (!pixelBuffer) return;
    CVPixelBufferRetain(pixelBuffer);
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_latest) CVPixelBufferRelease(_latest);
        _latest = pixelBuffer;
    }
    _pushCount.fetch_add(1, std::memory_order_relaxed);
    id<FlutterTextureRegistry> registry = self.registry;
    if (registry) [registry textureFrameAvailable:self.textureId];
}

- (CVPixelBufferRef)copyPixelBuffer
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_latest) return nullptr;
    CVPixelBufferRetain(_latest);
    return _latest;
}

- (void)invalidate
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (_latest)
    {
        CVPixelBufferRelease(_latest);
        _latest = nullptr;
    }
    self.registry = nil;
}

- (void)dealloc
{
    if (_latest) CVPixelBufferRelease(_latest);
}
@end

// ---------------------------------------------------------------------------
// Plugin
// ---------------------------------------------------------------------------
@implementation OsmiumEnginePlugin
{
    id<FlutterTextureRegistry> _textures;
    OsmiumTexture* _texture;
    int64_t _surfaceHandle;
    FlutterEventSink _eventSink;
}

+ (void)registerWithRegistrar:(NSObject<FlutterPluginRegistrar>*)registrar
{
    FlutterMethodChannel* channel = [FlutterMethodChannel methodChannelWithName:@"com.osmium.mobile/native"
                                                                binaryMessenger:[registrar messenger]];
    FlutterEventChannel* events = [FlutterEventChannel eventChannelWithName:@"com.osmium.mobile/input_events"
                                                            binaryMessenger:[registrar messenger]];
    OsmiumEnginePlugin* instance = [[OsmiumEnginePlugin alloc] init];
    instance->_textures = [registrar textures];
    [registrar addMethodCallDelegate:instance channel:channel];
    [events setStreamHandler:instance];
    [registrar publish:instance];
}

- (void)emitSurfaceChanged:(int64_t)handle
{
    FlutterEventSink sink = _eventSink;
    if (!sink) return;
    sink(@{ @"kind": @"surface_changed", @"surfaceHandleId": @(handle) });
}

- (FlutterError*)onListenWithArguments:(id)arguments eventSink:(FlutterEventSink)events
{
    _eventSink = events;
    return nil;
}

- (FlutterError*)onCancelWithArguments:(id)arguments
{
    _eventSink = nil;
    return nil;
}

- (void)createSurfaceWithWidth:(int)width height:(int)height result:(FlutterResult)result
{
    [self destroySurface];
    OsmiumTexture* texture = [[OsmiumTexture alloc] init];
    const int64_t textureId = [_textures registerTexture:texture];
    texture.textureId = textureId;
    texture.registry = _textures;
    _texture = texture;
    _surfaceHandle = osmium::mobile::RegisterSurface((__bridge void*)texture);
    OSMIUM_LOGI("OsmiumPlugin", "createSurface %dx%d texture=%lld handle=%lld",
                width, height, (long long)textureId, (long long)_surfaceHandle);
    [self emitSurfaceChanged:_surfaceHandle];
    result(@{ @"textureId": @(textureId), @"surfaceHandleId": @(_surfaceHandle) });
}

- (void)destroySurface
{
    if (_texture)
    {
        [_texture invalidate];
        [_textures unregisterTexture:_texture.textureId];
        _texture = nil;
    }
    if (_surfaceHandle != 0)
    {
        osmium::mobile::UnregisterSurface(_surfaceHandle);
        _surfaceHandle = 0;
        [self emitSurfaceChanged:0];
    }
}

- (void)handleMethodCall:(FlutterMethodCall*)call result:(FlutterResult)result
{
    if ([@"createSurface" isEqualToString:call.method])
    {
        NSDictionary* args = call.arguments;
        const int width = [args[@"width"] intValue];
        const int height = [args[@"height"] intValue];
        [self createSurfaceWithWidth:width height:height result:result];
        return;
    }
    if ([@"resizeSurface" isEqualToString:call.method]) { result(@YES); return; }
    if ([@"rebindSurface" isEqualToString:call.method]) { result(@(_surfaceHandle)); return; }
    if ([@"destroySurface" isEqualToString:call.method]) { [self destroySurface]; result(@YES); return; }
    if ([@"setPointerCapture" isEqualToString:call.method]) { result(@NO); return; }
    if ([@"setImmersiveMode" isEqualToString:call.method]) { result(@YES); return; }
    if ([@"setOrientationLock" isEqualToString:call.method])
    {
        // 0 = system, 1 = portrait, 2 = landscape; the app itself is portrait-only for now.
        result(@YES);
        return;
    }
    if ([@"getAppVersionCode" isEqualToString:call.method])
    {
        NSString* build = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleVersion"];
        result(@([build longLongValue]));
        return;
    }
    if ([@"getInitialDeepLink" isEqualToString:call.method]) { result(nil); return; }
    if ([@"openExternalUrl" isEqualToString:call.method])
    {
        NSString* url = call.arguments[@"url"];
        NSURL* parsed = url.length ? [NSURL URLWithString:url] : nil;
        if (!parsed) { result(@NO); return; }
        [[UIApplication sharedApplication] openURL:parsed options:@{} completionHandler:nil];
        result(@YES);
        return;
    }
    if ([@"compressAvatar" isEqualToString:call.method])
    {
        NSDictionary* args = (NSDictionary*)call.arguments;
        FlutterStandardTypedData* data = args[@"bytes"];
        if (!data || data.data.length == 0) { result(nil); return; }
        UIImage* image = [UIImage imageWithData:data.data];
        if (!image) { result(nil); return; }
        const CGFloat side = MIN(image.size.width, image.size.height);
        const CGRect cropRect = CGRectMake((image.size.width - side) / 2.0, (image.size.height - side) / 2.0, side, side);
        CGImageRef cropped = CGImageCreateWithImageInRect(image.CGImage, cropRect);
        if (!cropped) { result(nil); return; }
        UIGraphicsBeginImageContextWithOptions(CGSizeMake(128, 128), NO, 1.0);
        [[UIImage imageWithCGImage:cropped] drawInRect:CGRectMake(0, 0, 128, 128)];
        UIImage* scaled = UIGraphicsGetImageFromCurrentImageContext();
        UIGraphicsEndImageContext();
        CGImageRelease(cropped);
        NSData* jpeg = UIImageJPEGRepresentation(scaled, 0.85);
        if (!jpeg) { result(nil); return; }
        result([@"data:image/jpeg;base64," stringByAppendingString:[jpeg base64EncodedStringWithOptions:0]]);
        return;
    }
    result(FlutterMethodNotImplemented);
}

@end
