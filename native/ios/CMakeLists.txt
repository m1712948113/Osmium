cmake_minimum_required(VERSION 3.21)
project(osmium_mobile_engine LANGUAGES C CXX OBJCXX)

# iOS counterpart of mobile/android/app/src/main/cpp/CMakeLists.txt.
# Compiles the SAME shared sources as Android plus the two iOS platform
# classes, and emits a static library that the Flutter pod links with
# -force_load so the C ABI stays visible to Dart FFI.
#
# Configure with:
#   cmake -B build-ios -G Xcode \
#     -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 \
#     -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 -DCMAKE_OSX_SYSROOT=iphoneos \
#     native/ios

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_EXTENSIONS OFF)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  message(FATAL_ERROR "native/ios targets iOS only: pass -DCMAKE_SYSTEM_NAME=iOS")
endif()

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(ENGINE_INCLUDE "${REPO_ROOT}/native/osmium-engine/include")
set(MOBILE_CPP "${REPO_ROOT}/mobile/android/app/src/main/cpp")
set(OPUS_DIR "${REPO_ROOT}/native/deps/opus")
set(MBEDTLS_DIR "${REPO_ROOT}/mobile/third_party/mbedtls")

set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
add_subdirectory("${OPUS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/opus" EXCLUDE_FROM_ALL)

set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
add_subdirectory("${MBEDTLS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/mbedtls" EXCLUDE_FROM_ALL)

set(OSMIUM_IOS_SOURCES
    "${MOBILE_CPP}/MobileCrypto.cpp"
    "${MOBILE_CPP}/MobileTransport.cpp"
    "${MOBILE_CPP}/VideoReassembler.cpp"
    "${MOBILE_CPP}/OsmiumMobileApi.cpp"
    "${MOBILE_CPP}/OsmiumSurfaceIOS.mm"
    "${MOBILE_CPP}/IOSVideoDecoder.mm"
    "${MOBILE_CPP}/IOSAudioEngine.mm")

add_library(osmium_mobile_engine STATIC ${OSMIUM_IOS_SOURCES})

set(OSMIUM_IOS_OBJCXX_SOURCES
    "${MOBILE_CPP}/OsmiumSurfaceIOS.mm"
    "${MOBILE_CPP}/IOSVideoDecoder.mm"
    "${MOBILE_CPP}/IOSAudioEngine.mm")
set_source_files_properties(${OSMIUM_IOS_OBJCXX_SOURCES} PROPERTIES
    COMPILE_OPTIONS "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
    LANGUAGE OBJCXX)

target_include_directories(osmium_mobile_engine PRIVATE
    "${MOBILE_CPP}"
    "${ENGINE_INCLUDE}"
    "${OPUS_DIR}/include"
    "${MBEDTLS_DIR}/include")

target_compile_definitions(osmium_mobile_engine PRIVATE OSMIUM_MOBILE_IOS=1)

target_link_libraries(osmium_mobile_engine PUBLIC
    opus
    mbedcrypto
    "-framework VideoToolbox"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework AudioToolbox"
    "-framework AVFoundation"
    "-framework Foundation")
