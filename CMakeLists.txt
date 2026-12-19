cmake_minimum_required(VERSION 3.21)
project(JTPlayerQt VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# bass.h 引入 <wtypes.h>，Windows min/max 宏会污染 std::min/std::max（C2589）。
# 全局禁用宏；源码里 std::min/max 也已用 (std::min) 括号形式双保险。
add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)

if(NOT WIN32)
    message(FATAL_ERROR "JT Player Qt 版只支持 Windows x64（BASS 使用 Windows 包）。")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "请使用 x64 工具链配置（cmake -A x64），当前不是 64 位。")
endif()

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets Network Test)

# ---------------------------------------------------------------------------
# BASS 2.4（Un4seen）：头文件在 third_party/bass/bass.h 入仓；
# bass.dll / bass.lib 不入仓，构建时从官网下载 bass24.zip 提取并校验哈希。
# 授权：个人非商业免费，商用需向 Un4seen 购买授权。
# ---------------------------------------------------------------------------
set(BASS_URL "https://www.un4seen.com/files/bass24.zip")
set(BASS_SHA256 "3a03ec9a33d0f4f9d167660da51c8bb1432e8977496995455ab137277d69636e")
set(BASS_DL_DIR "${CMAKE_BINARY_DIR}/_deps/bass")
set(BASS_ZIP "${BASS_DL_DIR}/bass24.zip")
set(BASS_DLL "${BASS_DL_DIR}/x64/bass.dll")
set(BASS_LIB "${BASS_DL_DIR}/c/x64/bass.lib")

if(NOT EXISTS "${BASS_DLL}" OR NOT EXISTS "${BASS_LIB}")
    file(MAKE_DIRECTORY "${BASS_DL_DIR}")
    message(STATUS "下载 BASS: ${BASS_URL}")
    file(DOWNLOAD "${BASS_URL}" "${BASS_ZIP}"
        EXPECTED_HASH "SHA256=${BASS_SHA256}"
        STATUS _bass_status
        SHOW_PROGRESS)
    list(GET _bass_status 0 _bass_code)
    list(GET _bass_status 1 _bass_msg)
    if(NOT _bass_code EQUAL 0)
        message(FATAL_ERROR
            "BASS 下载/校验失败（${_bass_msg}）。\n"
            "可能是网络问题，或官网更新了 bass24.zip 导致哈希变化。\n"
            "请手动下载 ${BASS_URL} 核对后，更新 CMakeLists.txt 中的 BASS_SHA256，"
            "或把 x64/bass.dll 与 c/x64/bass.lib 放到 ${BASS_DL_DIR} 对应位置后重新配置。")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar xf "${BASS_ZIP}"
        WORKING_DIRECTORY "${BASS_DL_DIR}"
        RESULT_VARIABLE _bass_extract)
    if(NOT _bass_extract EQUAL 0 OR NOT EXISTS "${BASS_DLL}" OR NOT EXISTS "${BASS_LIB}")
        message(FATAL_ERROR
            "BASS 解压后未找到 x64/bass.dll 或 c/x64/bass.lib，官网包结构可能已变化，"
            "请检查 ${BASS_ZIP} 内容并调整 CMakeLists.txt。")
    endif()
endif()

add_library(bass SHARED IMPORTED)
set_target_properties(bass PROPERTIES
    IMPORTED_LOCATION "${BASS_DLL}"
    IMPORTED_IMPLIB "${BASS_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/bass")

# ---------------------------------------------------------------------------
# bassflac 插件（FLAC 解码）：同样构建时下载校验，dll 拷到 exe 旁运行时加载。
# ---------------------------------------------------------------------------
set(BASSFLAC_URL "https://www.un4seen.com/files/bassflac24.zip")
set(BASSFLAC_SHA256 "147280210f62a80e52094e1822e73a16fd3b1a8c9c857c24dcca7dcfcb4ffa14")
set(BASSFLAC_DL_DIR "${CMAKE_BINARY_DIR}/_deps/bassflac")
set(BASSFLAC_ZIP "${BASSFLAC_DL_DIR}/bassflac24.zip")
set(BASSFLAC_DLL "${BASSFLAC_DL_DIR}/x64/bassflac.dll")

if(NOT EXISTS "${BASSFLAC_DLL}")
    file(MAKE_DIRECTORY "${BASSFLAC_DL_DIR}")
    message(STATUS "下载 bassflac: ${BASSFLAC_URL}")
    file(DOWNLOAD "${BASSFLAC_URL}" "${BASSFLAC_ZIP}"
        EXPECTED_HASH "SHA256=${BASSFLAC_SHA256}"
        STATUS _flac_status
        SHOW_PROGRESS)
    list(GET _flac_status 0 _flac_code)
    list(GET _flac_status 1 _flac_msg)
    if(NOT _flac_code EQUAL 0)
        message(FATAL_ERROR
            "bassflac 下载/校验失败（${_flac_msg}）。\n"
            "可能是网络问题，或官网更新了 bassflac24.zip 导致哈希变化。\n"
            "请手动下载 ${BASSFLAC_URL} 核对后，更新 CMakeLists.txt 中的 BASSFLAC_SHA256，"
            "或把 x64/bassflac.dll 放到 ${BASSFLAC_DL_DIR}/x64/ 后重新配置。")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar xf "${BASSFLAC_ZIP}"
        WORKING_DIRECTORY "${BASSFLAC_DL_DIR}"
        RESULT_VARIABLE _flac_extract)
    if(NOT _flac_extract EQUAL 0 OR NOT EXISTS "${BASSFLAC_DLL}")
        message(FATAL_ERROR
            "bassflac 解压后未找到 x64/bassflac.dll，官网包结构可能已变化，"
            "请检查 ${BASSFLAC_ZIP} 内容并调整 CMakeLists.txt。")
    endif()
endif()



# ---------------------------------------------------------------------------
# BASS_FX 2.4（阶段4 EQ）：头文件 third_party/bass_fx/bass_fx.h 入仓；
# bass_fx.dll/lib 不入仓，构建时从官网下载校验。/DELAYLOAD：真正开 EQ
# 前不加载，保持低占用；代码先查 eqAvailable()，DLL 缺失不崩溃。
# 授权：随 BASS，非商业免费，商用需授权。
# ---------------------------------------------------------------------------
set(BASSFX_URL "https://www.un4seen.com/files/z/0/bass_fx24.zip")
set(BASSFX_SHA256 "a4baf602865941963127acb15ed12627d108189f99c2757970432ae7da0366cd")
set(BASSFX_DL_DIR "${CMAKE_BINARY_DIR}/_deps/bassfx")
set(BASSFX_ZIP "${BASSFX_DL_DIR}/bass_fx24.zip")
set(BASSFX_DLL "${BASSFX_DL_DIR}/x64/bass_fx.dll")
set(BASSFX_LIB "${BASSFX_DL_DIR}/C/x64/bass_fx.lib")

if(NOT EXISTS "${BASSFX_DLL}" OR NOT EXISTS "${BASSFX_LIB}")
    file(MAKE_DIRECTORY "${BASSFX_DL_DIR}")
    message(STATUS "下载 BASS_FX: ${BASSFX_URL}")
    file(DOWNLOAD "${BASSFX_URL}" "${BASSFX_ZIP}"
        EXPECTED_HASH "SHA256=${BASSFX_SHA256}"
        STATUS _bassfx_status
        SHOW_PROGRESS)
    list(GET _bassfx_status 0 _bassfx_code)
    list(GET _bassfx_status 1 _bassfx_msg)
    if(NOT _bassfx_code EQUAL 0)
        message(FATAL_ERROR
            "BASS_FX 下载/校验失败（${_bassfx_msg}）。\n"
            "请手动下载 ${BASSFX_URL} 核对后更新 CMakeLists.txt 中的 "
            "BASSFX_SHA256，或把 x64/bass_fx.dll 与 C/x64/bass_fx.lib "
            "放到 ${BASSFX_DL_DIR} 对应位置后重新配置。")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar xf "${BASSFX_ZIP}"
        WORKING_DIRECTORY "${BASSFX_DL_DIR}"
        RESULT_VARIABLE _bassfx_extract)
    if(NOT _bassfx_extract EQUAL 0 OR NOT EXISTS "${BASSFX_DLL}"
       OR NOT EXISTS "${BASSFX_LIB}")
        message(FATAL_ERROR
            "BASS_FX 解压后未找到 x64/bass_fx.dll 或 C/x64/bass_fx.lib，"
            "官网包结构可能已变化，请检查 ${BASSFX_ZIP} 并调整 CMakeLists.txt。")
    endif()
endif()

add_library(bass_fx SHARED IMPORTED)
set_target_properties(bass_fx PROPERTIES
    IMPORTED_LOCATION "${BASSFX_DLL}"
    IMPORTED_IMPLIB "${BASSFX_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/bass_fx")

# ---------------------------------------------------------------------------
# FFmpeg（阶段3）：LGPL shared 构建，动态链接。固定 BtbN autobuild 版本，
# 构建时下载校验哈希，DLL/头文件/lib 不入仓。只用 avformat/avcodec/
# avutil/swresample 四个 DLL（不带 avfilter/avdevice/swscale 与 exe 工具）。
# /DELAYLOAD：真正调用 FFmpeg 前不加载 DLL，保持 Widgets 版低占用；
# 调用前代码里先查 ffmpeg::available()，DLL 缺失时跳过而非崩溃。
# 授权：LGPL v3（BtbN lgpl 包），动态链接分发需附 LICENSE 并可替换 DLL。
# ---------------------------------------------------------------------------
set(FFMPEG_VERSION_DIR "ffmpeg-n8.1.4-43-gfc652537fd-win64-lgpl-shared-8.1")
set(FFMPEG_URL "https://github.com/BtbN/FFmpeg-Builds/releases/download/autobuild-2026-12-19-13-21/${FFMPEG_VERSION_DIR}.zip")
set(FFMPEG_SHA256 "39079964544096420d8584e7fe4e2f793b41b161adf771b3de2b38ae926c18bb")
set(FFMPEG_DL_DIR "${CMAKE_BINARY_DIR}/_deps/ffmpeg")
set(FFMPEG_ZIP "${FFMPEG_DL_DIR}/ffmpeg-lgpl-shared.zip")
set(FFMPEG_ROOT "${FFMPEG_DL_DIR}/${FFMPEG_VERSION_DIR}")
set(FFMPEG_DLLS avcodec-62.dll avformat-62.dll avutil-60.dll swresample-6.dll)

if(NOT EXISTS "${FFMPEG_ROOT}/include/libavformat/avformat.h")
    file(MAKE_DIRECTORY "${FFMPEG_DL_DIR}")
    message(STATUS "下载 FFmpeg (LGPL shared): ${FFMPEG_URL}")
    file(DOWNLOAD "${FFMPEG_URL}" "${FFMPEG_ZIP}"
        EXPECTED_HASH "SHA256=${FFMPEG_SHA256}"
        STATUS _ffmpeg_status
        SHOW_PROGRESS)
    list(GET _ffmpeg_status 0 _ffmpeg_code)
    list(GET _ffmpeg_status 1 _ffmpeg_msg)
    if(NOT _ffmpeg_code EQUAL 0)
        message(FATAL_ERROR
            "FFmpeg 下载/校验失败（${_ffmpeg_msg}）。\n"
            "请手动下载 ${FFMPEG_URL} 核对哈希后更新 CMakeLists.txt 中的 "
            "FFMPEG_SHA256，或把解压后的 ${FFMPEG_VERSION_DIR} 放到 "
            "${FFMPEG_DL_DIR}/ 后重新配置。")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar xf "${FFMPEG_ZIP}"
        WORKING_DIRECTORY "${FFMPEG_DL_DIR}"
        RESULT_VARIABLE _ffmpeg_extract)
    if(NOT _ffmpeg_extract EQUAL 0
       OR NOT EXISTS "${FFMPEG_ROOT}/include/libavformat/avformat.h")
        message(FATAL_ERROR
            "FFmpeg 解压后未找到 include/libavformat/avformat.h，包结构可能已变化，"
            "请检查 ${FFMPEG_ZIP} 内容并调整 CMakeLists.txt。")
    endif()
endif()

foreach(_pair "avformat:avformat-62" "avcodec:avcodec-62"
              "avutil:avutil-60" "swresample:swresample-6")
    string(REPLACE ":" ";" _parts "${_pair}")
    list(GET _parts 0 _ff)
    list(GET _parts 1 _dll)
    add_library(ffmpeg_${_ff} SHARED IMPORTED)
    set_target_properties(ffmpeg_${_ff} PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_ROOT}/bin/${_dll}.dll"
        IMPORTED_IMPLIB "${FFMPEG_ROOT}/lib/${_ff}.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_ROOT}/include")
endforeach()

# delay-load 选项（exe 目标用）：DLL 名与 FfmpegDecoder.cpp 中一致
set(FFMPEG_DELAYLOAD_OPTIONS "")
foreach(_dll ${FFMPEG_DLLS})
    list(APPEND FFMPEG_DELAYLOAD_OPTIONS "/DELAYLOAD:${_dll}")
endforeach()

# ---------------------------------------------------------------------------
# 播放引擎（静态库，app 与 tests 共用）
# ---------------------------------------------------------------------------
add_library(player_engine STATIC
    src/audio/PlayerEngine.cpp
    src/audio/PlayerEngine.h
    src/audio/FfmpegDecoder.cpp
    src/audio/FfmpegDecoder.h
    src/audio/FormatRoute.h
    src/audio/EqSettings.h
    src/playlist/PlaylistModel.cpp
    src/playlist/PlaylistModel.h
    src/playlist/Track.h
    src/app/AppController.cpp
    src/app/AppController.h
    src/audio/WaveformScanner.cpp
    src/audio/WaveformScanner.h
    src/lyrics/LyricsModel.cpp
    src/lyrics/LyricsModel.h
    src/lyrics/OnlineLyrics.cpp
    src/lyrics/OnlineLyrics.h
    src/visual/VisualMath.h)
target_include_directories(player_engine PUBLIC src)
target_link_libraries(player_engine PUBLIC Qt6::Core Qt6::Network bass bass_fx
    ffmpeg_avformat ffmpeg_avcodec ffmpeg_avutil ffmpeg_swresample)

# ---------------------------------------------------------------------------
# 主程序
# ---------------------------------------------------------------------------
# Widgets 自绘界面（无 QML/Quick）：旧 QML 版在 qml-legacy/ 保留，不参与构建
qt_add_executable(jt-player-qt
    src/app/main.cpp
    src/ui/Theme.h
    src/ui/Meters.cpp
    src/ui/Meters.h
    src/ui/LyricsWidget.cpp
    src/ui/LyricsWidget.h
    src/ui/MainWindow.cpp
    src/ui/MainWindow.h
    src/ui/EqPanel.cpp
    src/ui/EqPanel.h
    src/ui/SettingsPanel.cpp
    src/ui/SettingsPanel.h)
target_link_libraries(jt-player-qt PRIVATE
    player_engine Qt6::Gui Qt6::Widgets)
set_target_properties(jt-player-qt PROPERTIES
    WIN32_EXECUTABLE TRUE
    OUTPUT_NAME "JT Player")

target_link_options(jt-player-qt PRIVATE ${FFMPEG_DELAYLOAD_OPTIONS} "/DELAYLOAD:bass_fx.dll")
target_link_libraries(jt-player-qt PRIVATE delayimp)

add_custom_command(TARGET jt-player-qt POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASS_DLL}" "$<TARGET_FILE_DIR:jt-player-qt>/bass.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFLAC_DLL}" "$<TARGET_FILE_DIR:jt-player-qt>/bassflac.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFX_DLL}" "$<TARGET_FILE_DIR:jt-player-qt>/bass_fx.dll"
    COMMENT "拷贝 bass.dll / bassflac.dll / bass_fx.dll 到输出目录")
foreach(_dll ${FFMPEG_DLLS})
    add_custom_command(TARGET jt-player-qt POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${FFMPEG_ROOT}/bin/${_dll}"
                "$<TARGET_FILE_DIR:jt-player-qt>/${_dll}")
endforeach()

# ---------------------------------------------------------------------------
# 测试
# ---------------------------------------------------------------------------
enable_testing()
qt_add_executable(test_player_engine tests/test_player_engine.cpp)
target_link_libraries(test_player_engine PRIVATE player_engine Qt6::Test)
target_link_options(test_player_engine PRIVATE ${FFMPEG_DELAYLOAD_OPTIONS} "/DELAYLOAD:bass_fx.dll")
target_link_libraries(test_player_engine PRIVATE delayimp)
add_custom_command(TARGET test_player_engine POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASS_DLL}" "$<TARGET_FILE_DIR:test_player_engine>/bass.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFLAC_DLL}" "$<TARGET_FILE_DIR:test_player_engine>/bassflac.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFX_DLL}" "$<TARGET_FILE_DIR:test_player_engine>/bass_fx.dll")
foreach(_dll ${FFMPEG_DLLS})
    add_custom_command(TARGET test_player_engine POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${FFMPEG_ROOT}/bin/${_dll}"
                "$<TARGET_FILE_DIR:test_player_engine>/${_dll}")
endforeach()
add_test(NAME test_player_engine COMMAND test_player_engine -o -,txt)
set_tests_properties(test_player_engine PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
