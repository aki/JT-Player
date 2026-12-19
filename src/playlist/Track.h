#pragma once

#include <QString>

// 一首曲目。阶段1只有路径与文件名推导的标题；
// 标签/艺术家/时长/封面在阶段3由 FFmpeg 元数据填充。
struct Track {
    QString path;
    QString title;
    QString artist;
    double duration = 0.0; // 秒，0 = 未知
};
