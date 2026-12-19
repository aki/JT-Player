#pragma once
// 格式路由与标签挑选的纯函数层（不依赖 BASS/FFmpeg/音频设备，供单测）。
// 路由原则：BASS 原生能播的优先走 BASS（轻量、低占用），
// BASS 不支持的格式（M4A/AAC/Opus/WebM/MP4/WMA/APE/DSD 等）走 FFmpeg 解码
// 喂 BASS push stream；BASS 打开失败时也回退 FFmpeg。
#include <QFileInfo>
#include <QMap>
#include <QString>
#include <QStringList>

namespace formatroute {

enum class Route { BassFirst, FfmpegOnly, Unsupported };

// BASS（含 bassflac 插件）原生支持
inline QStringList bassExtensions()
{
    return {QStringLiteral("mp3"), QStringLiteral("wav"),
            QStringLiteral("ogg"), QStringLiteral("oga"),
            QStringLiteral("flac"), QStringLiteral("aiff"),
            QStringLiteral("aif")};
}

// 只能靠 FFmpeg 解码的格式
inline QStringList ffmpegExtensions()
{
    return {QStringLiteral("m4a"), QStringLiteral("m4b"),
            QStringLiteral("aac"), QStringLiteral("opus"),
            QStringLiteral("webm"), QStringLiteral("mp4"),
            QStringLiteral("mka"), QStringLiteral("wma"),
            QStringLiteral("ape"), QStringLiteral("dsf"),
            QStringLiteral("dff"), QStringLiteral("alac")};
}

inline QStringList supportedExtensions()
{
    return bassExtensions() + ffmpegExtensions();
}

inline Route routeForExtension(const QString &extLower)
{
    if (bassExtensions().contains(extLower))
        return Route::BassFirst;
    if (ffmpegExtensions().contains(extLower))
        return Route::FfmpegOnly;
    return Route::Unsupported;
}

inline Route routeForPath(const QString &path)
{
    return routeForExtension(QFileInfo(path).suffix().toLower());
}

inline bool isSupportedFile(const QString &path)
{
    return routeForPath(path) != Route::Unsupported;
}

// 无损编码名（FFmpeg codec name，小写）判断
inline bool isLosslessCodec(const QString &codecName)
{
    static const QStringList lossless = {
        QStringLiteral("flac"), QStringLiteral("alac"),
        QStringLiteral("ape"), QStringLiteral("wavpack"),
        QStringLiteral("tta"), QStringLiteral("tak"),
        QStringLiteral("dsd_lsbf"), QStringLiteral("dsd_msbf"),
        QStringLiteral("dsd_lsbf_planar"), QStringLiteral("dsd_msbf_planar"),
        QStringLiteral("pcm_s16le"), QStringLiteral("pcm_s24le"),
        QStringLiteral("pcm_s32le"), QStringLiteral("pcm_f32le"),
        QStringLiteral("pcm_s16be"), QStringLiteral("pcm_s24be"),
        QStringLiteral("wmav2") /* WMA Lossless 与有损同名，保守不算 */,
    };
    if (codecName == QStringLiteral("wmav2"))
        return false;
    return lossless.contains(codecName.toLower())
        || codecName.toLower().startsWith(QStringLiteral("pcm_"));
}

// 扩展名层面的无损判断（无 codec 信息时兜底）
inline bool isLosslessExtension(const QString &extLower)
{
    return extLower == QStringLiteral("flac") || extLower == QStringLiteral("wav")
        || extLower == QStringLiteral("aiff") || extLower == QStringLiteral("aif")
        || extLower == QStringLiteral("ape") || extLower == QStringLiteral("dsf")
        || extLower == QStringLiteral("dff") || extLower == QStringLiteral("alac");
}

// 从标签字典（key 已小写化）按候选顺序挑第一个非空值，trim 后返回
inline QString pickTag(const QMap<QString, QString> &tags,
                       const QStringList &keys)
{
    for (const QString &k : keys) {
        const QString v = tags.value(k).trimmed();
        if (!v.isEmpty())
            return v;
    }
    return QString();
}

inline QString pickTitle(const QMap<QString, QString> &tags)
{
    return pickTag(tags, {QStringLiteral("title")});
}
inline QString pickArtist(const QMap<QString, QString> &tags)
{
    // album_artist 兜底，避免合辑只标专辑歌手时列表空白
    return pickTag(tags, {QStringLiteral("artist"),
                          QStringLiteral("album_artist"),
                          QStringLiteral("albumartist"),
                          QStringLiteral("performer")});
}
inline QString pickAlbum(const QMap<QString, QString> &tags)
{
    return pickTag(tags, {QStringLiteral("album")});
}
inline QString pickLyrics(const QMap<QString, QString> &tags)
{
    // ID3 USLT 经 FFmpeg 映射为 lyrics；FLAC 常见 LYRICS/UNSYNCEDLYRICS；
    // MP4 ©lyr 的 key 小写化后为 ©lyr。注意 pickTag 会 trim 首尾空白。
    return pickTag(tags, {QStringLiteral("lyrics"),
                          QStringLiteral("unsyncedlyrics"),
                          QStringLiteral("uslt"),
                          QString::fromUtf8("\xC2\xA9lyr")});
}

} // namespace formatroute
