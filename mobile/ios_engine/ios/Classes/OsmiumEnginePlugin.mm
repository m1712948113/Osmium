#import <Flutter/Flutter.h>
#import <UIKit/UIKit.h>
#import <GameController/GameController.h>
#include <math.h>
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
    BOOL _gamepadConfigured;
    NSInteger _gamepadControllers;
    NSInteger _gamepadEvents;
    NSTimer* _gamepadPoll;
    int _lastMask;
    int _lastLt;
    int _lastRt;
    int _lastLx;
    int _lastLy;
    int _lastRx;
    int _lastRy;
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
    [instance setupGameControllers];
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

#pragma mark - Gamepad (GameController.framework)

- (void)setupGameControllers
{
    if (_gamepadConfigured) return;
    _gamepadConfigured = YES;
    NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
    [nc addObserver:self selector:@selector(controllerDidConnect:) name:GCControllerDidConnectNotification object:nil];
    [nc addObserver:self selector:@selector(controllerDidDisconnect:) name:GCControllerDidDisconnectNotification object:nil];
    for (GCController* controller in [GCController controllers])
    {
        [self configureController:controller];
    }
    [GCController startWirelessControllerDiscoveryWithCompletionHandler:nil];
    // Polling fallback: some controllers never deliver valueChangedHandler while the
    // app is not the "active" controller host, so sample the state at 30 Hz as well.
    __weak OsmiumEnginePlugin* weakSelf = self;
    _gamepadPoll = [NSTimer scheduledTimerWithTimeInterval:(1.0 / 30.0)
                                                    repeats:YES
                                                      block:^(NSTimer* timer) {
        (void)timer;
        [weakSelf pollGamepads];
    }];
}

- (void)pollGamepads
{
    NSArray<GCController*>* controllers = [GCController controllers];
    _gamepadControllers = (NSInteger)controllers.count;
    for (GCController* controller in controllers)
    {
        GCExtendedGamepad* pad = controller.extendedGamepad;
        if (!pad) continue;
        int mask = 0;
        if (pad.dpad.up.isPressed) mask |= 0x0001;
        if (pad.dpad.down.isPressed) mask |= 0x0002;
        if (pad.dpad.left.isPressed) mask |= 0x0004;
        if (pad.dpad.right.isPressed) mask |= 0x0008;
        if (pad.buttonMenu.isPressed) mask |= 0x0010;
        if (pad.buttonOptions.isPressed) mask |= 0x0020;
        if (pad.leftThumbstickButton.isPressed) mask |= 0x0040;
        if (pad.rightThumbstickButton.isPressed) mask |= 0x0080;
        if (pad.leftShoulder.isPressed) mask |= 0x0100;
        if (pad.rightShoulder.isPressed) mask |= 0x0200;
        if (pad.buttonA.isPressed) mask |= 0x1000;
        if (pad.buttonB.isPressed) mask |= 0x2000;
        if (pad.buttonX.isPressed) mask |= 0x4000;
        if (pad.buttonY.isPressed) mask |= 0x8000;
        const int lt = (int)lroundf(pad.leftTrigger.value * 255.0f);
        const int rt = (int)lroundf(pad.rightTrigger.value * 255.0f);
        const int lx = (int)lroundf(pad.leftThumbstick.xAxis.value * 32767.0f);
        const int ly = (int)lroundf(-pad.leftThumbstick.yAxis.value * 32767.0f);
        const int rx = (int)lroundf(pad.rightThumbstick.xAxis.value * 32767.0f);
        const int ry = (int)lroundf(-pad.rightThumbstick.yAxis.value * 32767.0f);
        if (mask == _lastMask && lt == _lastLt && rt == _lastRt && lx == _lastLx &&
            ly == _lastLy && rx == _lastRx && ry == _lastRy)
        {
            continue;
        }
        _lastMask = mask; _lastLt = lt; _lastRt = rt;
        _lastLx = lx; _lastLy = ly; _lastRx = rx; _lastRy = ry;
        [self emitGamepadMask:mask lt:lt rt:rt lx:lx ly:ly rx:rx ry:ry connected:YES];
    }
}

- (void)controllerDidConnect:(NSNotification*)note
{
    if ([note.object isKindOfClass:[GCController class]]) [self configureController:(GCController*)note.object];
}

- (void)controllerDidDisconnect:(NSNotification*)note
{
    [self emitGamepadMask:0 lt:0 rt:0 lx:0 ly:0 rx:0 ry:0 connected:NO];
}

- (void)configureController:(GCController*)controller
{
    if (!controller) return;
    controller.handlerQueue = dispatch_get_main_queue();
    _gamepadControllers = (NSInteger)[[GCController controllers] count];
    GCExtendedGamepad* pad = controller.extendedGamepad;
    if (pad)
    {
        __weak OsmiumEnginePlugin* weakSelf = self;
        pad.valueChangedHandler = ^(GCExtendedGamepad* _Nonnull gamepad, GCControllerElement* _Nonnull element) {
            (void)element;
            [weakSelf emitFromExtendedGamepad:gamepad];
        };
        [self emitFromExtendedGamepad:pad];
        return;
    }
    GCMicroGamepad* micro = controller.microGamepad;
    if (micro)
    {
        __weak OsmiumEnginePlugin* weakSelf = self;
        micro.valueChangedHandler = ^(GCMicroGamepad* _Nonnull gamepad, GCControllerElement* _Nonnull element) {
            (void)element;
            int mask = 0;
            if (gamepad.buttonA.isPressed) mask |= 0x1000;
            if (gamepad.buttonX.isPressed) mask |= 0x4000;
            if (gamepad.dpad.up.isPressed) mask |= 0x0001;
            if (gamepad.dpad.down.isPressed) mask |= 0x0002;
            if (gamepad.dpad.left.isPressed) mask |= 0x0004;
            if (gamepad.dpad.right.isPressed) mask |= 0x0008;
            [weakSelf emitGamepadMask:mask lt:0 rt:0 lx:0 ly:0 rx:0 ry:0 connected:YES];
        };
    }
}

- (void)emitFromExtendedGamepad:(GCExtendedGamepad*)pad
{
    int mask = 0;
    if (pad.dpad.up.isPressed) mask |= 0x0001;
    if (pad.dpad.down.isPressed) mask |= 0x0002;
    if (pad.dpad.left.isPressed) mask |= 0x0004;
    if (pad.dpad.right.isPressed) mask |= 0x0008;
    if (pad.buttonMenu.isPressed) mask |= 0x0010;
    if (pad.buttonOptions.isPressed) mask |= 0x0020;
    if (pad.leftThumbstickButton.isPressed) mask |= 0x0040;
    if (pad.rightThumbstickButton.isPressed) mask |= 0x0080;
    if (pad.leftShoulder.isPressed) mask |= 0x0100;
    if (pad.rightShoulder.isPressed) mask |= 0x0200;
    if (pad.buttonA.isPressed) mask |= 0x1000;
    if (pad.buttonB.isPressed) mask |= 0x2000;
    if (pad.buttonX.isPressed) mask |= 0x4000;
    if (pad.buttonY.isPressed) mask |= 0x8000;

    const int lt = (int)lroundf(pad.leftTrigger.value * 255.0f);
    const int rt = (int)lroundf(pad.rightTrigger.value * 255.0f);
    const int lx = (int)lroundf(pad.leftThumbstick.xAxis.value * 32767.0f);
    const int ly = (int)lroundf(-pad.leftThumbstick.yAxis.value * 32767.0f);
    const int rx = (int)lroundf(pad.rightThumbstick.xAxis.value * 32767.0f);
    const int ry = (int)lroundf(-pad.rightThumbstick.yAxis.value * 32767.0f);
    _gamepadEvents++;
    [self emitGamepadMask:mask lt:lt rt:rt lx:lx ly:ly rx:rx ry:ry connected:YES];
}

- (void)emitGamepadMask:(int)mask lt:(int)lt rt:(int)rt lx:(int)lx ly:(int)ly rx:(int)rx ry:(int)ry connected:(BOOL)connected
{
    FlutterEventSink sink = _eventSink;
    if (!sink) return;
    sink(@{ @"kind": @"gamepad",
            @"controllerIndex": @0,
            @"connected": @(connected ? 1 : 0),
            @"buttonsMask": @(mask),
            @"leftTrigger": @(MAX(0, MIN(255, lt))),
            @"rightTrigger": @(MAX(0, MIN(255, rt))),
            @"leftThumbX": @(MAX(-32767, MIN(32767, lx))),
            @"leftThumbY": @(MAX(-32767, MIN(32767, ly))),
            @"rightThumbX": @(MAX(-32767, MIN(32767, rx))),
            @"rightThumbY": @(MAX(-32767, MIN(32767, ry))) });
}

#pragma mark - Orientation

- (void)applyOrientationLock:(NSInteger)mode
{
    if (@available(iOS 16.0, *))
    {
        UIWindowScene* scene = nil;
        for (UIScene* candidate in [UIApplication sharedApplication].connectedScenes)
        {
            if ([candidate isKindOfClass:[UIWindowScene class]])
            {
                scene = (UIWindowScene*)candidate;
                break;
            }
        }
        if (!scene) return;
        UIInterfaceOrientationMask mask = UIInterfaceOrientationMaskAll;
        if (mode == 1) mask = UIInterfaceOrientationMaskPortrait;
        else if (mode == 2) mask = UIInterfaceOrientationMaskLandscape;
        UIWindowSceneGeometryPreferencesIOS* prefs =
            [[UIWindowSceneGeometryPreferencesIOS alloc] initWithInterfaceOrientations:mask];
        [scene requestGeometryUpdateWithPreferences:prefs errorHandler:^(NSError* error) {
            OSMIUM_LOGW("OsmiumPlugin", "orientation request failed: %s", error.localizedDescription.UTF8String);
        }];
        for (UIWindow* window in scene.windows)
        {
            [window.rootViewController setNeedsUpdateOfSupportedInterfaceOrientations];
        }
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
        // 0 = follow system, 1 = portrait, 2 = landscape
        NSDictionary* args = (NSDictionary*)call.arguments;
        const NSInteger mode = [args[@"mode"] integerValue];
        [self applyOrientationLock:mode];
        result(@YES);
        return;
    }
    if ([@"getAppVersionCode" isEqualToString:call.method])
    {
        NSString* build = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleVersion"];
        result(@([build longLongValue]));
        return;
    }
    if ([@"gamepadStatus" isEqualToString:call.method])
    {
        result(@{ @"controllers": @(_gamepadControllers), @"events": @(_gamepadEvents) });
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
