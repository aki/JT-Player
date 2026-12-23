#pragma once
// 格式路由与标签挑选的纯函数层（不依赖 BASS/FFmpeg/音频设备，供单测）。
// 路由原则：BASS 原生能播的优先走 BASS（轻量、低占用），
// BASS 不支持的格式（M4A/AAC/Opus/WebM/MP4/WMA/APE/DSD 等）走 FFmpeg 解码
// 喂 BASS push stream；BASS 打开失败时也回退 FFmpeg。
// Win32 移植版：QString/QMap/QStringList -> std::wstring/std::map/vector。
#include <map>
#include <string>
#include <vector>

#include "platform/Text.h"

namespace formatroute {

enum class Route { BassFirst, FfmpegOnly, Unsupported };

// BASS（含 bassflac 插件）原生支持
inline std::vector<std::wstring> bassExtensions()
{
    return {L"mp3", L"wav", L"ogg", L"oga", L"flac", L"aiff", L"aif"};
}

// 只能靠 FFmpeg 解码的格式
inline std::vector<std::wstring> ffmpegExtensions()
{
    return {L"m4a", L"m4b", L"aac", L"opus", L"webm", L"mp4",
            L"mka", L"wma", L"ape", L"dsf", L"dff", L"alac",
            // 视频容器：音轨走 FFmpeg 喂 BASS，画面由 VideoDecoder
            // 独立解码画进歌词区（无音轨的纯视频暂不支持）
            L"mkv", L"avi", L"mov", L"flv", L"ts", L"m4v",
            L"mpg", L"mpeg", L"wmv", L"3gp"};
}

inline std::vector<std::wstring> supportedExtensions()
{
    std::vector<std::wstring> out = bassExtensions();
    const std::vector<std::wstring> ff = ffmpegExtensions();
    out.insert(out.end(), ff.begin(), ff.end());
    return out;
}

// extLower 须已小写（同 Qt 版约定）；routeForPath 内部会小写化
inline Route routeForExtension(const std::wstring &extLower)
{
    for (const std::wstring &e : bassExtensions()) {
        if (e == extLower)
            return Route::BassFirst;
    }
    for (const std::wstring &e : ffmpegExtensions()) {
        if (e == extLower)
            return Route::FfmpegOnly;
    }
    return Route::Unsupported;
}

inline Route routeForPath(const std::wstring &path)
{
    return routeForExtension(text::extensionLower(path));
}

inline bool isSupportedFile(const std::wstring &path)
{
    return routeForPath(path) != Route::Unsupported;
}

// 无损编码名（FFmpeg codec name）判断
inline bool isLosslessCodec(const std::wstring &codecName)
{
    const std::wstring name = text::toLowerAscii(codecName);
    // WMA Lossless 与有损同名 wmav2，保守不算无损
    // （Qt 版此检查大小写敏感、"WMAV2" 会误判无损；此处先小写化修正，
    //   FFmpeg 给的 codec 名本就是小写，实际行为不变）
    if (name == L"wmav2")
        return false;
    static const std::vector<std::wstring> lossless = {
        L"flac", L"alac", L"ape", L"wavpack", L"tta", L"tak",
        L"dsd_lsbf", L"dsd_msbf", L"dsd_lsbf_planar", L"dsd_msbf_planar",
        L"pcm_s16le", L"pcm_s24le", L"pcm_s32le", L"pcm_f32le",
        L"pcm_s16be", L"pcm_s24be",
    };
    for (const std::wstring &e : lossless) {
        if (e == name)
            return true;
    }
    return name.rfind(L"pcm_", 0) == 0;
}

// 扩展名层面的无损判断（无 codec 信息时兜底，extLower 须已小写）
inline bool isLosslessExtension(const std::wstring &extLower)
{
    return extLower == L"flac" || extLower == L"wav"
        || extLower == L"aiff" || extLower == L"aif"
        || extLower == L"ape" || extLower == L"dsf"
        || extLower == L"dff" || extLower == L"alac";
}

// 从标签字典（key 已小写化）按候选顺序挑第一个非空值，trim 后返回
inline std::wstring pickTag(const std::map<std::wstring, std::wstring> &tags,
                            const std::vector<std::wstring> &keys)
{
    for (const std::wstring &k : keys) {
        const auto it = tags.find(k);
        if (it == tags.end())
            continue;
        const std::wstring v = text::trim(it->second);
        if (!v.empty())
            return v;
    }
    return std::wstring();
}

inline std::wstring pickTitle(
    const std::map<std::wstring, std::wstring> &tags)
{
    return pickTag(tags, {L"title"});
}
inline std::wstring pickArtist(
    const std::map<std::wstring, std::wstring> &tags)
{
    // album_artist 兜底，避免合辑只标专辑歌手时列表空白
    return pickTag(tags, {L"artist", L"album_artist", L"albumartist",
                          L"performer"});
}
inline std::wstring pickAlbum(
    const std::map<std::wstring, std::wstring> &tags)
{
    return pickTag(tags, {L"album"});
}
inline std::wstring pickLyrics(
    const std::map<std::wstring, std::wstring> &tags)
{
    // ID3 USLT 经 FFmpeg 映射为 lyrics；FLAC 常见 LYRICS/UNSYNCEDLYRICS；
    // MP4 ©lyr 的 key 小写化后为 ©lyr。注意 pickTag 会 trim 首尾空白。
    return pickTag(tags, {L"lyrics", L"unsyncedlyrics", L"uslt",
                          L"\u00A9lyr"});
}

} // namespace formatroute
