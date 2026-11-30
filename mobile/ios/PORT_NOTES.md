# Osmium iOS port — status and contract

Branch state: first slice of the VideoToolbox port (S1). Nothing here has been
compiled yet; the CI job in `.github/workflows/build-ios.yml` is the first
thing to run.

## What is in place

| Piece | File | Notes |
| --- | --- | --- |
| Platform seam (log + surface handle + thread priority) | `mobile/android/app/src/main/cpp/MobilePlatform.h` | Single `#if __ANDROID__` switch shared by both builds |
| Android surface registry + JNI exports (moved out of the API file) | `MobileSurfaceAndroid.cpp` | Behaviour unchanged |
| iOS surface registry | `OsmiumSurfaceIOS.mm` | Maps `int64 handle -> retained OsmiumTexture` |
| Shared API file made portable | `OsmiumMobileApi.cpp` | Only 3 hunks: includes, `PlatformVideoDecoder/AudioEngine` aliases, `SurfaceHandle` |
| VideoToolbox decoder | `IOSVideoDecoder.mm` | Annex-B parsing, SPS/PPS/VPS -> CMVideoFormatDescription, AVCC repack, BGRA CVPixelBuffers |
| Audio engine | `IOSAudioEngine.mm` | opus decode -> 50 ms jitter window -> AVAudioEngine source node; mic tap -> opus encode; PLC via `opus_decode(NULL)` |
| Flutter bridge | `OsmiumEnginePlugin.mm` + `mobile/ios_engine/` | `FlutterTexture` per surface, `com.osmium.mobile/native` channel, `input_events` channel |
| Dart side | `native_bindings.dart`, `platform_bridge.dart` | `DynamicLibrary.process()` on iOS; Android-only guards widened to "native platform" |
| Build | `native/ios/CMakeLists.txt`, `mobile/ios_engine/ios/osmium_engine_ios.podspec` | Static lib + `-force_load` so the C ABI stays visible to FFI |
| CI | `.github/workflows/build-ios.yml` | `engine` job (fast C++ loop) -> `ipa` job (unsigned .ipa) |

## Known gaps (deliberate, for S2/S3)

1. **AV1** — VideoToolbox has no AV1 path here; `codecPreference` must stay
   Auto/H.264/HEVC. The decoder falls back to H.264 when it sees AV1.
2. **HDR / YUV 4:4:4** — the decoder asks for `kCVPixelFormatType_32BGRA`;
   `colorFlags` is ignored. HDR needs 10-bit `x420` + `CAEDRMetadata`.
3. **Input events** — touch/pointer already goes through Dart gestures into
   `sendTouch` (FFI), so only `surface_changed` is emitted. Gamepad, keyboard
   capture and pointer-lock need a UIKit bridge (S3).
4. **A/V sync** — `NotifyVideoFrameRendered` is a no-op; the 50 ms lead-in
   keeps audio stable but lip-sync under heavy jitter is not yet compensated.
5. **Orientation / immersive mode** — method channel returns success without
   changing anything; the app is portrait-locked for now.
6. **Background audio** — needs `UIBackgroundModes: audio` only if we want
   audio to keep playing when the app is backgrounded (not desirable for a
   remote session).

## Local iteration loop

```bash
# 1) engine only (fast, ~4-6 min on GitHub, 2-3 min on a rented Mac)
cmake -B build-ios -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 \
      -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 -DCMAKE_OSX_SYSROOT=iphoneos native/ios
cmake --build build-ios --config Release --target osmium_mobile_engine

# 2) full app
cd mobile && flutter create --platforms=ios --org com.osmium --project-name osmium_mobile . \
  && flutter pub get && flutter build ios --release --no-codesign
```

Rented-Mac tip: `xcodebuild -project ios/Runner.xcodeproj -scheme Runner -destination 'platform=iOS,id=<udid>'`
with `-allowProvisioningUpdates` is the fastest way to watch the decode path in
Xcode's debugger; CI stays the source of truth for the shipped IPA.
