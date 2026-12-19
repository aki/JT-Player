#include <QtTest>

#include "audio/PlayerEngine.h"

// 阶段0测试：不依赖音频设备（CI runner 可能无声卡），
// 只验格式判断、初始状态与音量钳制等纯逻辑。
class TestPlayerEngine : public QObject
{
    Q_OBJECT

private slots:
    void supportedFormats()
    {
        QVERIFY(PlayerEngine::isSupportedFile("song.mp3"));
        QVERIFY(PlayerEngine::isSupportedFile("D:/music/Track.FLAC"));
        QVERIFY(PlayerEngine::isSupportedFile("a.ogg"));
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
    }
};

QTEST_MAIN(TestPlayerEngine)
#include "test_player_engine.moc"
