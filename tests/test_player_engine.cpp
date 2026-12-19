#include <QtTest>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "audio/FfmpegDecoder.h"
#include "audio/EqSettings.h"
#include "audio/FormatRoute.h"
#include "audio/PlayerEngine.h"
#include "lyrics/LyricsModel.h"
#include "lyrics/OnlineLyrics.h"
#include "playlist/PlaylistModel.h"
#include "visual/VisualMath.h"

#include <cmath>

// 测试不依赖音频设备（CI runner 可能无声卡）：
// 验格式判断、引擎纯逻辑、列表增删/搜索/排序/持久化、循环模式下一首逻辑。
class TestPlayerEngine : public QObject
{
    Q_OBJECT

private slots:
    void supportedFormats()
    {
        QVERIFY(PlayerEngine::isSupportedFile("song.mp3"));
        QVERIFY(PlayerEngine::isSupportedFile("D:/music/Track.FLAC"));
        QVERIFY(PlayerEngine::isSupportedFile("a.ogg"));
        QVERIFY(PlayerEngine::isSupportedFile("a.wav"));
        QVERIFY(PlayerEngine::isSupportedFile("a.m4a"));
        QVERIFY(PlayerEngine::isSupportedFile("a.aac"));
        QVERIFY(PlayerEngine::isSupportedFile("a.opus"));
        QVERIFY(PlayerEngine::isSupportedFile("a.webm"));
        QVERIFY(PlayerEngine::isSupportedFile("a.mp4"));
        QVERIFY(PlayerEngine::isSupportedFile("a.wma"));
        QVERIFY(PlayerEngine::isSupportedFile("a.ape"));
        QVERIFY(PlayerEngine::isSupportedFile("a.dsf"));
        QVERIFY(PlayerEngine::isSupportedFile("a.dff"));
        QVERIFY(!PlayerEngine::isSupportedFile("cover.jpg"));
        QVERIFY(!PlayerEngine::isSupportedFile("notes.txt"));
        QVERIFY(!PlayerEngine::isSupportedFile("noext"));
    }

    void formatRouting()
    {
        using formatroute::Route;
        // BASS 原生优先
        QVERIFY(formatroute::routeForPath("a.mp3") == Route::BassFirst);
        QVERIFY(formatroute::routeForPath("a.FLAC") == Route::BassFirst);
        QVERIFY(formatroute::routeForPath("a.ogg") == Route::BassFirst);
        QVERIFY(formatroute::routeForPath("a.wav") == Route::BassFirst);
        // FFmpeg 专属
        QVERIFY(formatroute::routeForPath("a.m4a") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.aac") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.opus") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.webm") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.mp4") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.wma") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.ape") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.dsf") == Route::FfmpegOnly);
        QVERIFY(formatroute::routeForPath("a.txt") == Route::Unsupported);
        QVERIFY(formatroute::routeForPath("noext") == Route::Unsupported);
        // 无损判断
        QVERIFY(formatroute::isLosslessCodec("flac"));
        QVERIFY(formatroute::isLosslessCodec("alac"));
        QVERIFY(formatroute::isLosslessCodec("ape"));
        QVERIFY(formatroute::isLosslessCodec("dsd_lsbf_planar"));
        QVERIFY(formatroute::isLosslessCodec("pcm_s24le"));
        QVERIFY(!formatroute::isLosslessCodec("aac"));
        QVERIFY(!formatroute::isLosslessCodec("opus"));
        QVERIFY(!formatroute::isLosslessCodec("mp3float"));
        QVERIFY(formatroute::isLosslessExtension("dsf"));
        QVERIFY(!formatroute::isLosslessExtension("m4a")); // 容器不定，靠 codec
    }

    void tagPicking()
    {
        QMap<QString, QString> tags;
        tags["title"] = "  渡口  ";
        tags["album_artist"] = "蔡琴";
        tags["album"] = "机遇";
        QCOMPARE(formatroute::pickTitle(tags), QStringLiteral("渡口")); // trim
        QCOMPARE(formatroute::pickArtist(tags), QStringLiteral("蔡琴")); // album_artist 兜底
        QCOMPARE(formatroute::pickAlbum(tags), QStringLiteral("机遇"));
        tags["artist"] = "蔡琴本人";
        QCOMPARE(formatroute::pickArtist(tags), QStringLiteral("蔡琴本人")); // artist 优先
        QVERIFY(formatroute::pickTitle({}).isEmpty());
        QVERIFY(formatroute::pickArtist({{"artist", "   "}}).isEmpty()); // 纯空白算空
    }

    void playlistTagUpdate()
    {
        PlaylistModel list;
        list.addPaths({"D:/m/song.m4a"});
        list.updateTrackTags("D:/m/song.m4a", "渡口", "蔡琴", "机遇", 227.0);
        QCOMPARE(list.trackAt(0).title, QStringLiteral("渡口"));
        QCOMPARE(list.trackAt(0).artist, QStringLiteral("蔡琴"));
        QCOMPARE(list.trackAt(0).album, QStringLiteral("机遇"));
        QCOMPARE(list.trackAt(0).duration, 227.0);
        // 空标签不覆盖已有值；未知路径无操作
        list.updateTrackTags("D:/m/song.m4a", "", "", "", 0);
        QCOMPARE(list.trackAt(0).title, QStringLiteral("渡口"));
        list.updateTrackTags("D:/m/none.mp3", "x", "y", "z", 1);
        QCOMPARE(list.totalCount(), 1);
    }

    void ffmpegMissingFileIsSafe()
    {
        // DLL 在 CI 产物旁存在、本地可能缺失；两种情况都不能崩溃
        TrackTags tags;
        QVERIFY(!ffmpeg::readTags("D:/no/such/file.m4a", tags, true));
        QVERIFY(ffmpeg::scanPeaks("D:/no/such/file.m4a", 16).isEmpty());
        FfmpegDecoder decoder;
        QString error;
        QVERIFY(!decoder.open("D:/no/such/file.m4a", error));
        QVERIFY(!error.isEmpty());
    }

    void initialState()
    {
        PlayerEngine engine;
        QVERIFY(engine.state() == PlayerEngine::State::Stopped
                || engine.state() == PlayerEngine::State::Error);
        QVERIFY(!engine.playing());
        QCOMPARE(engine.position(), 0.0);
        QCOMPARE(engine.duration(), 0.0);
        QVERIFY(engine.fileName().isEmpty());
    }

    void volumeClamp()
    {
        PlayerEngine engine;
        engine.setVolume(1.5);
        QCOMPARE(engine.volume(), 1.0);
        engine.setVolume(-0.5);
        QCOMPARE(engine.volume(), 0.0);
        engine.setVolume(0.42);
        QCOMPARE(engine.volume(), 0.42);
    }

    void controlsWithoutFileAreSafe()
    {
        PlayerEngine engine;
        engine.play();
        engine.pause();
        engine.stop();
        engine.seek(10.0);
        QVERIFY(!engine.playing());
        // 阶段2数据接口无声道时返回零值，不崩溃
        QCOMPARE(engine.getLevels().size(), 2);
        QCOMPARE(engine.getFft().size(), 512);
    }

    void playlistAddAndDedup()
    {
        PlaylistModel list;
        QCOMPARE(list.addPaths({"D:/m/a.mp3", "D:/m/b.flac", "D:/m/cover.jpg"}), 2);
        QCOMPARE(list.totalCount(), 2);
        QCOMPARE(list.addPaths({"D:/m/a.mp3"}), 0); // 去重
        QCOMPARE(list.trackAt(0).title, QString("a"));
        QCOMPARE(list.trackAt(1).title, QString("b"));
    }

    void playlistFolderScan()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QDir d(dir.path());
        d.mkpath("sub/deep");
        for (const QString &rel : {"one.mp3", "two.flac", "sub/three.ogg",
                                   "sub/deep/four.wav", "sub/readme.txt"}) {
            QFile f(d.filePath(rel));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("x");
        }
        PlaylistModel list;
        QCOMPARE(list.addFolderPath(dir.path()), 4); // 递归且只收音频
        QCOMPARE(list.totalCount(), 4);
    }

    void playlistSearchFilter()
    {
        PlaylistModel list;
        list.addPaths({"D:/m/Alpha.mp3", "D:/m/beta.mp3", "D:/m/Alphabet.flac"});
        list.setCurrentIndex(2);
        list.setFilter("alpha");
        QCOMPARE(list.count(), 2);
        QCOMPARE(list.totalCount(), 3);
        QCOMPARE(list.currentRow(), 1); // Alphabet 是过滤后第 2 行
        QCOMPARE(list.sourceIndexAtRow(0), 0);
        list.setFilter("");
        QCOMPARE(list.count(), 3);
        QCOMPARE(list.currentRow(), 2);
    }

    void playlistRemoveAndCurrent()
    {
        PlaylistModel list;
        list.addPaths({"D:/m/a.mp3", "D:/m/b.mp3", "D:/m/c.mp3", "D:/m/d.mp3"});
        list.setCurrentIndex(2); // c
        list.removeRowsAt({0});  // 删 a，current 跟随 c 移到 1
        QCOMPARE(list.totalCount(), 3);
        QCOMPARE(list.currentIndex(), 1);
        QCOMPARE(list.trackAt(list.currentIndex()).title, QString("c"));
        list.removeRowsAt({1});  // 删当前曲
        QCOMPARE(list.currentIndex(), -1);
        list.removeRowsAt({0, 1}); // 多选删除剩余
        QCOMPARE(list.totalCount(), 0);
    }

    void playlistMoveRow()
    {
        PlaylistModel list;
        list.addPaths({"D:/m/a.mp3", "D:/m/b.mp3", "D:/m/c.mp3", "D:/m/d.mp3"});
        list.setCurrentIndex(0); // a
        list.moveRow(0, 2);      // a 移到第 3 位
        QCOMPARE(list.trackAt(0).title, QString("b"));
        QCOMPARE(list.trackAt(1).title, QString("c"));
        QCOMPARE(list.trackAt(2).title, QString("a"));
        QCOMPARE(list.currentIndex(), 2); // current 跟随
        list.moveRow(3, 1);               // d 移到第 2 位
        QCOMPARE(list.trackAt(1).title, QString("d"));
        QCOMPARE(list.currentIndex(), 3);
    }

    void playlistPersistenceRoundtrip()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("playlist.json");
        {
            PlaylistModel list;
            list.setStoragePath(path);
            list.addPaths({"D:/m/a.mp3", "D:/m/b.flac"});
            list.setCurrentIndex(1);
            QVERIFY(list.save());
        }
        PlaylistModel restored;
        restored.setStoragePath(path);
        QVERIFY(restored.load());
        QCOMPARE(restored.totalCount(), 2);
        QCOMPARE(restored.trackAt(1).path, QString("D:/m/b.flac"));
        QCOMPARE(restored.currentIndex(), 1);
    }

    void repeatModeNextIndex()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        AppController app;
        app.setStatePath(dir.filePath("state.json"));
        app.playlist()->setStoragePath(dir.filePath("playlist.json"));
        app.playlist()->addPaths({"D:/m/a.mp3", "D:/m/b.mp3", "D:/m/c.mp3"});
        app.playlist()->setCurrentIndex(2);

        app.setRepeatMode(AppController::RepeatMode::ListLoop);
        QCOMPARE(app.nextIndex(false), 0); // 列表循环回绕
        QCOMPARE(app.previousIndex(), 1);

        app.setRepeatMode(AppController::RepeatMode::RepeatOne);
        QCOMPARE(app.nextIndex(false), 2); // 自动结束重播本曲
        QCOMPARE(app.nextIndex(true), 0);  // 手动下一首仍切歌

        app.setRepeatMode(AppController::RepeatMode::Shuffle);
        for (int i = 0; i < 20; ++i) {
            const int idx = app.nextIndex(false);
            QVERIFY(idx >= 0 && idx < 3 && idx != 2); // 随机不等于当前
        }
    }

    void visualDbMapping()
    {
        QCOMPARE(visual::levelToDb(1.0), 0.0);
        QVERIFY(std::abs(visual::levelToDb(0.1) - (-20.0)) < 0.001);
        QCOMPARE(visual::levelToDb(0.0), -60.0);
        QCOMPARE(visual::dbToNormalized(0.0), 1.0);
        QCOMPARE(visual::dbToNormalized(-40.0), 0.0);
        QCOMPARE(visual::dbToNormalized(-20.0), 0.5);
        QCOMPARE(visual::levelToNormalized(0.0), 0.0);
    }

    void visualSpectrumBands()
    {
        // 512 bin / 44.1kHz：bin 23 约 990Hz 满幅，其余静音
        std::vector<float> fft(512, 0.0f);
        fft[23] = 1.0f;
        const auto bands = visual::spectrumBands(fft, 44100.0, 32);
        QCOMPARE(int(bands.size()), 32);
        int peakBand = 0;
        for (int i = 1; i < 32; ++i)
            if (bands[i] > bands[peakBand]) peakBand = i;
        QVERIFY(bands[peakBand] > 0.99);
        QCOMPARE(bands[0], 0.0);
        QCOMPARE(bands[31], 0.0);
        // 空输入不崩溃
        QCOMPARE(int(visual::spectrumBands({}, 44100.0, 32).size()), 32);
    }

    void visualWaveformPeaks()
    {
        // 立体声 4 帧 -> 2 桶
        const std::vector<float> samples = {0.5f, -0.25f, -1.0f, 0.1f,
                                            0.2f, 0.8f, 0.0f, -0.4f};
        const auto peaks = visual::waveformPeaks(samples, 2, 2);
        QCOMPARE(int(peaks.size()), 4);
        // float 采样转 double 后 0.2f != 0.2，须容差比较（曾致 CI 静默失败）
        QVERIFY(std::abs(peaks[0] - 1.0) < 1e-6);  // L 桶0
        QVERIFY(std::abs(peaks[1] - 0.25) < 1e-6); // R 桶0
        QVERIFY(std::abs(peaks[2] - 0.2) < 1e-6);
        QVERIFY(std::abs(peaks[3] - 0.8) < 1e-6);
        // 单声道 L=R，空输入全零
        const auto mono = visual::waveformPeaks({0.3f, -0.6f}, 1, 1);
        QCOMPARE(mono[0], mono[1]);
        QCOMPARE(int(visual::waveformPeaks({}, 2, 4).size()), 8);
    }

    void visualPeakHoldAndNeedle()
    {
        visual::PeakHold hold;
        hold.update(0.8, 2, 0.1);
        QCOMPARE(hold.peak, 0.8);
        hold.update(0.2, 2, 0.1); // 保持期
        hold.update(0.2, 2, 0.1);
        QCOMPARE(hold.peak, 0.8);
        hold.update(0.2, 2, 0.1); // 开始回落
        QVERIFY(hold.peak < 0.8 && hold.peak > 0.2);
        for (int i = 0; i < 100; ++i) hold.update(0.2, 2, 0.1);
        QCOMPARE(hold.peak, 0.2); // 回落不低于当前值

        visual::Needle needle;
        for (int i = 0; i < 300; ++i) needle.step(0.7, 1.0 / 60.0);
        QVERIFY(std::abs(needle.angle - 0.7) < 0.01); // 阻尼收敛
    }

    void lyricsParseAndScroll()
    {
        LyricsModel lyrics;
        const QString lrc = QStringLiteral(
            "[ti:渡口]\n[ar:蔡琴]\n[al:机遇]\n[offset:+500]\n"
            "[00:01.00]第一行\n"
            "[00:05.50][00:20.00]副歌重复\n"
            "[00:10:25]冒号毫秒\n"
            "[00:30]最后一行\n"
            "没有时间标签的行\n");
        QVERIFY(lyrics.loadFromText(lrc, QStringLiteral("本地歌词 · .lrc")));
        QCOMPARE(lyrics.title(), QStringLiteral("渡口"));
        QCOMPARE(lyrics.artist(), QStringLiteral("蔡琴"));
        QCOMPARE(lyrics.album(), QStringLiteral("机遇"));
        QCOMPARE(lyrics.lineCount(), 5); // 多标签展开，排序后 0.5/5/9.75/19.5/29.5
        QVERIFY(std::abs(lyrics.lines().at(0).time - 0.5) < 1e-9); // offset 提前
        QCOMPARE(lyrics.indexAt(0.0), -1);
        QCOMPARE(lyrics.indexAt(0.5), 0);
        QCOMPARE(lyrics.indexAt(9.0), 1);
        QCOMPARE(lyrics.indexAt(100.0), 4);
        lyrics.setPosition(10.0);
        QCOMPARE(lyrics.currentIndex(), 2);
        QCOMPARE(lyrics.data(lyrics.index(2), LyricsModel::CurrentRole).toBool(), true);
        // 空文本/无时间标签 -> 无歌词
        QVERIFY(!lyrics.loadFromText(QStringLiteral("[ti:只有标题]\n")));
        QVERIFY(!lyrics.hasLyrics());
        QCOMPARE(lyrics.currentIndex(), -1);
    }

    void lyricsLoadForTrack()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile song(dir.filePath("song.flac"));
        QVERIFY(song.open(QIODevice::WriteOnly));
        song.write("x");
        song.close();
        QFile lrc(dir.filePath("song.lrc"));
        QVERIFY(lrc.open(QIODevice::WriteOnly));
        lrc.write("[00:02.00]同名歌词\n");
        lrc.close();

        LyricsModel lyrics;
        QVERIFY(lyrics.loadForTrack(dir.filePath("song.flac")));
        QCOMPARE(lyrics.lineCount(), 1);
        QVERIFY(!lyrics.loadForTrack(dir.filePath("other.flac")));
        QVERIFY(!lyrics.hasLyrics());
    }

    void statePersistenceRoundtrip()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        {
            AppController app;
            app.setStatePath(dir.filePath("state.json"));
            app.playlist()->setStoragePath(dir.filePath("playlist.json"));
            app.playlist()->addPaths({"D:/m/a.mp3", "D:/m/b.mp3"});
            app.playlist()->setCurrentIndex(1);
            app.setRepeatMode(AppController::RepeatMode::Shuffle);
            app.player()->setVolume(0.33);
            app.setLyricsFontSize(30);
            app.setLyricsColor(QStringLiteral("#D4A84B"));
            app.setLyricsOffsetMs(-500);
            app.setOnlineLyricsEnabled(false);
            app.saveState();
        }
        AppController restored;
        restored.setStatePath(dir.filePath("state.json"));
        restored.playlist()->setStoragePath(dir.filePath("playlist.json"));
        restored.restoreState();
        QCOMPARE(restored.playlist()->totalCount(), 2);
        QCOMPARE(restored.playlist()->currentIndex(), 1);
        QCOMPARE(restored.repeatMode(), AppController::RepeatMode::Shuffle);
        QCOMPARE(restored.player()->volume(), 0.33);
        QCOMPARE(restored.lyricsFontSize(), 30);
        QCOMPARE(restored.lyricsColor(), QStringLiteral("#D4A84B"));
        QCOMPARE(restored.lyricsOffsetMs(), -500);
        QVERIFY(!restored.onlineLyricsEnabled());
    }
    void eqPresetsAndClamp()
    {
        // 9 段频点 62Hz-16kHz（旧 JS 版 10 段去 31Hz）
        QCOMPARE(eq::kBandCount, 9);
        QCOMPARE(eq::bandFreqs().front(), 62.0);
        QCOMPARE(eq::bandFreqs().back(), 16000.0);
        // 9 档预设，增益都在 ±12 内
        QCOMPARE(int(eq::presets().size()), 9);
        for (const auto &p : eq::presets())
            for (double g : p.gains)
                QVERIFY(g >= -12.0 && g <= 12.0);
        // VOCAL 人声：中频抬升、低频压低（旧版映射）
        const auto &vocal = eq::presets()[eq::vocalPresetIndex()];
        QVERIFY(vocal.gains[0] < 0);
        QVERIFY(vocal.gains[2] > 0 && vocal.gains[3] > 0); // 250/500Hz 人声抬升
        // 增益钳制
        QCOMPARE(eq::clampGain(99.0), 12.0);
        QCOMPARE(eq::clampGain(-99.0), -12.0);
        QCOMPARE(eq::clampGain(3.5), 3.5);
        QCOMPARE(eq::presetIndexByName("VOCAL"), eq::vocalPresetIndex());
        QCOMPARE(eq::presetIndexByName("不存在"), 0);
    }

    void eqEngineState()
    {
        // 无音频设备/无流时 EQ 状态机也要安全（CI）
        PlayerEngine engine;
        QVERIFY(!engine.eqEnabled());
        engine.setEqPreset(eq::vocalPresetIndex());
        QVERIFY(engine.eqEnabled());
        QCOMPARE(engine.eqPreset(), eq::vocalPresetIndex());
        QCOMPARE(engine.eqGain(2), 3.0); // VOCAL 250Hz = +3
        engine.toggleVocal(); // 再按 VOCAL 关闭
        QVERIFY(!engine.eqEnabled());
        engine.setEqGain(0, 99.0); // 钳制 + 落自定义档 + 自动启用
        QCOMPARE(engine.eqGain(0), 12.0);
        QCOMPARE(engine.eqPreset(), eq::customPresetIndex());
        QVERIFY(engine.eqEnabled());
        engine.setEqGain(99, 5.0); // 越界段忽略不崩
        engine.setEqState(false, 0, {});
        QVERIFY(!engine.eqEnabled());
        QCOMPARE(engine.eqGain(0), 0.0);
    }

    void eqMigrateOldFiveBand()
    {
        // 旧 5 段（60/250/1k/4k/14k）迁移：端点取端点值，频点重合处原样
        const double old5[5] = {-2, 4, 6, 2, -4};
        const auto gains = eq::migrateGains(old5, 5);
        QVERIFY(std::abs(gains[0] + 2.0) < 0.2); // 62Hz 紧邻 60Hz 端点
        QCOMPARE(gains[2], 4.0);             // 250Hz 重合
        QCOMPARE(gains[4], 6.0);             // 1kHz 重合
        QCOMPARE(gains[6], 2.0);             // 4kHz 重合
        QCOMPARE(gains[8], -4.0);            // 16kHz 超 14kHz 取端点
        QVERIFY(gains[1] > -2.0 && gains[1] < 4.0);  // 125Hz 插值在两端之间
        QVERIFY(gains[7] > -4.0 && gains[7] < 2.0);  // 8kHz 插值
        // 9 段原样 + 钳制；空输入全 0
        const double nine[9] = {1, 2, 3, 4, 5, 6, 7, 8, 99};
        QCOMPARE(eq::migrateGains(nine, 9)[8], 12.0);
        QCOMPARE(eq::migrateGains(nullptr, 0)[0], 0.0);
    }
    void onlineLyricsParse()
    {
        using namespace onlinelyrics;
        // 网易云搜索：歌名/歌手匹配优先于名次
        const QByteArray netSearch = R"({"result":{"songs":[
            {"id":111,"name":"渡口","artists":[{"name":"别人"}]},
            {"id":222,"name":"渡口","artists":[{"name":"蔡琴"}]}]}})";
        QCOMPARE(parseNeteaseSearch(netSearch,
                                     QStringLiteral("渡口"),
                                     QStringLiteral("蔡琴")),
                 QStringLiteral("222"));
        QVERIFY(parseNeteaseSearch("{}", QStringLiteral("x"), QString()).isEmpty());
        const QByteArray netLyric =
            R"({"lrc":{"lyric":"[00:01.00]让我与你握别\n\n\n[00:05.00]再轻轻抽出我的手"}})";
        QVERIFY(parseNeteaseLyric(netLyric).contains(QStringLiteral("握别")));
        QVERIFY(parseNeteaseLyric(R"({"lrc":{"lyric":""}})").isEmpty());
        // QQ 搜索 + callback 包裹歌词
        const QByteArray qqSearch = R"({"data":{"song":{"list":[
            {"songmid":"midA","songname":"渡口","singer":[{"name":"蔡琴"}]}]}}})";
        QCOMPARE(parseQqSearch(qqSearch, QStringLiteral("渡口"),
                               QStringLiteral("蔡琴")),
                 QStringLiteral("midA"));
        const QByteArray qqLyric =
            "callback({\"lyric\":\"[00:01.00]让我与你握别\\n[00:05.00]再轻轻抽出我的手\"});";
        QVERIFY(parseQqLyric(qqLyric).contains(QStringLiteral("握别")));
        // 缓存 key 与来源标签
        QCOMPARE(cacheKey(QStringLiteral("蔡琴"), QStringLiteral("渡/口")),
                 QStringLiteral("蔡琴___渡_口"));
        QCOMPARE(sourceLabel(QStringLiteral("qq"), true),
                 QStringLiteral("QQ音乐歌词 · 缓存"));
    }
    void onlineLyricsCacheHit()
    {
        // 缓存命中同步返回，不发网络请求（CI 无网也能测）
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile f(dir.filePath(QStringLiteral("蔡琴___渡口.lrc")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[by:jt-online:qq]\n[00:01.00]让我与你握别\n"
                "[00:05.00]再轻轻抽出我的手\n");
        f.close();
        OnlineLyrics online;
        online.setCacheDir(dir.path());
        QSignalSpy spy(&online, &OnlineLyrics::lyricsReady);
        online.fetch(QStringLiteral("渡口"), QStringLiteral("蔡琴"));
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(1).toString(),
                 QStringLiteral("QQ音乐歌词 · 缓存"));
        QVERIFY(spy.at(0).at(0).toString().contains(QStringLiteral("握别")));
    }
};

// 自定义 main：QCoreApplication 避免 QGuiApplication 在无显示 CI 上
// 因平台插件缺失启动失败；默认加 -o -,txt 保证失败输出不被吞。
int main(int argc, char *argv[])
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QCoreApplication app(argc, argv);
    TestPlayerEngine tc;
    QStringList args;
    for (int i = 0; i < argc; ++i)
        args << QString::fromLocal8Bit(argv[i]);
    if (argc < 2)
        args << "-o" << "-,txt";
    return QTest::qExec(&tc, args);
}
#include "test_player_engine.moc"
