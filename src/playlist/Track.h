#pragma once

#include <QString>

// 一首曲目。标题先由文件名推导，阶段3起后台用 FFmpeg 标签覆盖
// （标题/歌手/专辑/时长），无标签时保持文件名兜底。
struct Track {
    QString path;
    QString title;
    QString artist;
    QString album;
    double duration = 0.0; // 秒，0 = 未知
};
