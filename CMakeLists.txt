cmake_minimum_required(VERSION 3.16)

project(haha_player VERSION 0.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick Multimedia QuickControls2 Network)
qt_standard_project_setup(REQUIRES 6.8)

set(VOD_VIDEO_SOURCES
    VodController.h VodController.cpp
    VodDecode.cpp VodAudioDecode.cpp VodRender.cpp
    IVideoRenderer.h
    VideoRenderItem.h VideoRenderItem.cpp
)
set(VOD_AUDIO_SOURCES
    AudioManager.h AudioManager.cpp
    AudioPlayDevice.h AudioPlayDevice.cpp
    AudioFrameQueue.h
    IAudioOutput.h QtAudioOutput.h QtAudioOutput.cpp
)
set(VOD_COMMON_SOURCES
    VodApiClient.h VodApiClient.cpp
    VodHDRHelper.h VodHDRHelper.cpp
    DownloadManager.h DownloadManager.cpp
    AVPacketQueue.h
    AVFrameQueue.h
)

# 直播模块待重构, 暂时排除编译
# set(LIVE_SOURCES
#     livecontroller.h livecontroller.cpp
#     MediaClient.h MediaClient.cpp
#     MediaProtocol.h
#     AudioPlayer.h AudioPlayer.cpp
#     SafeQueue.h
# )

set(COMMON_SOURCES
    main.cpp
    PlayerCore.cpp PlayerCore.h
    Logger.cpp Logger.h
    DanmakuServer.cpp DanmakuServer.h
    DanmakuClient.cpp DanmakuClient.h
)

# 直播可移植核心 (FFmpeg only, 无 Windows API)
set(PORTABLE_LIVE_SOURCES
    SceneBuilder.cpp SceneBuilder.h
    VideoEncoderH264.cpp VideoEncoderH264.h
    AudioEncoderAAC.cpp AudioEncoderAAC.h
    LivePusher.cpp LivePusher.h
)

# 直播 Windows 公共模块 (DXGI / MF / WASAPI)
set(WINDOWS_LIVE_SOURCES
    LiveController.cpp LiveController.h
    LiveApp.cpp LiveApp.h
    LiveSession.cpp LiveSession.h
    DesktopCaptureDXGI.cpp DesktopCaptureDXGI.h
    CameraCapture.cpp CameraCapture.h
    AudioCaptureWASAPI.cpp AudioCaptureWASAPI.h
)

qt_add_executable(apphaha_player
    ${VOD_VIDEO_SOURCES}
    ${VOD_AUDIO_SOURCES}
    ${VOD_COMMON_SOURCES}
    # ${LIVE_SOURCES}  待重构
    ${COMMON_SOURCES}
    ${PORTABLE_LIVE_SOURCES}
)

# ==========================================
# 1b. Windows 公共模块 (MSVC + MinGW)
# ==========================================
if(WIN32)
    target_sources(apphaha_player PRIVATE ${WINDOWS_LIVE_SOURCES})
    target_link_libraries(apphaha_player PRIVATE
        winmm ole32 uuid ksuser
        d3d11 dxgi dxguid
        mfplat mf mfreadwrite mfuuid strmiids
    )
endif()

# ==========================================
# 1c. MSVC 专属 (D3D11 渲染 + 编译选项)
# ==========================================
if(MSVC)
    target_sources(apphaha_player PRIVATE
        D3D11Renderer.cpp D3D11Renderer.h
        D3D11DeviceOwner.cpp D3D11DeviceOwner.h
    )
    target_compile_definitions(apphaha_player PRIVATE
        NOMINMAX WIN32_LEAN_AND_MEAN _WINSOCKAPI_
        HAHA_ENABLE_D3D11_NATIVE=1
    )
    target_compile_options(apphaha_player PRIVATE /FIwinsock2.h)
    target_link_libraries(apphaha_player PRIVATE
        d3dcompiler dcomp
    )
endif()

# ==========================================
# 2. QML 前端
# ==========================================
qt_add_qml_module(apphaha_player
    URI haha_player
    QML_FILES
        Main.qml
        MainRoomView.qml
        LiveWatchRoomView.qml
        VodHomeView.qml
        VodPlayerView.qml
        DownloadPane.qml
        LogWindow.qml
    SOURCES
        VodController.h VodController.cpp
        DownloadManager.h DownloadManager.cpp
        VideoRenderItem.h VideoRenderItem.cpp
        AudioFrameQueue.h
        AudioPlayDevice.h AudioPlayDevice.cpp
        QtAudioOutput.h QtAudioOutput.cpp
        AVPacketQueue.h
        AVFrameQueue.h
        LogController.h LogController.cpp
)

# ==========================================
# 3. IDE 文件树分组
# ==========================================
source_group("点播/视频/线程"  FILES VodDecode.cpp VodAudioDecode.cpp VodRender.cpp)
source_group("点播/视频"      FILES ${VOD_VIDEO_SOURCES})
source_group("点播/音频"      FILES ${VOD_AUDIO_SOURCES} IAudioOutput.h QtAudioOutput.h QtAudioOutput.cpp)
source_group("点播/公共"      FILES ${VOD_COMMON_SOURCES})
# source_group("直播"          FILES ${LIVE_SOURCES})  待重构
source_group("公共"           FILES ${COMMON_SOURCES})
source_group("直播/Phase4A"   FILES AudioCaptureWASAPI.h AudioCaptureWASAPI.cpp)
source_group("直播/Phase4B"   FILES AudioEncoderAAC.h AudioEncoderAAC.cpp AudioEncodeTest.cpp)
source_group("直播/Phase4C"   FILES AudioPacketQueue.h)
source_group("直播/Phase5A"   FILES DesktopCaptureDXGI.h DesktopCaptureDXGI.cpp DesktopCaptureTest.cpp)
source_group("直播/Phase5B"   FILES DesktopLiveTest.cpp)
source_group("直播/Phase5C"   FILES DesktopAVLiveTest.cpp)
source_group("直播/Phase6A"   FILES DesktopPipLiveTest.cpp)
source_group("直播/Phase6B"   FILES DesktopPipAVLiveTest.cpp)
source_group("直播/Phase7A"   FILES LiveConfig.h LiveSession.h LiveSession.cpp)
source_group("直播/Phase7B"   FILES LiveTypes.h)
source_group("直播/Phase8A"   FILES SceneConfig.h)
source_group("直播/Phase8B"   FILES SceneRuntime.h)
source_group("直播/Phase8C"   FILES SceneBuilder.h SceneBuilder.cpp)
source_group("直播/Phase9A"   FILES LiveApp.h LiveApp.cpp)
source_group("直播/Phase9B"   FILES CommandLineOptions.h ArgParser.h ArgParser.cpp)
source_group("直播/Phase9C"   FILES Result.h)
source_group("直播/Phase10A"  FILES Logger.h Logger.cpp)
source_group("直播/Phase11A"  FILES LiveApp.h LiveApp.cpp)
source_group("点播/D3D11"     FILES D3D11Renderer.h D3D11Renderer.cpp)
source_group("UI/QML"         FILES
    Main.qml LoginView.qml MainRoomView.qml LiveWatchRoomView.qml VodHomeView.qml
    VodPlayerView.qml DownloadPane.qml
)

# ==========================================
# 4. D3D11 独立测试程序 (仅 MSVC)
# ==========================================
if(WIN32 AND MSVC)
    add_executable(D3D11Test D3D11Test.cpp)
    target_link_libraries(D3D11Test d3d11 d3dcompiler dxgi dxguid)

    # Phase 5A: DXGI Desktop Duplication 桌面采集测试
    add_executable(DesktopCaptureTest
        DesktopCaptureTest.cpp
        DesktopCaptureDXGI.cpp
        Logger.cpp
    )
    target_compile_options(DesktopCaptureTest PRIVATE /utf-8)
    target_link_libraries(DesktopCaptureTest d3d11 dxgi dxguid)

    # Phase 5B: 桌面采集 → NV12 → h264_nvenc → RTMP
    add_executable(DesktopLiveTest
        DesktopLiveTest.cpp
        DesktopCaptureDXGI.cpp
        VideoEncoderH264.cpp
        LivePusher.cpp
        Logger.cpp
    )
    target_include_directories(DesktopLiveTest PRIVATE 3rdparty/ffmpeg/include)
    target_compile_options(DesktopLiveTest PRIVATE /utf-8)
    target_link_libraries(DesktopLiveTest
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavformat.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavcodec.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavutil.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswscale.dll.a
        d3d11 dxgi dxguid winmm
    )

    # Phase 5C: 桌面 + 麦克风 → H264 + AAC → RTMP
    add_executable(DesktopAVLiveTest
        DesktopAVLiveTest.cpp
        DesktopCaptureDXGI.cpp
        VideoEncoderH264.cpp
        AudioCaptureWASAPI.cpp
        AudioEncoderAAC.cpp
        LivePusher.cpp
        Logger.cpp
    )
    target_include_directories(DesktopAVLiveTest PRIVATE 3rdparty/ffmpeg/include)
    target_compile_options(DesktopAVLiveTest PRIVATE /utf-8)
    target_link_libraries(DesktopAVLiveTest
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavformat.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavcodec.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavutil.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswresample.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswscale.dll.a
        d3d11 dxgi dxguid ole32 uuid winmm
    )

    # Phase 6A: 桌面 + 摄像头 PIP 推流
    add_executable(DesktopPipLiveTest
        DesktopPipLiveTest.cpp
        DesktopCaptureDXGI.cpp
        CameraCapture.cpp
        VideoEncoderH264.cpp
        LivePusher.cpp
        Logger.cpp
    )
    target_include_directories(DesktopPipLiveTest PRIVATE 3rdparty/ffmpeg/include)
    target_compile_options(DesktopPipLiveTest PRIVATE /utf-8)
    target_link_libraries(DesktopPipLiveTest
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavformat.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavcodec.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavutil.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswscale.dll.a
        d3d11 dxgi dxguid mfplat mf mfreadwrite mfuuid strmiids winmm
    )

    # Phase 6B: 桌面 + PIP + 麦克风 → H264 + AAC → RTMP
    add_executable(DesktopPipAVLiveTest
        DesktopPipAVLiveTest.cpp
        LiveSession.cpp
        SceneBuilder.cpp
        LiveApp.cpp
        ArgParser.cpp
        Logger.cpp
        DesktopCaptureDXGI.cpp
        CameraCapture.cpp
        VideoEncoderH264.cpp
        AudioCaptureWASAPI.cpp
        AudioEncoderAAC.cpp
        LivePusher.cpp
    )
    target_include_directories(DesktopPipAVLiveTest PRIVATE 3rdparty/ffmpeg/include)
    target_compile_features(DesktopPipAVLiveTest PRIVATE cxx_std_17)
    target_compile_definitions(DesktopPipAVLiveTest PRIVATE NOMINMAX)
    target_compile_options(DesktopPipAVLiveTest PRIVATE /utf-8)
    target_link_libraries(DesktopPipAVLiveTest
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavformat.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavcodec.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavutil.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswresample.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswscale.dll.a
        d3d11 dxgi dxguid mfplat mf mfreadwrite mfuuid strmiids ole32 uuid winmm
    )

    # Phase 4A: WASAPI 麦克风采集测试
    add_executable(AudioCaptureTest AudioCaptureWASAPI.cpp Logger.cpp)
    target_compile_features(AudioCaptureTest PRIVATE cxx_std_17)
    target_compile_definitions(AudioCaptureTest PRIVATE AUDIO_CAPTURE_TEST)
    target_compile_options(AudioCaptureTest PRIVATE /utf-8)
    target_link_libraries(AudioCaptureTest ole32 uuid)

    # Phase 4B: AAC 编码测试
    add_executable(AudioEncodeTest
        AudioEncodeTest.cpp
        AudioCaptureWASAPI.cpp
        AudioEncoderAAC.cpp
        Logger.cpp
    )
    target_compile_features(AudioEncodeTest PRIVATE cxx_std_17)
    target_include_directories(AudioEncodeTest PRIVATE 3rdparty/ffmpeg/include)
    target_compile_options(AudioEncodeTest PRIVATE /utf-8)
    target_link_libraries(AudioEncodeTest
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavcodec.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavutil.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswresample.dll.a
        ole32 uuid
    )

    # Phase 1+4C: RTMP 推流测试 (H264 + AAC 合流)
    add_executable(LiveTest
        LiveTest.cpp
        LivePusher.cpp
        CameraCapture.cpp
        VideoEncoderH264.cpp
        AudioCaptureWASAPI.cpp
        AudioEncoderAAC.cpp
        Logger.cpp
    )
    target_compile_features(LiveTest PRIVATE cxx_std_17)
    target_include_directories(LiveTest PRIVATE 3rdparty/ffmpeg/include)
    target_compile_options(LiveTest PRIVATE /utf-8)
    target_link_libraries(LiveTest
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavformat.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavcodec.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libavutil.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswscale.dll.a
        ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib/libswresample.dll.a
        mfplat mf mfreadwrite mfuuid strmiids
        ole32 uuid
    )
endif()

# ==========================================
# 5. 平台属性
# ==========================================
if(APPLE)
    set_target_properties(apphaha_player PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
        MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
    )
endif()
if(WIN32)
    set_target_properties(apphaha_player PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

# ==========================================
# 6. 第三方库: FFmpeg / SDL2 / SoundTouch
# ==========================================
target_include_directories(apphaha_player PRIVATE
    3rdparty/ffmpeg/include
)

set(FFMPEG_LIB_DIR ${CMAKE_SOURCE_DIR}/3rdparty/ffmpeg/lib)

# SoundTouch 源码编译
set(ST_DIR ${CMAKE_SOURCE_DIR}/3rdparty/soundtouch/source/SoundTouch)
set(ST_SOURCES
    ${ST_DIR}/AAFilter.cpp        ${ST_DIR}/FIFOSampleBuffer.cpp
    ${ST_DIR}/FIRFilter.cpp       ${ST_DIR}/RateTransposer.cpp
    ${ST_DIR}/SoundTouch.cpp      ${ST_DIR}/TDStretch.cpp
    ${ST_DIR}/InterpolateLinear.cpp ${ST_DIR}/InterpolateCubic.cpp
    ${ST_DIR}/InterpolateShannon.cpp
    ${ST_DIR}/cpu_detect_x86.cpp  ${ST_DIR}/mmx_optimized.cpp
    ${ST_DIR}/sse_optimized.cpp
)
target_sources(apphaha_player PRIVATE ${ST_SOURCES})
target_include_directories(apphaha_player PRIVATE
    ${ST_DIR}
    3rdparty/soundtouch/include
)

target_link_libraries(apphaha_player PRIVATE
    Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::Multimedia Qt6::QuickControls2
    Qt6::OpenGL Qt6::Network

    ${FFMPEG_LIB_DIR}/libavformat.dll.a
    ${FFMPEG_LIB_DIR}/libavcodec.dll.a
    ${FFMPEG_LIB_DIR}/libavutil.dll.a
    ${FFMPEG_LIB_DIR}/libswscale.dll.a
    ${FFMPEG_LIB_DIR}/libswresample.dll.a
    ${FFMPEG_LIB_DIR}/libavfilter.dll.a

    ws2_32
)

# (SoundTouch 由源文件编译, 无需 link directory)
