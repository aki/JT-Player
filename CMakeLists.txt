cmake_minimum_required(VERSION 3.21)
project(JTPlayerWin32 VERSION 1.0.28 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# bass.h 引入 <wtypes.h>，Windows min/max 宏会污染 std::min/std::max（C2589）。
add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE
    WINVER=0x0A00 _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000000)
add_compile_options(/utf-8)

# .rc 是 UTF-8 无 BOM，rc.exe 不吃上面的 /utf-8，默认按系统 ANSI
# 代码页读会把版本资源中文存成乱码（任务管理器进程名 “JT Player é™…”）。
# /c 65001 明确告诉 rc 按 UTF-8 读；JTPlayer.rc.in 首行另有
# #pragma code_page(65001) 双保险，任一生效即可。
set(CMAKE_RC_FLAGS "/c 65001")

# 静态 CRT：单 exe 不依赖 VC++ 运行库
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT WIN32)
    message(FATAL_ERROR "JT Player Win32 版只支持 Windows x64。")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "请使用 x64 工具链配置（cmake -A x64）。")
endif()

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
# 手动动态加载（LoadLibrary + GetProcAddress，见 FfmpegDecoder.cpp）：
# BtbN 的 .lib 是 dlltool 生成的导入库，MSVC 忽略对它的 /DELAYLOAD
# （实测导入表仍是普通导入），故不链接导入库、只用头文件；
# 真正调用前先查 ffmpeg::available()，DLL 缺失时跳过而非崩溃。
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

# 只用头文件，不链接导入库（手动动态加载，理由见上）
add_library(ffmpeg_headers INTERFACE)
target_include_directories(ffmpeg_headers INTERFACE "${FFMPEG_ROOT}/include")

# ---------------------------------------------------------------------------
# QuickJS-ng（S0 在线音源引擎）：第三方音源脚本沙箱，静态编译进 exe。
# 固定版本 + SHA256 校验；不用其 libc 模块（脚本无文件/进程访问），
# 只链接核心 qjs 静态库。授权：MIT。
# ---------------------------------------------------------------------------
include(FetchContent)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
FetchContent_Declare(quickjs_ng
    URL "https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.12.1.tar.gz"
    URL_HASH "SHA256=c2c54b76ca2f52ffea49658a61c5111449cfe0f94e62510bd3bd7a12e2e18884")
FetchContent_MakeAvailable(quickjs_ng)
# 其 CLI 工具不参与本项目构建
foreach(_qjs_tool qjsc qjs_exe)
    if(TARGET ${_qjs_tool})
        set_target_properties(${_qjs_tool} PROPERTIES EXCLUDE_FROM_ALL TRUE)
    endif()
endforeach()


# ---------------------------------------------------------------------------
# 逻辑层静态库（W0：无 Qt，引擎/列表/歌词/控制器 + platform）
# ---------------------------------------------------------------------------
add_library(player_engine STATIC
    src/audio/PlayerEngine.cpp
    src/audio/PlayerEngine.h
    src/audio/CommandQueue.h
    src/audio/FfmpegDecoder.cpp
    src/audio/FfmpegDecoder.h
    src/audio/FormatRoute.h
    src/audio/EqSettings.h
    src/audio/WaveformScanner.cpp
    src/audio/WaveformScanner.h
    src/playlist/PlaylistModel.cpp
    src/playlist/PlaylistModel.h
    src/playlist/Track.h
    src/lyrics/LyricsModel.cpp
    src/lyrics/LyricsModel.h
    src/lyrics/OnlineLyrics.cpp
    src/lyrics/OnlineLyrics.h
    src/online/SourceEngine.cpp
    src/online/SourceEngine.h
    src/online/OnlineSearch.cpp
    src/online/OnlineSearch.h
    src/online/DownloadBatch.h
    src/online/Updater.cpp
    src/online/Updater.h
    src/app/AppController.cpp
    src/app/AppController.h
    src/platform/Text.cpp
    src/platform/Text.h
    src/platform/Json.cpp
    src/platform/Json.h
    src/visual/VisualMath.h
    src/ui/Theme.cpp
    src/ui/Theme.h)
target_include_directories(player_engine PUBLIC src)
target_link_libraries(player_engine PUBLIC bass bass_fx
    winhttp shell32 ole32 bcrypt)
target_link_libraries(player_engine PRIVATE qjs)
target_link_libraries(player_engine PRIVATE ffmpeg_headers)

# ---------------------------------------------------------------------------
# W0 控制台测试程序（无界面；W1 起主程序为 Win32+D2D 窗口）
# 用法：jt_tests.exe            跑全部逻辑测试，退出码 0=全过
#       jt_tests.exe --play <文件>  打开并播放，打印状态（手动验证）
# ---------------------------------------------------------------------------
enable_testing()
add_executable(jt_tests tests/test_main.cpp)
target_link_libraries(jt_tests PRIVATE player_engine)
target_link_options(jt_tests PRIVATE "/DELAYLOAD:bass_fx.dll")
target_link_libraries(jt_tests PRIVATE delayimp)
add_custom_command(TARGET jt_tests POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASS_DLL}" "$<TARGET_FILE_DIR:jt_tests>/bass.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFLAC_DLL}" "$<TARGET_FILE_DIR:jt_tests>/bassflac.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFX_DLL}" "$<TARGET_FILE_DIR:jt_tests>/bass_fx.dll")
foreach(_dll ${FFMPEG_DLLS})
    add_custom_command(TARGET jt_tests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${FFMPEG_ROOT}/bin/${_dll}"
                "$<TARGET_FILE_DIR:jt_tests>/${_dll}")
endforeach()
add_test(NAME jt_tests COMMAND jt_tests)

# ---------------------------------------------------------------------------
# 主程序：Win32 窗口 + Direct2D/DirectWrite 三栏界面 + 仪表 +
# 自绘标题栏 + EQ/设置浮层面板（含换肤）+ 托盘/媒体键/单实例（W5）
# windowscodecs=WIC 封面解码，comdlg32=添加文件对话框，
# dwmapi=无边框窗口阴影/圆角（系统库，零第三方界面依赖）
# W6 定版 1.0.0：exe 版本资源由 JTPlayer.rc.in 按 PROJECT_VERSION 生成，
# 关于面板版本号走 JT_PLAYER_VERSION 宏，改版本只改 project() 一处。
# ---------------------------------------------------------------------------
configure_file(src/win32/JTPlayer.rc.in
    "${CMAKE_CURRENT_BINARY_DIR}/JTPlayer.rc" @ONLY)
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/JTPlayer.rc"
    PROPERTIES OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/win32/JTPlayer.ico")
add_executable(JTPlayer WIN32
    src/app_win32.cpp
    src/win32/JTApp.cpp
    src/win32/JTApp.h
    "${CMAKE_CURRENT_BINARY_DIR}/JTPlayer.rc")
target_compile_definitions(JTPlayer PRIVATE
    JT_PLAYER_VERSION="${PROJECT_VERSION}")
target_link_libraries(JTPlayer PRIVATE player_engine d2d1 dwrite
    windowscodecs comdlg32 comctl32 dwmapi uxtheme d3d11 dxgi dcomp)
target_link_options(JTPlayer PRIVATE "/DELAYLOAD:bass_fx.dll")
target_link_libraries(JTPlayer PRIVATE delayimp)
add_custom_command(TARGET JTPlayer POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASS_DLL}" "$<TARGET_FILE_DIR:JTPlayer>/bass.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFLAC_DLL}" "$<TARGET_FILE_DIR:JTPlayer>/bassflac.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${BASSFX_DLL}" "$<TARGET_FILE_DIR:JTPlayer>/bass_fx.dll"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/skins" "$<TARGET_FILE_DIR:JTPlayer>/skins")
foreach(_dll ${FFMPEG_DLLS})
    add_custom_command(TARGET JTPlayer POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${FFMPEG_ROOT}/bin/${_dll}"
                "$<TARGET_FILE_DIR:JTPlayer>/${_dll}")
endforeach()

# ---------------------------------------------------------------------------
# P1-3 构建优化：LTO/IPO（/GL+/LTCG）+ /O2 /Gw + /OPT:REF,ICF。
# 只作用于 Release；IPO 不可用时静默跳过，不阻断构建。
# ---------------------------------------------------------------------------
include(CheckIPOSupported)
check_ipo_supported(RESULT _ipo_ok OUTPUT _ipo_msg)
foreach(_target player_engine JTPlayer jt_tests qjs)
    if(TARGET ${_target})
        if(_ipo_ok)
            set_property(TARGET ${_target} PROPERTY
                INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        endif()
        target_compile_options(${_target} PRIVATE
            $<$<CONFIG:Release>:/O2> $<$<CONFIG:Release>:/Gw>)
    endif()
endforeach()
foreach(_target JTPlayer jt_tests)
    target_link_options(${_target} PRIVATE
        $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endforeach()
