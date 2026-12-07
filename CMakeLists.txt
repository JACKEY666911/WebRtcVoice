cmake_minimum_required(VERSION 3.20)
project(WebRtcVoice VERSION 0.1.1 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(WEBRTCVOICE_BUILD_SHARED "构建动态库（OFF 则构建静态库）" ON)
option(WEBRTCVOICE_BUILD_TESTS "构建测试" ON)

# ---------------------------------------------------------------------------
# 外部依赖：全部必需，缺失直接 FATAL_ERROR。
# 本地前缀 third_party/ldc-install（源码编译的 libdatachannel）自动纳入查找。
# ---------------------------------------------------------------------------
if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/ldc-install/lib/cmake/LibDataChannel")
    list(APPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/third_party/ldc-install")
endif()

# libdatachannel 导出的 CMake 配置引用 Threads::Threads / OpenSSL::SSL / OpenSSL::Crypto，
# 消费方须先行查找
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(LibDataChannel REQUIRED)
find_package(Opus QUIET)

# Linux 音频设备层依赖 ALSA
if(UNIX AND NOT APPLE)
    find_package(ALSA REQUIRED)
endif()

# 系统包管理器安装的 opus 通常只提供 pkg-config，补充兜底查找
if(NOT Opus_FOUND)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(OPUS_PC REQUIRED opus)
    find_library(OPUS_LIBRARY opus HINTS ${OPUS_PC_LIBRARY_DIRS})
    if(NOT OPUS_LIBRARY)
        message(FATAL_ERROR "Opus library not found")
    endif()
    add_library(Opus::opus UNKNOWN IMPORTED)
    set_target_properties(Opus::opus PROPERTIES
        IMPORTED_LOCATION "${OPUS_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${OPUS_PC_INCLUDE_DIRS}")
endif()

# nlohmann-json：系统包优先，否则复用 libdatachannel 自带的 deps/json 头
find_package(nlohmann_json QUIET)
if(NOT nlohmann_json_FOUND)
    file(GLOB VC_JSON_DIRS "${CMAKE_SOURCE_DIR}/third_party/libdatachannel*/deps/json/include")
    foreach(d ${VC_JSON_DIRS})
        if(EXISTS "${d}/nlohmann/json.hpp")
            add_library(vc_nlohmann_json INTERFACE IMPORTED)
            set_target_properties(vc_nlohmann_json PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${d}")
            break()
        endif()
    endforeach()
    if(NOT TARGET vc_nlohmann_json)
        message(FATAL_ERROR
            "nlohmann-json not found: run 'bash build_deps.sh ldc' (or bootstrap_deps.ps1 -Step ldc) "
            "to unpack libdatachannel, which provides deps/json; "
            "alternatively install libnlohmann-json3-dev")
    endif()
endif()

# webrtc-audio-processing 预编译产物（编一次后放入 third_party/，必需）
# 兼容两种布局：直接放根目录，或 meson install 的 lib/ + include/ 结构；
# 库名兼容带版本号（webrtc-audio-processing-2）与不带版本号两种。
set(VC_APM_DIR "${CMAKE_SOURCE_DIR}/third_party/webrtc_apm")
if(WIN32)
    set(VC_APM_NAMES webrtc-audio-processing-2.lib webrtc-audio-processing.lib)
else()
    set(VC_APM_NAMES libwebrtc-audio-processing-2.a libwebrtc-audio-processing.a)
endif()
set(VC_APM_LIB "")
foreach(n ${VC_APM_NAMES})
    foreach(d "" lib lib64)
        if(EXISTS "${VC_APM_DIR}/${d}/${n}" OR (d STREQUAL "" AND EXISTS "${VC_APM_DIR}/${n}"))
            set(VC_APM_LIB "${VC_APM_DIR}/${d}/${n}")
            break()
        endif()
    endforeach()
    if(VC_APM_LIB)
        break()
    endif()
endforeach()
if(NOT VC_APM_LIB)
    message(FATAL_ERROR
        "webrtc-audio-processing not found in third_party/webrtc_apm/ "
        "(expected libwebrtc-audio-processing-2.a / webrtc-audio-processing-2.lib). "
        "Build once with meson: see spec 9.4.")
endif()
add_library(webrtc_apm STATIC IMPORTED)
set_target_properties(webrtc_apm PROPERTIES IMPORTED_LOCATION "${VC_APM_LIB}")
# 头文件目录：兼容 include/ 与 include/webrtc-audio-processing-2/
if(EXISTS "${VC_APM_DIR}/include/webrtc-audio-processing-2")
    set(VC_APM_INC "${VC_APM_DIR}/include/webrtc-audio-processing-2")
else()
    set(VC_APM_INC "${VC_APM_DIR}/include")
endif()
set_target_properties(webrtc_apm PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${VC_APM_INC}")
# abseil 静态库（v2 依赖，随产物放入 lib/absl/）
file(GLOB VC_ABSL_LIBS "${VC_APM_DIR}/lib/absl/*.a" "${VC_APM_DIR}/lib/absl/*.lib")
if(VC_ABSL_LIBS)
    if(WIN32)
        set(VC_APM_ABSL_LINK "${VC_ABSL_LIBS}")
    else()
        # Linux 静态库互相依赖，用 start-group 消除顺序问题
        set(VC_APM_ABSL_LINK
            "-Wl,--start-group" ${VC_ABSL_LIBS} "-Wl,--end-group")
    endif()
    set_property(TARGET webrtc_apm APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES ${VC_APM_ABSL_LINK})
endif()

# ---------------------------------------------------------------------------
# 源文件
# ---------------------------------------------------------------------------
set(VC_SOURCES
    core/engine.cpp
    core/call_statemachine.cpp
    core/error_codes.cpp
    audio/apm_wrapper.cpp
    audio/opus_wrapper.cpp
    audio/jitter_buffer.cpp
    audio/media_pipeline.cpp
    audio/pcm_resampler.cpp
    transport/rtc_transport.cpp
    transport/rtp_packet.cpp
    signaling/signaling_adapter_ws.cpp
    common/logger.cpp
    common/callback_thread.cpp
)
if(WIN32)
    list(APPEND VC_SOURCES audio/device_wasapi.cpp)
else()
    list(APPEND VC_SOURCES audio/device_alsa.cpp)
endif()

if(WEBRTCVOICE_BUILD_SHARED)
    add_library(WebRtcVoice SHARED ${VC_SOURCES})
    target_compile_definitions(WebRtcVoice PRIVATE WEBRTC_VOICE_EXPORTS)
else()
    add_library(WebRtcVoice STATIC ${VC_SOURCES})
    target_compile_definitions(WebRtcVoice PUBLIC WEBRTC_VOICE_STATIC)
endif()

# 版本号单一来源：CMakeLists 的 PROJECT_VERSION 注入到 vc_version()
target_compile_definitions(WebRtcVoice PRIVATE VC_VERSION_STRING="${PROJECT_VERSION}")

target_include_directories(WebRtcVoice
    PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# ---------------------------------------------------------------------------
# 依赖链接（全部必需，configure 阶段已保证存在）
# ---------------------------------------------------------------------------
target_link_libraries(WebRtcVoice PRIVATE
    LibDataChannel::LibDataChannel
    Opus::opus
    webrtc_apm)
if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(WebRtcVoice PRIVATE nlohmann_json::nlohmann_json)
else()
    target_link_libraries(WebRtcVoice PRIVATE vc_nlohmann_json)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(WebRtcVoice PRIVATE ALSA::ALSA)
endif()
if(WIN32)
    # ole32: COM；winmm: APM 的 rtc::SystemTimeNanos(timeGetTime)；
    # crypt32: OpenSSL e_capi 引擎(Cert* API)
    target_link_libraries(WebRtcVoice PRIVATE ole32.lib winmm.lib crypt32.lib)
endif()

# ---------------------------------------------------------------------------
# 编译选项
# ---------------------------------------------------------------------------
if(MSVC)
    target_compile_options(WebRtcVoice PRIVATE /W4 /utf-8)
    target_compile_definitions(WebRtcVoice PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(WebRtcVoice PRIVATE -Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
# 安装与 CMake 包导出（消费方 find_package(WebRtcVoice CONFIG)）
#   动态库：.so/.dll 自包含，导出目标即可；
#   静态库：PRIVATE 依赖在导出时会被剥离，故把依赖静态产物捆绑进
#           <prefix>/lib/vclibs/，由 WebRtcVoiceConfig.cmake 补挂回接口。
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS WebRtcVoice EXPORT WebRtcVoiceTargets
    LIBRARY  DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE  DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME  DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION include)
install(EXPORT WebRtcVoiceTargets
    NAMESPACE WebRtcVoice::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WebRtcVoice)

# 静态变体：收集并安装私有依赖产物（libdatachannel 同目录兄弟库 + APM/absl）
if(NOT WEBRTCVOICE_BUILD_SHARED)
    if(WIN32)
        set(VC_LIB_EXT "lib")
    else()
        set(VC_LIB_EXT "a")
    endif()
    set(VC_BUNDLE_LIBS "")
    get_target_property(_ldc_loc LibDataChannel::LibDataChannel IMPORTED_LOCATION)
    if(NOT _ldc_loc)
        get_target_property(_ldc_loc LibDataChannel::LibDataChannel IMPORTED_LOCATION_RELEASE)
    endif()
    if(NOT _ldc_loc)
        get_target_property(_ldc_loc LibDataChannel::LibDataChannel IMPORTED_LOCATION_NOCONFIG)
    endif()
    if(_ldc_loc)
        get_filename_component(_ldc_dir "${_ldc_loc}" DIRECTORY)
        file(GLOB _ldc_sibs "${_ldc_dir}/*.${VC_LIB_EXT}")
        list(APPEND VC_BUNDLE_LIBS ${_ldc_sibs})
    endif()
    list(APPEND VC_BUNDLE_LIBS ${VC_APM_LIB} ${VC_ABSL_LIBS})
    install(FILES ${VC_BUNDLE_LIBS}
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/vclibs)
endif()

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WebRtcVoiceConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/WebRtcVoiceConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WebRtcVoice)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/WebRtcVoiceConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/WebRtcVoiceConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/WebRtcVoiceConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WebRtcVoice)

# ---------------------------------------------------------------------------
# 测试
# ---------------------------------------------------------------------------
if(WEBRTCVOICE_BUILD_TESTS)
    enable_testing()
    add_executable(vc_smoke_test tests/smoke_test.c)
    target_link_libraries(vc_smoke_test PRIVATE WebRtcVoice)
    if(MSVC)
        target_compile_options(vc_smoke_test PRIVATE /utf-8)
    endif()
    add_test(NAME smoke COMMAND vc_smoke_test)

    # 引擎回归：无信令禁止拨号、输入长度上限、信令连接状态回调
    add_executable(vc_engine_p2_test tests/engine_p2_test.c)
    target_link_libraries(vc_engine_p2_test PRIVATE WebRtcVoice)
    if(MSVC)
        target_compile_options(vc_engine_p2_test PRIVATE /utf-8)
    endif()
    add_test(NAME engine_p2 COMMAND vc_engine_p2_test)

    # 双引擎局域网回环
    add_executable(vc_net_loopback_test tests/net_loopback_test.c)
    target_link_libraries(vc_net_loopback_test PRIVATE WebRtcVoice)
    if(MSVC)
        target_compile_options(vc_net_loopback_test PRIVATE /utf-8)
    endif()
    add_test(NAME net_loopback COMMAND vc_net_loopback_test)

    # 设备与编解码验证：直接编译内部源，访问非导出类
    if(WIN32)
        set(VC_DEVICE_TEST_SRC audio/device_wasapi.cpp)
    else()
        set(VC_DEVICE_TEST_SRC audio/device_alsa.cpp)
    endif()
    add_executable(vc_device_test
        tests/device_test.cpp
        ${VC_DEVICE_TEST_SRC}
        audio/pcm_resampler.cpp
        audio/opus_wrapper.cpp
        common/logger.cpp)
    target_include_directories(vc_device_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(vc_device_test PRIVATE Opus::opus webrtc_apm)
    if(UNIX AND NOT APPLE)
        target_link_libraries(vc_device_test PRIVATE ALSA::ALSA)
    endif()
    if(MSVC)
        target_compile_options(vc_device_test PRIVATE /W4 /utf-8)
        target_link_libraries(vc_device_test PRIVATE ole32.lib winmm.lib crypt32.lib)
    endif()
    add_test(NAME device COMMAND vc_device_test)

    # 音频设备自检（C API）：需真实音频设备，无设备时自动 SKIP
    add_executable(vc_selftest_test tests/selftest_test.c)
    target_link_libraries(vc_selftest_test PRIVATE WebRtcVoice)
    if(MSVC)
        target_compile_options(vc_selftest_test PRIVATE /utf-8)
    endif()
    add_test(NAME selftest COMMAND vc_selftest_test)

    # 播放节拍回归：假设备 + 虚拟时钟，断言泵帧严格 100 帧/秒
    find_package(Threads REQUIRED)
    add_executable(vc_pacing_test
        tests/playout_pacing_test.cpp
        tests/transport_stub.cpp
        audio/media_pipeline.cpp
        audio/apm_wrapper.cpp
        audio/opus_wrapper.cpp
        audio/jitter_buffer.cpp
        transport/rtp_packet.cpp
        common/logger.cpp)
    target_include_directories(vc_pacing_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(vc_pacing_test PRIVATE Opus::opus webrtc_apm Threads::Threads)
    if(MSVC)
        target_compile_options(vc_pacing_test PRIVATE /utf-8)
        target_link_libraries(vc_pacing_test PRIVATE winmm.lib)
    endif()
    add_test(NAME pacing COMMAND vc_pacing_test)

    # 媒体启动失败可观测：设备打开失败必须返回错误码并上报 VC_DEV_UNAVAILABLE
    add_executable(vc_start_failure_test
        tests/start_failure_test.cpp
        tests/transport_stub.cpp
        audio/media_pipeline.cpp
        audio/apm_wrapper.cpp
        audio/opus_wrapper.cpp
        audio/jitter_buffer.cpp
        transport/rtp_packet.cpp
        common/logger.cpp)
    target_include_directories(vc_start_failure_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(vc_start_failure_test PRIVATE Opus::opus webrtc_apm Threads::Threads)
    if(MSVC)
        target_compile_options(vc_start_failure_test PRIVATE /utf-8)
        target_link_libraries(vc_start_failure_test PRIVATE winmm.lib)
    endif()
    add_test(NAME start_failure COMMAND vc_start_failure_test)

    # 回调线程自杀防护：回调内 Stop 自身不得死锁，销毁不得崩溃
    add_executable(vc_callback_selfstop_test
        tests/callback_selfstop_test.cpp
        common/callback_thread.cpp)
    target_include_directories(vc_callback_selfstop_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(vc_callback_selfstop_test PRIVATE Threads::Threads)
    if(MSVC)
        target_compile_options(vc_callback_selfstop_test PRIVATE /utf-8)
    endif()
    add_test(NAME callback_selfstop COMMAND vc_callback_selfstop_test)

    # 抖动缓冲重排/去重/预缓冲/丢包跳过
    add_executable(vc_jitter_test
        tests/jitter_test.cpp
        audio/jitter_buffer.cpp)
    target_include_directories(vc_jitter_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(MSVC)
        target_compile_options(vc_jitter_test PRIVATE /utf-8)
    endif()
    add_test(NAME jitter COMMAND vc_jitter_test)

    # 设备边界采样率转换：16k/32k/48k 双向
    add_executable(vc_resampler_test
        tests/resampler_test.cpp
        audio/pcm_resampler.cpp)
    target_include_directories(vc_resampler_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(MSVC)
        target_compile_options(vc_resampler_test PRIVATE /W4 /utf-8)
    endif()
    add_test(NAME resampler COMMAND vc_resampler_test)

    # RTP 头完整解析：CSRC/扩展/padding/动态 PT/RTCP 识别
    add_executable(vc_rtp_header_test
        tests/rtp_header_test.cpp
        transport/rtp_packet.cpp)
    target_include_directories(vc_rtp_header_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR})
    if(MSVC)
        target_compile_options(vc_rtp_header_test PRIVATE /W4 /utf-8)
    endif()
    add_test(NAME rtp_header COMMAND vc_rtp_header_test)

    # 状态机全迁移单测：直接编译内部源
    add_executable(vc_statemachine_test
        tests/statemachine_test.cpp
        core/call_statemachine.cpp)
    target_include_directories(vc_statemachine_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(MSVC)
        target_compile_options(vc_statemachine_test PRIVATE /W4 /utf-8)
    endif()
    add_test(NAME statemachine COMMAND vc_statemachine_test)
endif()
