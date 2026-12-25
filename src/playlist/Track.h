#pragma once

#include <string>

// 一首曲目。标题先由文件名推导，后台用 FFmpeg 标签覆盖
// （标题/歌手/专辑/时长），无标签时保持文件名兜底。
// path 为 cleanPath 形式（'/' 分隔），与 Qt 版 playlist.json 存盘一致。
struct Track {
    std::wstring path;
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    double duration = 0.0; // 秒，0 = 未知
    // 在线曲目（旧存盘兼容字段，load 时丢弃，不入平铺列表）：path 为 online://tx/<songmid> 唯一键，
    // 双击时按 musicInfoJson 走音源取链播放，无本地文件。
    std::string onlinePlatform; // 空=本地文件；tx=QQ音乐
    std::wstring songmid;
    std::wstring strMediaMid;
    std::wstring albumId;
    std::wstring imgUrl;
    std::string musicInfoJson; // 洛雪 musicInfo（UTF-8），取链原样传音源
    bool isOnline() const { return !onlinePlatform.empty(); }
};
