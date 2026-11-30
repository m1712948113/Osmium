Pod::Spec.new do |s|
  s.name             = 'osmium_engine_ios'
  s.version          = '0.1.0'
  s.summary          = 'Osmium iOS native engine bridge'
  s.description      = 'VideoToolbox decoder + AVAudioEngine playback wired into FlutterTexture.'
  s.homepage         = 'https://github.com/OsmiumRemote/Osmium'
  s.license          = { :type => 'MIT' }
  s.author           = { 'Osmium' => 'noreply@example.com' }
  s.source           = { :path => '.' }
  s.platform         = :ios, '16.0'
  s.dependency 'Flutter'
  s.source_files     = 'Classes/**/*.{h,mm}'
  s.public_header_files = 'Classes/OsmiumEnginePlugin.h'
  s.private_header_files = 'Classes/MobilePlatform.h', 'Classes/OsmiumFrameSink.h'
  # Produced by the "engine" GitHub Actions job (native/ios/CMakeLists.txt).
  s.vendored_libraries = 'libosmium_mobile_engine.a'
  s.frameworks       = 'VideoToolbox', 'CoreMedia', 'CoreVideo', 'AudioToolbox', 'AVFoundation', 'GameController'
  s.libraries        = 'c++'
  s.pod_target_xcconfig = {
    'HEADER_SEARCH_PATHS' => '"$(PODS_TARGET_SRCROOT)/../../android/app/src/main/cpp"',
    'OTHER_LDFLAGS' => '-force_load "$(PODS_TARGET_SRCROOT)/libosmium_mobile_engine.a"',
    'CLANG_CXX_LANGUAGE_STANDARD' => 'c++20',
    'CLANG_CXX_LIBRARY' => 'libc++',
    'DEFINES_MODULE' => 'YES'
  }
end
