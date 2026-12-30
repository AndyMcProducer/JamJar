cmake_minimum_required(VERSION 3.22)

project(NINJAMCompanion VERSION 0.1.6 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The VST3/AU plugin links libopus, libdatachannel, and libvpx static archives
# into a shared object, so every static dependency must be built with PIC.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
option(NINJAM_BUILD_TRANSPORT_TESTS "Build standalone interval A/V transport tests" ON)
option(NINJAM_BUILD_LOCAL_INTEGRATION_TESTS
       "Build the localhost signalling/WebRTC integration executable" OFF)

# Keep the SDK locations overridable, while making the installed local SDKs work
# without any extra setup.
set(NINJAM_JUCE_DIR "C:/SDKs/JUCE" CACHE PATH "Path to the JUCE source tree")
set(NINJAM_LIBDATACHANNEL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libdatachannel"
    CACHE PATH "Path to a libdatachannel source tree")
set(NINJAM_OPUS_DIR "C:/SDKs/opus-1.5.2"
    CACHE PATH "Path to the official libopus source tree")
set(NINJAM_VPX_DIR "" CACHE PATH
    "Path to a libvpx install root (include/vpx + lib). Empty disables VP8 interval video.")

if (NOT EXISTS "${NINJAM_JUCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "JUCE was not found at '${NINJAM_JUCE_DIR}'. Set NINJAM_JUCE_DIR to a JUCE 8 source tree.")
endif()

# JUCE looks in the Windows PackageManagement cache by default. This machine's
# WebView2 SDK is installed through the normal NuGet cache instead.
if (NOT DEFINED JUCE_WEBVIEW2_PACKAGE_LOCATION)
    set(JUCE_WEBVIEW2_PACKAGE_LOCATION "$ENV{USERPROFILE}/.nuget/packages"
        CACHE PATH "Directory containing Microsoft.Web.WebView2 NuGet packages")
endif()

# JUCE's FindWebView2 helper looks for the package with a mixed-case glob, but
# NuGet stores its global-cache directory in lowercase. Point it directly at
# the installed package so the build does not depend on glob case behaviour.
set(NINJAM_WEBVIEW2_SDK_DIR
    "$ENV{USERPROFILE}/.nuget/packages/microsoft.web.webview2/1.0.3595.46"
    CACHE PATH "Path to the Microsoft.Web.WebView2 SDK package")
if (WIN32 AND EXISTS "${NINJAM_WEBVIEW2_SDK_DIR}/build/native/include/WebView2.h")
    set(WebView2_root_dir "${NINJAM_WEBVIEW2_SDK_DIR}" CACHE PATH
        "Resolved Microsoft.Web.WebView2 SDK package" FORCE)
endif()

add_subdirectory("${NINJAM_JUCE_DIR}" "${CMAKE_BINARY_DIR}/juce")

option(NINJAM_ENABLE_NATIVE_WEBRTC "Link the locally vendored libdatachannel source" ON)
option(NINJAM_ENABLE_NATIVE_REALTIME_MEDIA
       "Build libdatachannel RTP media-track support for JamJar realtime rooms" ON)
set(NINJAM_HAS_LIBDATACHANNEL OFF)

if (NINJAM_ENABLE_NATIVE_WEBRTC)
    set(_ninjam_lc_required
        "${NINJAM_LIBDATACHANNEL_DIR}/CMakeLists.txt"
        "${NINJAM_LIBDATACHANNEL_DIR}/deps/usrsctp/CMakeLists.txt"
        "${NINJAM_LIBDATACHANNEL_DIR}/deps/libjuice/CMakeLists.txt"
        "${NINJAM_LIBDATACHANNEL_DIR}/deps/plog/CMakeLists.txt")

    set(_ninjam_lc_complete TRUE)
    foreach (_ninjam_path IN LISTS _ninjam_lc_required)
        if (NOT EXISTS "${_ninjam_path}")
            set(_ninjam_lc_complete FALSE)
        endif()
    endforeach()

    if (_ninjam_lc_complete)
        # Interval rooms use SCTP DataChannels, while realtime rooms use
        # native RTP tracks on the same peer connections. Keep the media
        # stack available so the latter is an actual P2P transport mode, not
        # a UI-only label.
        if (NINJAM_ENABLE_NATIVE_REALTIME_MEDIA)
            set(NO_MEDIA OFF CACHE BOOL "Disable libdatachannel media transport" FORCE)
        else()
            set(NO_MEDIA ON CACHE BOOL "Disable libdatachannel media transport" FORCE)
        endif()
        set(NO_WEBSOCKET OFF CACHE BOOL "Enable libdatachannel WebSocket support" FORCE)
        set(NO_EXAMPLES ON CACHE BOOL "Disable libdatachannel examples" FORCE)
        set(NO_TESTS ON CACHE BOOL "Disable libdatachannel tests" FORCE)
        set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static third-party libraries" FORCE)

        # Link OpenSSL statically on Windows and macOS. A DLL dependency would
        # have to ship beside JamJar.exe, and the VST3 cannot carry one at all:
        # the DAW only searches its own folder and System32, so the plugin
        # would fail to load. The Win64 OpenSSL installers ship the *_static
        # libs. On macOS a dylib would be referenced by its path on the build
        # machine (e.g. Homebrew's), which other Macs do not have.
        if ((WIN32 OR APPLE) AND NOT DEFINED OPENSSL_USE_STATIC_LIBS)
            set(OPENSSL_USE_STATIC_LIBS TRUE)
        endif()

        if (WIN32 AND NOT DEFINED OPENSSL_ROOT_DIR
            AND EXISTS "C:/Program Files/OpenSSL-Win64")
            set(OPENSSL_ROOT_DIR "C:/Program Files/OpenSSL-Win64" CACHE PATH
                "OpenSSL location used by libdatachannel")
        endif()

        add_subdirectory("${NINJAM_LIBDATACHANNEL_DIR}"
                         "${CMAKE_BINARY_DIR}/libdatachannel"
                         EXCLUDE_FROM_ALL)
        set(NINJAM_HAS_LIBDATACHANNEL ON)
    else()
        message(WARNING
            "NINJAM_ENABLE_NATIVE_WEBRTC is ON, but libdatachannel's local submodules are incomplete. "
            "The companion will use its explicit staged transport instead.")
    endif()
endif()

option(NINJAM_ENABLE_OPUS_CODEC "Build the native interval Opus codec" ON)
set(NINJAM_HAS_OPUS_CODEC OFF)

if (NINJAM_ENABLE_OPUS_CODEC)
    if (EXISTS "${NINJAM_OPUS_DIR}/CMakeLists.txt")
        # Build libopus from source with the same MSVC ABI as the companion.
        # Do not link the GCC-generated libopus.a that happens to be in the
        # SDK tree: it is not binary-compatible with this build.
        set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "Build libopus as a static library" FORCE)
        set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "Disable libopus demo programs" FORCE)
        set(OPUS_BUILD_TESTING OFF CACHE BOOL "Disable libopus upstream tests" FORCE)
        # Jamulus needs the opus_custom_* API; custom modes must stay enabled.
        set(OPUS_CUSTOM_MODES ON CACHE BOOL "Enable libopus custom modes" FORCE)
        set(OPUS_DRED OFF CACHE BOOL "Disable libopus DRED" FORCE)
        set(OPUS_OSCE OFF CACHE BOOL "Disable libopus OSCE" FORCE)
        set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "Disable libopus pkg-config install" FORCE)
        set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "Disable libopus CMake package install" FORCE)
        if (MSVC)
            set(OPUS_STATIC_RUNTIME OFF CACHE BOOL "Use the companion's MSVC runtime" FORCE)
        endif()

        add_subdirectory("${NINJAM_OPUS_DIR}" "${CMAKE_BINARY_DIR}/opus" EXCLUDE_FROM_ALL)
        set(NINJAM_HAS_OPUS_CODEC ON)
    else()
        message(WARNING
            "NINJAM_ENABLE_OPUS_CODEC is ON, but libopus was not found at '${NINJAM_OPUS_DIR}'. "
            "The companion will build without native Opus interval encoding.")
    endif()
endif()

# AOO (Audio over OSC), vendored under third_party/aoo (BSD-licensed), powers
# the Sonobus room type: aoonet peer discovery plus per-peer Opus audio
# streams. The aoo client/server core, codecs, and its bundled oscpack/md5
# dependencies build as one static library shared by the app and plugin.
set(NINJAM_HAS_AOO OFF)
set(NINJAM_AOO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/aoo")
if (EXISTS "${NINJAM_AOO_DIR}/lib/src/client.cpp")
    set(NINJAM_HAS_AOO ON)

    set(NINJAM_AOO_SOURCES
        "${NINJAM_AOO_DIR}/lib/src/client.cpp"
        "${NINJAM_AOO_DIR}/lib/src/codec_pcm.cpp"
        "${NINJAM_AOO_DIR}/lib/src/common.cpp"
        "${NINJAM_AOO_DIR}/lib/src/net_utils.cpp"
        "${NINJAM_AOO_DIR}/lib/src/sink.cpp"
        "${NINJAM_AOO_DIR}/lib/src/source.cpp"
        "${NINJAM_AOO_DIR}/lib/src/sync.cpp"
        "${NINJAM_AOO_DIR}/lib/src/time.cpp"
        "${NINJAM_AOO_DIR}/deps/md5/md5.c"
        "${NINJAM_AOO_DIR}/deps/oscpack/osc/OscOutboundPacketStream.cpp"
        "${NINJAM_AOO_DIR}/deps/oscpack/osc/OscPrintReceivedElements.cpp"
        "${NINJAM_AOO_DIR}/deps/oscpack/osc/OscReceivedElements.cpp"
        "${NINJAM_AOO_DIR}/deps/oscpack/osc/OscTypes.cpp")

    set(NINJAM_AOO_USES_OPUS OFF)
    if (NINJAM_HAS_OPUS_CODEC)
        list(APPEND NINJAM_AOO_SOURCES "${NINJAM_AOO_DIR}/lib/src/codec_opus.cpp")
        set(NINJAM_AOO_USES_OPUS ON)
    endif()

    add_library(ninjam_aoo STATIC ${NINJAM_AOO_SOURCES})
    target_include_directories(ninjam_aoo
        PUBLIC "${NINJAM_AOO_DIR}/lib" "${NINJAM_AOO_DIR}/deps")
    target_compile_definitions(ninjam_aoo
        PUBLIC USE_CODEC_OPUS=$<BOOL:${NINJAM_AOO_USES_OPUS}>
               AOO_STATIC
               AOO_TIMEFILTER_CHECK=0)
    # AOO bundles its own md5.c with OpenSSL's MD5_* names; with OpenSSL
    # linked statically the two collide. Rename AOO's copy (only AOO calls it).
    target_compile_definitions(ninjam_aoo
        PRIVATE MD5_Init=aoo_MD5_Init
                MD5_Update=aoo_MD5_Update
                MD5_Final=aoo_MD5_Final)
    if (NINJAM_AOO_USES_OPUS)
        target_link_libraries(ninjam_aoo PUBLIC Opus::opus)

        # aoo includes opus headers as <opus/opus_multistream.h>, but the
        # libopus source tree ships them flat under include/. Stage a copy
        # under an opus/ directory at configure time so the include resolves.
        set(NINJAM_AOO_OPUS_SHIM "${CMAKE_BINARY_DIR}/aoo_opus_shim")
        file(MAKE_DIRECTORY "${NINJAM_AOO_OPUS_SHIM}/opus")
        file(COPY "${NINJAM_OPUS_DIR}/include/" DESTINATION "${NINJAM_AOO_OPUS_SHIM}/opus"
             FILES_MATCHING PATTERN "*.h")
        target_include_directories(ninjam_aoo PUBLIC "${NINJAM_AOO_OPUS_SHIM}")
    endif()
    if (WIN32)
        target_link_libraries(ninjam_aoo PUBLIC ws2_32 winmm)
    endif()
else()
    message(STATUS
        "third_party/aoo not found; Sonobus room support will be disabled.")
endif()

# chalkwalk-ninjam: MIT-licensed NINJAM wire protocol + Vorbis codec.
# add_subdirectory builds the protocol/clock/codec sources plus the vendored
# libogg/libvorbis modules it needs.
set(NINJAM_HAS_NINJAM_PROTOCOL OFF)
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/chalkwalk-ninjam/CMakeLists.txt")
    add_subdirectory(third_party/chalkwalk-ninjam)
    set(NINJAM_HAS_NINJAM_PROTOCOL ON)
else()
    message(STATUS
        "third_party/chalkwalk-ninjam not found; NINJAM room support will be disabled.")
endif()

# libvpx is optional: interval VP8 video stays disabled until a platform
# libvpx install is supplied. The codec wrapper compiles either way and
# reports notCompiled when NINJAM_HAS_VPX is off.
set(NINJAM_HAS_VPX OFF)
set(NINJAM_VPX_INCLUDE_DIR "")
set(NINJAM_VPX_LIBRARY "")
if (NINJAM_VPX_DIR AND EXISTS "${NINJAM_VPX_DIR}/include/vpx/vpx_encoder.h")
    set(NINJAM_VPX_INCLUDE_DIR "${NINJAM_VPX_DIR}/include")
    if (WIN32 AND EXISTS "${NINJAM_VPX_DIR}/lib/vpx.lib")
        set(NINJAM_VPX_LIBRARY "${NINJAM_VPX_DIR}/lib/vpx.lib")
    elseif (EXISTS "${NINJAM_VPX_DIR}/lib/libvpx.a")
        set(NINJAM_VPX_LIBRARY "${NINJAM_VPX_DIR}/lib/libvpx.a")
    endif()
    if (NINJAM_VPX_LIBRARY)
        set(NINJAM_HAS_VPX ON)
    else()
        message(WARNING "NINJAM_VPX_DIR was set but no usable vpx library was found; VP8 interval video stays disabled.")
    endif()
endif()

# FFmpeg (libavcodec/avformat/avdevice/avutil/swscale) provides the portable
# camera capture + H.264 encode/decode backend on Windows, macOS, and Linux,
# with hardware encode/decode (nvenc/amf/qsv/videotoolbox/vaapi/d3d11va) where
# the driver stack exposes it and libopenh264 as the BSD software fallback.
# NINJAM_FFMPEG_DIR points at an install root laid out like vcpkg's
# installed/<triplet> (include/libavcodec/avcodec.h + lib/). When unset on
# Windows the build keeps the Media Foundation backend; elsewhere video is
# simply unavailable.
set(NINJAM_FFMPEG_DIR "" CACHE PATH
    "Path to an FFmpeg install root (include/libavcodec + lib). Empty keeps the platform default backend.")
set(NINJAM_HAS_FFMPEG OFF)
set(NINJAM_FFMPEG_INCLUDE_DIR "")
set(NINJAM_FFMPEG_LIBRARIES "")
set(NINJAM_FFMPEG_DLL_DIR "")
if (NINJAM_FFMPEG_DIR AND EXISTS "${NINJAM_FFMPEG_DIR}/include/libavcodec/avcodec.h")
    set(NINJAM_FFMPEG_INCLUDE_DIR "${NINJAM_FFMPEG_DIR}/include")
    # Resolve each library to a concrete file so static archives, Windows
    # import libraries, and Unix shared objects all link the same way.
    foreach (ffmpeg_lib avcodec avformat avdevice avutil swscale swresample)
        foreach (ffmpeg_candidate
            "${NINJAM_FFMPEG_DIR}/lib/${ffmpeg_lib}.lib"
            "${NINJAM_FFMPEG_DIR}/lib/${ffmpeg_lib}.a"
            "${NINJAM_FFMPEG_DIR}/lib/lib${ffmpeg_lib}.a"
            "${NINJAM_FFMPEG_DIR}/lib/lib${ffmpeg_lib}.so"
            "${NINJAM_FFMPEG_DIR}/lib/lib${ffmpeg_lib}.dylib")
            if (EXISTS "${ffmpeg_candidate}")
                list(APPEND NINJAM_FFMPEG_LIBRARIES "${ffmpeg_candidate}")
                break()
            endif()
        endforeach()
    endforeach()
    list(LENGTH NINJAM_FFMPEG_LIBRARIES ffmpeg_lib_count)
    if (ffmpeg_lib_count EQUAL 6)
        set(NINJAM_HAS_FFMPEG ON)
        # Shared FFmpeg installs keep runtime DLLs next to the import libraries.
        if (EXISTS "${NINJAM_FFMPEG_DIR}/bin")
            set(NINJAM_FFMPEG_DLL_DIR "${NINJAM_FFMPEG_DIR}/bin")
        endif()
        message(STATUS "FFmpeg camera backend enabled: ${NINJAM_FFMPEG_DIR}")
    else()
        message(WARNING "NINJAM_FFMPEG_DIR was set but only ${ffmpeg_lib_count}/6 FFmpeg libraries were found; keeping the default video backend.")
        set(NINJAM_FFMPEG_LIBRARIES "")
    endif()
elseif (NINJAM_FFMPEG_DIR)
    message(WARNING "NINJAM_FFMPEG_DIR was set but ${NINJAM_FFMPEG_DIR}/include/libavcodec/avcodec.h was not found; keeping the default video backend.")
endif()

# Pick the video backend translation unit. FFmpeg wins wherever it is
# provisioned. Without it, macOS uses its own AVFoundation camera and
# VideoToolbox H.264 (AppleVideo.mm), and MediaFoundationVideo.cpp covers
# Windows.
set(NINJAM_VIDEO_BACKEND_SOURCE Source/MediaFoundationVideo.cpp)
if (NINJAM_HAS_FFMPEG)
    set(NINJAM_VIDEO_BACKEND_SOURCE Source/FfmpegVideo.cpp)
elseif (APPLE)
    set(NINJAM_VIDEO_BACKEND_SOURCE Source/AppleVideo.mm)
endif()

# System frameworks behind the macOS camera, H.264 and JPEG code.
set(NINJAM_APPLE_VIDEO_FRAMEWORKS
    "-framework AVFoundation"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework VideoToolbox"
    "-framework ImageIO"
    "-framework CoreGraphics"
    "-framework CoreFoundation")

juce_add_gui_app(NINJAMCompanion
    COMPANY_NAME "JamJar"
    PRODUCT_NAME "JamJar"
    BUNDLE_ID "com.ninjamp2p.companion"
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/assets/JamJarIcon-256.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/assets/JamJarIcon-64.png"
    NEEDS_WEBVIEW2 TRUE
    NEEDS_WEB_BROWSER TRUE
    NEEDS_CURL TRUE
    # macOS refuses microphone and camera access to an app whose Info.plist
    # does not say why it wants them.
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT "JamJar sends your instrument and voice to the other musicians in your room."
    CAMERA_PERMISSION_ENABLED TRUE
    CAMERA_PERMISSION_TEXT "JamJar shows your camera to the other musicians in your room.")

# Sources shared by the standalone app and the VST3/AU plugin. The app adds
# Main.cpp/WebViewHost/NativeGpuCameraPreview on top; the plugin adds its own
# processor/editor and shares the engine, native room view, and media stack.
set(NINJAM_SHARED_SOURCES
    Source/AudioEngine.h
    Source/AudioEngine.cpp
    Source/CompanionEngine.h
    Source/CompanionEngine.cpp
    Source/IntervalProtocol.h
    Source/AudioIntervalAssembler.h
    Source/AudioIntervalAssembler.cpp
    Source/AvIntervalTransport.h
    Source/AvIntervalTransport.cpp
    Source/AvIntervalPayload.h
    Source/AvIntervalPayload.cpp
    Source/VideoIntervalEncodePipeline.h
    Source/VideoIntervalEncodePipeline.cpp
    Source/AvIntervalPlayoutScheduler.h
    Source/AvIntervalPlayoutScheduler.cpp
    Source/MediaFoundationVideo.h
    ${NINJAM_VIDEO_BACKEND_SOURCE}
    Source/NativeSignalingTransport.h
    Source/NativeSignalingTransport.cpp
    Source/NativeRoomView.h
    Source/NativeRoomView.cpp
    Source/HangoutView.h
    Source/HangoutView.cpp
    Source/CountryFlags.h
    Source/CountryFlags.cpp)

set(NINJAM_SHARED_OPUS_SOURCES
    Source/OpusIntervalCodec.h
    Source/OpusIntervalCodec.cpp
    Source/AudioIntervalEncodePipeline.h
    Source/AudioIntervalEncodePipeline.cpp
    Source/IntervalReceivePipeline.h
    Source/IntervalReceivePipeline.cpp
    Source/IntervalMediaWorker.h
    Source/IntervalMediaWorker.cpp
    Source/RealtimeMediaWorker.h
    Source/RealtimeMediaWorker.cpp
    Source/CameraIntervalBridge.h
    Source/CameraIntervalBridge.cpp
    Source/RemoteVideoPresenter.h
    Source/RemoteVideoPresenter.cpp
    Source/Vp8IntervalCodec.h
    Source/Vp8IntervalCodec.cpp)

if (APPLE)
    # ImageIO JPEG encoding for the camera preview and remote video.
    list(APPEND NINJAM_SHARED_SOURCES
        Source/AppleJpeg.h
        Source/AppleJpeg.mm)
endif()

if (NINJAM_HAS_AOO)
    list(APPEND NINJAM_SHARED_SOURCES
        Source/SonobusClient.h
        Source/SonobusClient.cpp)
endif()

# Jamulus room support is implemented directly against the Jamulus wire
# protocol (UDP + Opus custom modes) — there is no vendored Jamulus library.
# It therefore requires the Opus codec build.
set(NINJAM_HAS_JAMULUS OFF)
if (NINJAM_HAS_OPUS_CODEC)
    set(NINJAM_HAS_JAMULUS ON)
endif()

if (NINJAM_HAS_NINJAM_PROTOCOL)
    list(APPEND NINJAM_SHARED_SOURCES
        Source/NinjamClient.h
        Source/NinjamClient.cpp)
endif()

if (NINJAM_HAS_JAMULUS)
    list(APPEND NINJAM_SHARED_SOURCES
        Source/JamulusClient.h
        Source/JamulusClient.cpp)
endif()

target_sources(NINJAMCompanion
    PRIVATE
        ${NINJAM_SHARED_SOURCES}
        Source/Main.cpp
        Source/NativeGpuCameraPreview.h
        Source/NativeGpuCameraPreview.cpp
        Source/WebViewHost.h
        Source/WebViewHost.cpp
        Source/LocalWebServer.h
        Source/LocalWebServer.cpp)

if (NINJAM_HAS_OPUS_CODEC)
    target_sources(NINJAMCompanion PRIVATE ${NINJAM_SHARED_OPUS_SOURCES})
endif()

target_compile_definitions(NINJAMCompanion
    PRIVATE
        JAMJAR_VERSION_STRING="${PROJECT_VERSION}"
        JUCE_WEB_BROWSER=1
        JUCE_USE_WIN_WEBVIEW2_WITH_STATIC_LINKING=1
        JUCE_ASIO=1
        JUCE_ASIO_USE_EXTERNAL_SDK=0
        JUCE_DISPLAY_SPLASH_SCREEN=0
        JUCE_REPORT_APP_USAGE=0
        NINJAM_WEB_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
        NINJAM_HAS_LIBDATACHANNEL=$<BOOL:${NINJAM_HAS_LIBDATACHANNEL}>
        NINJAM_HAS_OPUS_CODEC=$<BOOL:${NINJAM_HAS_OPUS_CODEC}>
        NINJAM_HAS_AOO=$<BOOL:${NINJAM_HAS_AOO}>
        NINJAM_HAS_NINJAM_PROTOCOL=$<BOOL:${NINJAM_HAS_NINJAM_PROTOCOL}>
        NINJAM_HAS_JAMULUS=$<BOOL:${NINJAM_HAS_JAMULUS}>
        NINJAM_HAS_VPX=$<BOOL:${NINJAM_HAS_VPX}>)

target_link_libraries(NINJAMCompanion
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_data_structures
        juce::juce_events
        juce::juce_gui_basics
        juce::juce_gui_extra
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

if (NINJAM_HAS_LIBDATACHANNEL)
    # The current code deliberately keeps WebRTC behind the transport boundary;
    # linking here validates the native dependency without putting it on the
    # audio callback or the WebView bridge.
    target_link_libraries(NINJAMCompanion PRIVATE LibDataChannel::LibDataChannelStatic)
endif()

if (NINJAM_HAS_OPUS_CODEC)
    target_link_libraries(NINJAMCompanion PRIVATE Opus::opus)
endif()

if (NINJAM_HAS_AOO)
    target_link_libraries(NINJAMCompanion PRIVATE ninjam_aoo)
endif()

if (NINJAM_HAS_NINJAM_PROTOCOL)
    target_link_libraries(NINJAMCompanion PRIVATE chalkwalk_ninjam)
endif()

if (NINJAM_HAS_VPX)
    target_include_directories(NINJAMCompanion PRIVATE "${NINJAM_VPX_INCLUDE_DIR}")
    target_link_libraries(NINJAMCompanion PRIVATE "${NINJAM_VPX_LIBRARY}")
endif()

if (NINJAM_HAS_FFMPEG)
    target_include_directories(NINJAMCompanion PRIVATE "${NINJAM_FFMPEG_INCLUDE_DIR}")
    target_link_libraries(NINJAMCompanion PRIVATE ${NINJAM_FFMPEG_LIBRARIES})
    if (NINJAM_FFMPEG_DLL_DIR)
        file(GLOB NINJAM_COMPANION_FFMPEG_DLLS
            "${NINJAM_FFMPEG_DLL_DIR}/av*.dll"
            "${NINJAM_FFMPEG_DLL_DIR}/sw*.dll"
            "${NINJAM_FFMPEG_DLL_DIR}/openh264*.dll"
            "${NINJAM_FFMPEG_DLL_DIR}/libmfx*.dll"
            "${NINJAM_FFMPEG_DLL_DIR}/ffnvcodec*.dll")
        if (NINJAM_COMPANION_FFMPEG_DLLS)
            add_custom_command(TARGET NINJAMCompanion POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${NINJAM_COMPANION_FFMPEG_DLLS}
                    $<TARGET_FILE_DIR:NINJAMCompanion>)
        endif()
    endif()
endif()

if (WIN32)
    # Native camera/H.264 capture and decode. The Media Foundation libraries
    # stay linked for the D3D11 camera preview and WIC paths regardless of
    # which video backend is compiled in.
    target_link_libraries(NINJAMCompanion PRIVATE
        mf mfplat mfreadwrite mfuuid ole32 windowscodecs
        d3d11 dxgi d3dcompiler)
endif()

if (APPLE)
    target_link_libraries(NINJAMCompanion PRIVATE ${NINJAM_APPLE_VIDEO_FRAMEWORKS})
endif()

# --- VST3 / AU plugin -------------------------------------------------------
# Shares the engine and native room UI with the standalone app. The host's
# processBlock drives AudioEngine::processAudioBlock, so no private audio
# device is opened inside a DAW.
juce_add_plugin(JamJarPlugin
    COMPANY_NAME "JamJar"
    PLUGIN_MANUFACTURER_CODE JamJ
    PLUGIN_CODE JamJ
    FORMATS VST3 AU
    PRODUCT_NAME "JamJar"
    BUNDLE_ID "com.jamjar.plugin"
    IS_SYNTH FALSE
    NEEDS_WEBVIEW2 TRUE
    NEEDS_WEB_BROWSER TRUE
    NEEDS_CURL TRUE
    COPY_PLUGIN_AFTER_BUILD TRUE
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/assets/JamJarIcon-256.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/assets/JamJarIcon-64.png")

target_sources(JamJarPlugin
    PRIVATE
        ${NINJAM_SHARED_SOURCES}
        Source/Plugin/JamJarPluginProcessor.h
        Source/Plugin/JamJarPluginProcessor.cpp
        Source/Plugin/JamJarPluginEditor.h
        Source/Plugin/JamJarPluginEditor.cpp)

if (NINJAM_HAS_OPUS_CODEC)
    target_sources(JamJarPlugin PRIVATE ${NINJAM_SHARED_OPUS_SOURCES})
endif()

target_compile_definitions(JamJarPlugin
    PRIVATE
        JAMJAR_VERSION_STRING="${PROJECT_VERSION}"
        JUCE_WEB_BROWSER=1
        JUCE_USE_WIN_WEBVIEW2_WITH_STATIC_LINKING=1
        JUCE_ASIO=1
        JUCE_ASIO_USE_EXTERNAL_SDK=0
        JUCE_DISPLAY_SPLASH_SCREEN=0
        JUCE_IGNORE_VST3_MISMATCHED_PARAMETER_ID_WARNING=1
        JUCE_REPORT_APP_USAGE=0
        NINJAM_HAS_LIBDATACHANNEL=$<BOOL:${NINJAM_HAS_LIBDATACHANNEL}>
        NINJAM_HAS_OPUS_CODEC=$<BOOL:${NINJAM_HAS_OPUS_CODEC}>
        NINJAM_HAS_AOO=$<BOOL:${NINJAM_HAS_AOO}>
        NINJAM_HAS_NINJAM_PROTOCOL=$<BOOL:${NINJAM_HAS_NINJAM_PROTOCOL}>
        NINJAM_HAS_JAMULUS=$<BOOL:${NINJAM_HAS_JAMULUS}>
        NINJAM_HAS_VPX=$<BOOL:${NINJAM_HAS_VPX}>)

target_link_libraries(JamJarPlugin
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_data_structures
        juce::juce_events
        juce::juce_gui_basics
        juce::juce_gui_extra
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

if (NINJAM_HAS_LIBDATACHANNEL)
    target_link_libraries(JamJarPlugin PRIVATE LibDataChannel::LibDataChannelStatic)
endif()

if (NINJAM_HAS_OPUS_CODEC)
    target_link_libraries(JamJarPlugin PRIVATE Opus::opus)
endif()

if (NINJAM_HAS_AOO)
    target_link_libraries(JamJarPlugin PRIVATE ninjam_aoo)
endif()

if (NINJAM_HAS_NINJAM_PROTOCOL)
    target_link_libraries(JamJarPlugin PRIVATE chalkwalk_ninjam)
endif()

if (NINJAM_HAS_VPX)
    target_include_directories(JamJarPlugin PRIVATE "${NINJAM_VPX_INCLUDE_DIR}")
    target_link_libraries(JamJarPlugin PRIVATE "${NINJAM_VPX_LIBRARY}")
endif()

if (NINJAM_HAS_FFMPEG)
    target_include_directories(JamJarPlugin PRIVATE "${NINJAM_FFMPEG_INCLUDE_DIR}")
    target_link_libraries(JamJarPlugin PRIVATE ${NINJAM_FFMPEG_LIBRARIES})
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # juce_gui_extra is part of the plugin shared code, and its Linux sources
    # include GTK/WebKit headers for the hangout stage's browser. JUCE loads those libraries dynamically at runtime, so the
    # NOLINK pkg-config target (headers only) is sufficient.
    target_link_libraries(JamJarPlugin PRIVATE juce::pkgconfig_JUCE_BROWSER_LINUX_DEPS)
endif()

if (WIN32)
    target_link_libraries(JamJarPlugin PRIVATE
        mf mfplat mfreadwrite mfuuid ole32 windowscodecs
        d3d11 dxgi d3dcompiler)
endif()

if (APPLE)
    target_link_libraries(JamJarPlugin PRIVATE ${NINJAM_APPLE_VIDEO_FRAMEWORKS})
endif()

# --- Headless VST3 host smoke test ------------------------------------------
# Loads the built plugin through JUCE's headless VST3 format and pushes audio
# through processBlock without needing a DAW or an audio device.
juce_add_console_app(JamJarPluginHostTest
    COMPANY_NAME "JamJar"
    PRODUCT_NAME "JamJarPluginHostTest")

target_sources(JamJarPluginHostTest PRIVATE tools/PluginHostSmokeTest.cpp)

target_compile_definitions(JamJarPluginHostTest
    PRIVATE
        JUCE_ASIO=1
        JUCE_ASIO_USE_EXTERNAL_SDK=0
        JUCE_DISPLAY_SPLASH_SCREEN=0
        JUCE_MODAL_LOOPS_PERMITTED=1
        JUCE_PLUGINHOST_VST3=1
        JUCE_VST3_HOST_CROSS_PLATFORM_UID=1
        JUCE_REPORT_APP_USAGE=0)

target_link_libraries(JamJarPluginHostTest
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_processors_headless
        juce::juce_data_structures
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)

# The UI is deliberately a separately-built web bundle. If it exists at
# configure time, keep a copy next to the executable for the native resource
# provider, and stage one unambiguous runnable bundle at dist/JamJar. The
# application also falls back to the source directory during development and
# to a native diagnostic page if it is absent.
set(NINJAM_WEB_SOURCE_DIR_PATH "${CMAKE_CURRENT_SOURCE_DIR}/web")
set(NINJAM_STAGE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/dist/JamJar")
if (EXISTS "${NINJAM_WEB_SOURCE_DIR_PATH}/index.html")
    add_custom_command(TARGET NINJAMCompanion POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:NINJAMCompanion>/web"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${NINJAM_WEB_SOURCE_DIR_PATH}"
            "$<TARGET_FILE_DIR:NINJAMCompanion>/web"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${NINJAM_STAGE_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:NINJAMCompanion>"
            "${NINJAM_STAGE_DIR}/$<TARGET_FILE_NAME:NINJAMCompanion>"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${NINJAM_STAGE_DIR}/web"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${NINJAM_WEB_SOURCE_DIR_PATH}"
            "${NINJAM_STAGE_DIR}/web"
        VERBATIM)
else()
    message(STATUS "No web/index.html yet; NINJAMCompanion will show its built-in UI diagnostic until the web bundle is added.")
endif()

if (NINJAM_BUILD_TRANSPORT_TESTS)
    enable_testing()
    add_executable(NINJAMIntervalProtocolTests
        tests/IntervalProtocolTests.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMIntervalProtocolTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMIntervalProtocolTests PRIVATE cxx_std_20)
    set_target_properties(NINJAMIntervalProtocolTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMIntervalProtocolTests COMMAND NINJAMIntervalProtocolTests)

    add_executable(NINJAMAudioIntervalAssemblerTests
        tests/AudioIntervalAssemblerTests.cpp
        Source/AudioIntervalAssembler.h
        Source/AudioIntervalAssembler.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMAudioIntervalAssemblerTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMAudioIntervalAssemblerTests PRIVATE cxx_std_20)
    set_target_properties(NINJAMAudioIntervalAssemblerTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMAudioIntervalAssemblerTests COMMAND NINJAMAudioIntervalAssemblerTests)

    add_executable(NINJAMIntervalTransportTests
        tests/AvIntervalTransportTests.cpp
        Source/AvIntervalTransport.h
        Source/AvIntervalTransport.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMIntervalTransportTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMIntervalTransportTests PRIVATE cxx_std_20)
    set_target_properties(NINJAMIntervalTransportTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMIntervalTransportTests COMMAND NINJAMIntervalTransportTests)

    add_executable(NINJAMAvIntervalPayloadTests
        tests/AvIntervalPayloadTests.cpp
        Source/AvIntervalPayload.h
        Source/AvIntervalPayload.cpp
        Source/AvIntervalTransport.h
        Source/AvIntervalTransport.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMAvIntervalPayloadTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMAvIntervalPayloadTests PRIVATE cxx_std_20)
    set_target_properties(NINJAMAvIntervalPayloadTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMAvIntervalPayloadTests COMMAND NINJAMAvIntervalPayloadTests)

    add_executable(NINJAMVideoIntervalEncodePipelineTests
        tests/VideoIntervalEncodePipelineTests.cpp
        Source/VideoIntervalEncodePipeline.h
        Source/VideoIntervalEncodePipeline.cpp
        Source/AvIntervalPayload.h
        Source/AvIntervalPayload.cpp
        Source/AvIntervalTransport.h
        Source/AvIntervalTransport.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMVideoIntervalEncodePipelineTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMVideoIntervalEncodePipelineTests PRIVATE cxx_std_20)
    set_target_properties(NINJAMVideoIntervalEncodePipelineTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMVideoIntervalEncodePipelineTests COMMAND NINJAMVideoIntervalEncodePipelineTests)

    add_executable(NINJAMAvIntervalPlayoutSchedulerTests
        tests/AvIntervalPlayoutSchedulerTests.cpp
        Source/AvIntervalPlayoutScheduler.h
        Source/AvIntervalPlayoutScheduler.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMAvIntervalPlayoutSchedulerTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMAvIntervalPlayoutSchedulerTests PRIVATE cxx_std_20)
    set_target_properties(NINJAMAvIntervalPlayoutSchedulerTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMAvIntervalPlayoutSchedulerTests COMMAND NINJAMAvIntervalPlayoutSchedulerTests)
endif()

if (NINJAM_BUILD_TRANSPORT_TESTS AND NINJAM_HAS_OPUS_CODEC)
    add_executable(NINJAMOpusIntervalCodecTests
        tests/OpusIntervalCodecTests.cpp
        Source/OpusIntervalCodec.h
        Source/OpusIntervalCodec.cpp)
    target_include_directories(NINJAMOpusIntervalCodecTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMOpusIntervalCodecTests PRIVATE cxx_std_20)
    target_link_libraries(NINJAMOpusIntervalCodecTests PRIVATE Opus::opus)
    set_target_properties(NINJAMOpusIntervalCodecTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMOpusIntervalCodecTests COMMAND NINJAMOpusIntervalCodecTests)

    add_executable(NINJAMAudioIntervalEncodePipelineTests
        tests/AudioIntervalEncodePipelineTests.cpp
        Source/AudioIntervalEncodePipeline.h
        Source/AudioIntervalEncodePipeline.cpp
        Source/AudioIntervalAssembler.h
        Source/AudioIntervalAssembler.cpp
        Source/OpusIntervalCodec.h
        Source/OpusIntervalCodec.cpp
        Source/AvIntervalPayload.h
        Source/AvIntervalPayload.cpp
        Source/AvIntervalTransport.h
        Source/AvIntervalTransport.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMAudioIntervalEncodePipelineTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMAudioIntervalEncodePipelineTests PRIVATE cxx_std_20)
    target_link_libraries(NINJAMAudioIntervalEncodePipelineTests PRIVATE Opus::opus)
    set_target_properties(NINJAMAudioIntervalEncodePipelineTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMAudioIntervalEncodePipelineTests COMMAND NINJAMAudioIntervalEncodePipelineTests)

    add_executable(NINJAMIntervalReceivePipelineTests
        tests/IntervalReceivePipelineTests.cpp
        Source/IntervalReceivePipeline.h
        Source/IntervalReceivePipeline.cpp
        Source/OpusIntervalCodec.h
        Source/OpusIntervalCodec.cpp
        Source/AvIntervalPayload.h
        Source/AvIntervalPayload.cpp
        Source/AvIntervalTransport.h
        Source/AvIntervalTransport.cpp
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMIntervalReceivePipelineTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMIntervalReceivePipelineTests PRIVATE cxx_std_20)
    target_link_libraries(NINJAMIntervalReceivePipelineTests PRIVATE Opus::opus)
    set_target_properties(NINJAMIntervalReceivePipelineTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMIntervalReceivePipelineTests COMMAND NINJAMIntervalReceivePipelineTests)
endif()

if (NINJAM_BUILD_TRANSPORT_TESTS AND WIN32)
    # This covers settings/validation only. It intentionally does not
    # enumerate or activate a camera, so CI and developer machines do not
    # need to grant camera permission merely to run the test suite.
    add_executable(NINJAMMediaFoundationVideoTests
        tests/MediaFoundationVideoTests.cpp
        Source/MediaFoundationVideo.h
        ${NINJAM_VIDEO_BACKEND_SOURCE}
        Source/Vp8IntervalCodec.h
        Source/Vp8IntervalCodec.cpp
        Source/AvIntervalPayload.h
        Source/AvIntervalTransport.h
        Source/IntervalProtocol.h)
    target_include_directories(NINJAMMediaFoundationVideoTests
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMMediaFoundationVideoTests PRIVATE cxx_std_20)
    target_compile_definitions(NINJAMMediaFoundationVideoTests
        PRIVATE NINJAM_HAS_VPX=$<BOOL:${NINJAM_HAS_VPX}>)
    target_link_libraries(NINJAMMediaFoundationVideoTests
        PRIVATE mf mfplat mfreadwrite mfuuid ole32)
    if (NINJAM_HAS_VPX)
        target_include_directories(NINJAMMediaFoundationVideoTests
            PRIVATE "${NINJAM_VPX_INCLUDE_DIR}")
        target_link_libraries(NINJAMMediaFoundationVideoTests
            PRIVATE "${NINJAM_VPX_LIBRARY}")
    endif()
    if (NINJAM_HAS_FFMPEG)
        target_include_directories(NINJAMMediaFoundationVideoTests
            PRIVATE "${NINJAM_FFMPEG_INCLUDE_DIR}")
        target_link_libraries(NINJAMMediaFoundationVideoTests
            PRIVATE ${NINJAM_FFMPEG_LIBRARIES})
        if (NINJAM_FFMPEG_DLL_DIR)
            file(GLOB NINJAM_TEST_FFMPEG_DLLS
                "${NINJAM_FFMPEG_DLL_DIR}/av*.dll"
                "${NINJAM_FFMPEG_DLL_DIR}/sw*.dll"
                "${NINJAM_FFMPEG_DLL_DIR}/openh264*.dll"
                "${NINJAM_FFMPEG_DLL_DIR}/libmfx*.dll"
                "${NINJAM_FFMPEG_DLL_DIR}/ffnvcodec*.dll")
            if (NINJAM_TEST_FFMPEG_DLLS)
                add_custom_command(TARGET NINJAMMediaFoundationVideoTests POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        ${NINJAM_TEST_FFMPEG_DLLS}
                        $<TARGET_FILE_DIR:NINJAMMediaFoundationVideoTests>)
            endif()
        endif()
    endif()
    set_target_properties(NINJAMMediaFoundationVideoTests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/transport-tests")
    add_test(NAME NINJAMMediaFoundationVideoTests COMMAND NINJAMMediaFoundationVideoTests)
endif()

# This exercises two native libdatachannel clients against a running local
# signalling service. It is deliberately opt-in and is not a CTest case: a
# normal build machine must not be expected to have a server listening on 8787.
if (NINJAM_BUILD_LOCAL_INTEGRATION_TESTS AND NINJAM_HAS_LIBDATACHANNEL)
    add_executable(NINJAMNativeSignalingTransportIntegration
        tests/NativeSignalingTransportIntegration.cpp
        Source/NativeSignalingTransport.h
        Source/NativeSignalingTransport.cpp)
    target_include_directories(NINJAMNativeSignalingTransportIntegration
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")
    target_compile_features(NINJAMNativeSignalingTransportIntegration PRIVATE cxx_std_20)
    target_link_libraries(NINJAMNativeSignalingTransportIntegration
        PRIVATE
            LibDataChannel::LibDataChannelStatic
            juce::juce_core
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)
    set_target_properties(NINJAMNativeSignalingTransportIntegration PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/integration-tests")
endif()
