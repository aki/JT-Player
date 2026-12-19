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

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets Test)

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
# 播放引擎（静态库，app 与 tests 共用）
# ---------------------------------------------------------------------------
add_library(player_engine STATIC
    src/audio/PlayerEngine.cpp
    src/audio/PlayerEngine.h
    src/playlist/PlaylistModel.cpp
    src/playlist/PlaylistModel.h
    src/playlist/Track.h
    src/app/AppController.cpp
    src/app/AppController.h
    src/audio/WaveformScanner.cpp
    src/audio/WaveformScanner.h
    src/lyrics/LyricsModel.cpp
    src/lyrics/LyricsModel.h
    src/visual/VisualMath.h)
target_include_directories(player_engine PUBLIC src)
target_link_libraries(player_engine PUBLIC Qt6::Core bass)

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
    src/ui/MainWindow.h)
target_link_libraries(jt-player-qt PRIVATE
    player_engine Qt6::Gui Qt6::Widgets)
set_target_properties(jt-player-qt PROPERTIES
    WIN32_EXECUTABLE TRUE
    OUTPUT_NAME "JT Player")

add_custom_command(TARGET jt-player-qt POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASS_DLL}" "$<TARGET_FILE_DIR:jt-player-qt>/bass.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFLAC_DLL}" "$<TARGET_FILE_DIR:jt-player-qt>/bassflac.dll"
    COMMENT "拷贝 bass.dll / bassflac.dll 到输出目录")

# ---------------------------------------------------------------------------
# 测试
# ---------------------------------------------------------------------------
enable_testing()
qt_add_executable(test_player_engine tests/test_player_engine.cpp)
target_link_libraries(test_player_engine PRIVATE player_engine Qt6::Test)
add_custom_command(TARGET test_player_engine POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASS_DLL}" "$<TARGET_FILE_DIR:test_player_engine>/bass.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFLAC_DLL}" "$<TARGET_FILE_DIR:test_player_engine>/bassflac.dll")
add_test(NAME test_player_engine COMMAND test_player_engine -o -,txt)
set_tests_properties(test_player_engine PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
