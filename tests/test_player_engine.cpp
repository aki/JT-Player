#include <QtTest>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "audio/PlayerEngine.h"
#include "playlist/PlaylistModel.h"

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
        QVERIFY(!PlayerEngine::isSupportedFile("cover.jpg"));
        QVERIFY(!PlayerEngine::isSupportedFile("notes.txt"));
        QVERIFY(!PlayerEngine::isSupportedFile("noext"));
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
    }
};

QTEST_MAIN(TestPlayerEngine)
#include "test_player_engine.moc"
