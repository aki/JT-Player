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
    std::wstring category; // 树状列表分类（文件夹/导入歌单名），空=按父文件夹推导
};
