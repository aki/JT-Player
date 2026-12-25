// W0 控制台测试：无框架，断言计数 + 退出码（0=全过）。
// 不依赖音频设备（CI 无声卡）：格式路由、引擎纯逻辑、列表、歌词、
// EQ、在线歌词解析/缓存、JSON 兼容、Theme 换肤、状态持久化。
// 手动播放验证：jt_tests.exe --play <音频文件>（播放约 5 秒打印状态）
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "app/AppController.h"
#include "audio/EqSettings.h"
#include "audio/FfmpegDecoder.h"
#include "audio/FormatRoute.h"
#include "audio/CommandQueue.h"
#include "audio/PlayerEngine.h"
#include "lyrics/LyricsModel.h"
#include "lyrics/OnlineLyrics.h"
#include "online/DownloadBatch.h"
#include "online/OnlineSearch.h"
#include "online/SourceEngine.h"
#include "online/Updater.h"
#include "platform/Json.h"
#include "platform/Text.h"
#include "playlist/PlaylistModel.h"
#include "ui/Theme.h"
#include "visual/VisualMath.h"

namespace {
int g_pass = 0;
int g_fail = 0;
void check(bool ok, const char *expr, int line)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("FAIL line %d: %s\n", line, expr);
    }
}
#define CHECK(x) check(bool(x), #x, __LINE__)
#define CHECK_NEAR(a, b, eps) check(std::abs((a) - (b)) < (eps), #a " ~= " #b, __LINE__)

std::wstring tempDir()
{
    namespace fs = std::filesystem;
    const auto base = fs::temp_directory_path()
        / ("jt-win32-test-" + std::to_string(
               std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(base);
    return base.wstring();
}
bool writeText(const std::wstring &path, const std::string &utf8)
{
    return text::writeFileBytes(path,
                                std::vector<uint8_t>(utf8.begin(), utf8.end()));
}

void testFormats()
{
    CHECK(PlayerEngine::isSupportedFile(L"song.mp3"));
    CHECK(PlayerEngine::isSupportedFile(L"D:/music/Track.FLAC"));
    CHECK(PlayerEngine::isSupportedFile(L"a.m4a"));
    CHECK(PlayerEngine::isSupportedFile(L"a.opus"));
    CHECK(PlayerEngine::isSupportedFile(L"a.dsf"));
    CHECK(PlayerEngine::isSupportedFile(L"movie.mkv"));
    CHECK(PlayerEngine::isSupportedFile(L"movie.MP4"));
    CHECK(PlayerEngine::isSupportedFile(L"movie.avi"));
    CHECK(!PlayerEngine::isSupportedFile(L"cover.jpg"));
    CHECK(!PlayerEngine::isSupportedFile(L"noext"));

    using formatroute::Route;
    CHECK(formatroute::routeForPath(L"a.mp3") == Route::BassFirst);
    CHECK(formatroute::routeForPath(L"a.FLAC") == Route::BassFirst);
    CHECK(formatroute::routeForPath(L"a.m4a") == Route::FfmpegOnly);
    CHECK(formatroute::routeForPath(L"a.wma") == Route::FfmpegOnly);
    CHECK(formatroute::routeForPath(L"a.mkv") == Route::FfmpegOnly);
    CHECK(formatroute::routeForPath(L"a.txt") == Route::Unsupported);
    CHECK(formatroute::isLosslessCodec(L"flac"));
    CHECK(formatroute::isLosslessCodec(L"pcm_s24le"));
    CHECK(!formatroute::isLosslessCodec(L"aac"));
    CHECK(formatroute::isLosslessExtension(L"dsf"));
    CHECK(!formatroute::isLosslessExtension(L"m4a"));

    std::map<std::wstring, std::wstring> tags = {
        {L"title", L" 渡口 "}, {L"album_artist", L"蔡琴"}, {L"album", L"机遇"}};
    CHECK(formatroute::pickTitle(tags) == L"渡口");
    CHECK(formatroute::pickArtist(tags) == L"蔡琴");
    CHECK(formatroute::pickAlbum(tags) == L"机遇");
    CHECK(formatroute::pickTitle({}).empty());
}

void testEngineBasics()
{
    PlayerEngine engine;
    CHECK(engine.state() == PlayerEngine::State::Stopped
          || engine.state() == PlayerEngine::State::Error); // 无声卡时 Error
    CHECK(!engine.playing());
    CHECK(engine.position() == 0.0);
    CHECK(engine.fileName().empty());
    engine.setVolume(2.0);
    CHECK(engine.volume() == 1.0);
    engine.setVolume(-1.0);
    CHECK(engine.volume() == 0.0);
    engine.setVolume(0.42);
    CHECK_NEAR(engine.volume(), 0.42, 1e-9);
    // 无文件控制安全
    engine.play();
    engine.pause();
    engine.stop();
    engine.seek(10.0);
    engine.flushCommands(2000); // 命令在播放线程执行完
    engine.tick();
    CHECK(!engine.playing());
    CHECK(engine.getLevels().size() == 2);
    CHECK(engine.getFft().size() == 512);
    CHECK(engine.getSpectrum(32).size() == 32);

    // EQ 状态机
    CHECK(!engine.eqEnabled());
    engine.setEqPreset(eq::vocalPresetIndex());
    CHECK(engine.eqEnabled());
    CHECK(engine.eqGain(2) == 3.0);
    engine.toggleVocal();
    CHECK(!engine.eqEnabled());
    engine.setEqGain(0, 99.0);
    CHECK(engine.eqGain(0) == 12.0);
    CHECK(engine.eqPreset() == eq::customPresetIndex());
    engine.setEqState(false, 0, {});
    CHECK(!engine.eqEnabled());
    engine.flushCommands(2000);

    // FFmpeg 缺文件安全
    TrackTags tags;
    CHECK(!ffmpeg::readTags(L"D:/no/such/file.m4a", tags, true));
    CHECK(ffmpeg::scanPeaks(L"D:/no/such/file.m4a", 16).empty());
    FfmpegDecoder decoder;
    std::wstring error;
    CHECK(!decoder.open(L"D:/no/such/file.m4a", error));
    CHECK(!error.empty());
}

void testPlaylist()
{
    // 纯平铺：无根行/分类行，count == 可见歌曲数
    PlaylistModel list;
    CHECK(list.count() == 0);
    CHECK(list.addPaths({L"D:/m/a.mp3", L"D:/m/b.flac", L"D:/m/cover.jpg"}) == 2);
    CHECK(list.totalCount() == 2);
    CHECK(list.count() == 2);
    CHECK(list.addPaths({L"D:/m/a.mp3"}) == 0); // 去重
    CHECK(list.trackAt(0).title == L"a");
    CHECK(list.firstTrackRow() == 0);
    CHECK(list.sourceIndexAtRow(1) == 1);

    list.updateTrackTags(L"D:/m/a.mp3", L"渡口", L"蔡琴", L"机遇", 227.0);
    CHECK(list.trackAt(0).title == L"渡口");
    CHECK(list.trackAt(0).duration == 227.0);

    PlaylistModel list2;
    list2.addPaths({L"D:/m/Alpha.mp3", L"D:/m/Beta.mp3", L"D:/m/Alphabet.mp3"});
    list2.setCurrentIndex(2);
    list2.setFilter(L"alpha");
    CHECK(list2.count() == 2);
    CHECK(list2.currentRow() == 1);
    CHECK(list2.sourceIndexAtRow(0) == 0);
    list2.setFilter(L"beta");
    CHECK(list2.currentRow() == -1); // 当前曲被过滤
    list2.setFilter(L"");
    CHECK(list2.count() == 3);
    CHECK(list2.currentRow() == 2);

    // 拖动排序：行号即歌曲序号，current 跟随
    PlaylistModel list3;
    list3.addPaths({L"D:/m/a.mp3", L"D:/m/b.mp3", L"D:/m/c.mp3"});
    list3.setCurrentIndex(0);
    list3.moveRow(0, 2);
    CHECK(list3.trackAt(0).title == L"b");
    CHECK(list3.trackAt(2).title == L"a");
    CHECK(list3.currentIndex() == 2);
    list3.removeSourceIndices({2});
    CHECK(list3.currentIndex() == -1);
    list3.clear();
    CHECK(list3.totalCount() == 0);
    CHECK(list3.count() == 0);

    // 文件夹递归 + 持久化往返（version 3，无 lists/category）
    const std::wstring dir = tempDir();
    writeText(dir + L"/x.mp3", "x");
    writeText(dir + L"/y.flac", "x");
    writeText(dir + L"/note.txt", "x");
    std::filesystem::create_directories(std::filesystem::path(dir) / L"sub");
    writeText(dir + L"/sub/z.ogg", "x");
    writeText(dir + L"/sub/w.m4a", "x");
    PlaylistModel list4;
    list4.setStoragePath(dir + L"/playlist.json");
    CHECK(list4.addFolderPath(dir) == 4);
    CHECK(list4.count() == 4);
    list4.setCurrentIndex(1);
    CHECK(list4.save());
    std::vector<uint8_t> saved;
    CHECK(text::readFileBytes(dir + L"/playlist.json", saved));
    const std::string savedText(saved.begin(), saved.end());
    CHECK(savedText.find("\"version\":3") != std::string::npos
          || savedText.find("\"version\": 3") != std::string::npos);
    CHECK(savedText.find("category") == std::string::npos);
    CHECK(savedText.find("\"lists\"") == std::string::npos);
    PlaylistModel restored;
    restored.setStoragePath(dir + L"/playlist.json");
    CHECK(restored.load());
    CHECK(restored.totalCount() == 4);
    CHECK(restored.currentIndex() == 1);

    // expandImportPaths：worker 展开文件夹/过滤非音频
    const auto expanded = PlaylistModel::expandImportPaths({dir});
    CHECK(expanded.size() == 4);

    // 同一文件只入一次：斜杠/反斜杠/大小写视为同一路径
    PlaylistModel list5;
    CHECK(list5.addPaths({L"D:/m/a.mp3"}) == 1);
    CHECK(list5.addPaths({L"D:\\m\\A.MP3", L"D:/m/./a.mp3"}) == 0);
    CHECK(list5.totalCount() == 1);

    // 旧 playlist.json 多层子列表拍平迁移：
    // lists 顺序 = 原显示顺序，tracks 交错乱序；
    // 拍平后 本地根组 -> 摇滚组 -> 经典组 -> 自建组 -> 未知组，
    // 在线丢弃，重复去重保留第一条，当前曲映射到保留项，无分类行
    const std::wstring oldDir = tempDir();
    writeText(oldDir + L"/playlist.json",
              "{\"lists\":[\"本地列表\",\"本地列表/摇滚\","
              "\"本地列表/摇滚/经典\",\"自建\",\"在线列表\"],"
              "\"collapsed\":[\"本地列表/摇滚\"],\"tracks\":["
              "{\"path\":\"D:/classic1.mp3\",\"title\":\"classic1\","
              "\"category\":\"本地列表/摇滚/经典\"},"
              "{\"path\":\"D:/root1.mp3\",\"title\":\"root1\","
              "\"category\":\"本地列表\"},"
              "{\"path\":\"D:/rock1.mp3\",\"title\":\"rock1\","
              "\"category\":\"本地列表/摇滚\"},"
              "{\"path\":\"online://tx/mid1\",\"title\":\"online1\","
              "\"category\":\"在线列表\",\"onlinePlatform\":\"tx\","
              "\"songmid\":\"mid1\"},"
              "{\"path\":\"D:/root2.mp3\",\"title\":\"root2\","
              "\"category\":\"\"},"
              "{\"path\":\"D:/mine1.mp3\",\"title\":\"mine1\","
              "\"category\":\"自建\"},"
              "{\"path\":\"D:\\\\ROOT1.mp3\",\"title\":\"dup\","
              "\"category\":\"本地列表/摇滚\"},"
              "{\"path\":\"D:/classic2.mp3\",\"title\":\"classic2\","
              "\"category\":\"本地列表/摇滚/经典\"},"
              "{\"path\":\"D:/unknown1.mp3\",\"title\":\"unknown1\","
              "\"category\":\"没登记的列表\"}],"
              "\"currentIndex\":6,\"version\":2}");
    PlaylistModel flat;
    flat.setStoragePath(oldDir + L"/playlist.json");
    CHECK(flat.load());
    CHECK(flat.totalCount() == 7); // 9 - 在线1 - 重复1
    CHECK(flat.count() == 7);      // 无分类行
    CHECK(flat.trackAt(0).title == L"root1");
    CHECK(flat.trackAt(1).title == L"root2");
    CHECK(flat.trackAt(2).title == L"rock1");
    CHECK(flat.trackAt(3).title == L"classic1");
    CHECK(flat.trackAt(4).title == L"classic2");
    CHECK(flat.trackAt(5).title == L"mine1");
    CHECK(flat.trackAt(6).title == L"unknown1");
    CHECK(flat.currentIndex() == 0); // 当前是重复项 -> 保留项 root1
    CHECK(flat.currentRow() == 0);
    // 迁移后保存再载入顺序不变
    CHECK(flat.save());
    PlaylistModel flat2;
    flat2.setStoragePath(oldDir + L"/playlist.json");
    CHECK(flat2.load());
    CHECK(flat2.totalCount() == 7);
    CHECK(flat2.trackAt(0).title == L"root1");
    CHECK(flat2.trackAt(6).title == L"unknown1");
    CHECK(flat2.currentIndex() == 0);

    // 当前曲为在线曲目：丢弃后 current 清空
    const std::wstring oldDir2 = tempDir();
    writeText(oldDir2 + L"/playlist.json",
              "{\"lists\":[\"本地列表\",\"在线列表\"],\"tracks\":["
              "{\"path\":\"D:/a.mp3\",\"title\":\"a\","
              "\"category\":\"本地列表\"},"
              "{\"path\":\"online://tx/mid123\",\"title\":\"晴天\","
              "\"category\":\"在线列表\",\"onlinePlatform\":\"tx\","
              "\"songmid\":\"mid123\"}],\"currentIndex\":1,"
              "\"version\":1}");
    PlaylistModel flat3;
    flat3.setStoragePath(oldDir2 + L"/playlist.json");
    CHECK(flat3.load());
    CHECK(flat3.totalCount() == 1);
    CHECK(flat3.count() == 1);
    CHECK(flat3.currentIndex() == -1);

    // 导入歌单 m3u：追加平铺，相对路径解析，同一文件仍只一条
    const std::wstring plDir = tempDir();
    writeText(plDir + L"/s1.mp3", "x");
    writeText(plDir + L"/s2.flac", "x");
    writeText(plDir + L"/我的歌单.m3u",
              "#EXTM3U\n#EXTINF:10,歌一\ns1.mp3\ns2.flac\n"
              "https://example.com/x.mp3\n");
    PlaylistModel imported;
    imported.addPaths({plDir + L"/s1.mp3"});
    CHECK(imported.addPaths({plDir + L"/我的歌单.m3u"}) == 1);
    CHECK(imported.totalCount() == 2);
    CHECK(imported.count() == 2);
}

void testDownloadBatchAndQueue()
{
    using online::DownloadBatch;
    DownloadBatch batch;
    CHECK(batch.enqueue("kw|1", false) == DownloadBatch::Enqueue::Added);
    CHECK(batch.enqueue("kw|1", false)
          == DownloadBatch::Enqueue::Duplicate); // 重复点击不重复入队
    CHECK(batch.enqueue("kw|2", true)
          == DownloadBatch::Enqueue::AlreadyDownloaded);
    for (int i = 3; i <= 8; ++i)
        CHECK(batch.enqueue("kw|" + std::to_string(i), false)
              == DownloadBatch::Enqueue::Added);
    // 并发上限 4
    int started = 0;
    for (int i = 1; i <= 8; ++i) {
        if (batch.tryStart("kw|" + std::to_string(i)))
            ++started;
    }
    CHECK(started == DownloadBatch::kMaxWorkers);
    CHECK(batch.stats().active == 4);
    CHECK(!batch.canStartMore());
    // 失败不中断：收尾一个失败后可再启动
    batch.finish("kw|1", false);
    CHECK(batch.stats().failed == 1);
    CHECK(batch.canStartMore());
    CHECK(batch.tryStart("kw|6"));
    batch.finish("kw|6", true);
    CHECK(batch.stats().done == 1);
    // 本会话已下载再入队跳过
    CHECK(batch.enqueue("kw|6", false)
          == DownloadBatch::Enqueue::AlreadyDownloaded);
    // worker 查到已有文件跳过
    batch.markSkippedDownloaded("kw|2");
    CHECK(batch.stats().skippedDownloaded >= 2);
    // 取消排队（退出）
    batch.cancelQueued();
    CHECK(batch.stats().queued == 0);

    // 新一批重置统计
    DownloadBatch batch2;
    batch2.enqueue("a|1", false);
    batch2.tryStart("a|1");
    batch2.finish("a|1", true);
    CHECK(batch2.stats().idle());
    CHECK(batch2.enqueue("a|2", false) == DownloadBatch::Enqueue::Added);
    CHECK(batch2.stats().total == 1);
    CHECK(batch2.stats().done == 0);
    // 上批成功曲目仍记得已下载
    batch2.tryStart("a|2");
    batch2.finish("a|2", true);
    CHECK(batch2.enqueue("a|1", false)
          == DownloadBatch::Enqueue::AlreadyDownloaded);

    // 下载失败标记：键匹配不串歌，重试/成功清除，换结果整表清除
    {
        online::FailedDownloadMarks marks;
        CHECK(!marks.failed("tx|abc"));
        marks.markFailed("tx|abc");
        marks.markFailed("kw|abc"); // 同 songmid 不同平台互不影响
        CHECK(marks.failed("tx|abc"));
        CHECK(marks.failed("kw|abc"));
        CHECK(!marks.failed("tx|abd"));
        CHECK(marks.size() == 2);
        marks.markFailed("tx|abc"); // 重复失败不重复记
        CHECK(marks.size() == 2);
        marks.clear("tx|abc"); // 重试开始/成功后恢复正常色
        CHECK(!marks.failed("tx|abc"));
        CHECK(marks.failed("kw|abc"));
        marks.clearAll(); // 加载新结果旧标记清除
        CHECK(marks.size() == 0);
        CHECK(!marks.failed("kw|abc"));
    }

    // 下载 UI 合并节流：高频事件只置脏，150ms 内不重复刷新，
    // 到点一次批量刷，整批结束 force 立即刷（汇总不丢）
    {
        online::DownloadUiCoalescer ui;
        CHECK(!ui.shouldFlush(1000));
        int flushes = 0;
        std::vector<std::wstring> pending;
        for (int i = 0; i < 50; ++i) { // 50 个完成/进度事件连发
            pending.push_back(L"song" + std::to_wstring(i) + L".flac");
            ui.markDirty();
            if (ui.shouldFlush(1000 + i)) { // 50ms 内连发
                ui.flushed(1000 + i);
                ++flushes;
                pending.clear(); // 批量入列表只发生在这一次
            }
        }
        CHECK(flushes == 1);          // 首刷后其余全部合并
        CHECK(pending.size() == 49);  // 攒着等下一次批量入
        CHECK(!ui.shouldFlush(1100)); // 未到 150ms 节奏不刷
        CHECK(ui.shouldFlush(1150));  // 到点批量刷
        ui.flushed(1150);
        CHECK(!ui.dirty());
        ui.markDirty();
        CHECK(ui.shouldFlush(1160, true)); // 整批结束 force 立即刷
    }

    // CommandQueue：FIFO、close 后排空、push 失败、超时不死锁
    CommandQueue<int> queue;
    CHECK(queue.push(1));
    CHECK(queue.push(2));
    CHECK(queue.push(3));
    CHECK(queue.popWait(std::chrono::milliseconds(0)).value_or(-1) == 1);
    queue.close();
    CHECK(!queue.push(4));
    CHECK(queue.popWait(std::chrono::milliseconds(0)).value_or(-1) == 2);
    CHECK(queue.popWait(std::chrono::milliseconds(0)).value_or(-1) == 3);
    CHECK(!queue.popWait(std::chrono::milliseconds(10)).has_value());
    CommandQueue<int> empty;
    CHECK(!empty.popWait(std::chrono::milliseconds(10)).has_value()); // 超时返回
    empty.close();
    CHECK(!empty.popWait(std::chrono::milliseconds(10)).has_value());
}

void testLyrics()
{
    LyricsModel lyrics;
    const std::wstring lrc =
        L"[ti:渡口]\n[ar:蔡琴]\n[al:机遇]\n[offset:+500]\n"
        L"[00:01.00]第一行\n"
        L"[00:05.50][00:20.00]副歌重复\n"
        L"[00:10:25]冒号毫秒\n"
        L"[00:30]最后一行\n"
        L"没有时间标签的行\n";
    CHECK(lyrics.loadFromText(lrc, L"本地歌词 · .lrc"));
    CHECK(lyrics.title() == L"渡口");
    CHECK(lyrics.lineCount() == 5);
    CHECK_NEAR(lyrics.lines().at(0).time, 0.5, 1e-9);
    CHECK(lyrics.indexAt(0.0) == -1);
    CHECK(lyrics.indexAt(9.0) == 1);
    lyrics.setPosition(10.0);
    CHECK(lyrics.currentIndex() == 2);
    CHECK(!lyrics.loadFromText(L"[ti:只有标题]\n"));
    CHECK(!lyrics.hasLyrics());

    const std::wstring dir = tempDir();
    writeText(dir + L"/song.flac", "x");
    writeText(dir + L"/song.lrc", "[00:02.00]同名歌词\n");
    CHECK(lyrics.loadForTrack(dir + L"/song.flac"));
    CHECK(lyrics.lineCount() == 1);
    CHECK(!lyrics.loadForTrack(dir + L"/other.flac"));
}

void testOnlineLyrics()
{
    using namespace onlinelyrics;
    const std::string netSearch =
        "{\"result\":{\"songs\":["
        "{\"id\":111,\"name\":\"渡口\",\"artists\":[{\"name\":\"别人\"}]},"
        "{\"id\":222,\"name\":\"渡口\",\"artists\":[{\"name\":\"蔡琴\"}]}]}}";
    CHECK(parseNeteaseSearch(netSearch, L"渡口", L"蔡琴") == L"222");
    CHECK(parseNeteaseSearch("{}", L"x", L"").empty());
    const std::string netLyric =
        "{\"lrc\":{\"lyric\":\"[00:01.00]让我与你握别\\n\\n\\n"
        "[00:05.00]再轻轻抽出我的手\"}}";
    CHECK(parseNeteaseLyric(netLyric).find(L"握别") != std::wstring::npos);
    const std::string qqSearch =
        "{\"data\":{\"song\":{\"list\":[{\"songmid\":\"midA\","
        "\"songname\":\"渡口\",\"singer\":[{\"name\":\"蔡琴\"}]}]}}}";
    CHECK(parseQqSearch(qqSearch, L"渡口", L"蔡琴") == L"midA");
    // 签名搜索响应形状: search.data.body.song.list
    const std::string qqSignedSearch =
        "{\"search\":{\"code\":0,\"data\":{\"body\":{\"song\":{\"list\":["
        "{\"mid\":\"midB\",\"name\":\"渡口\","
        "\"singer\":[{\"name\":\"蔡琴\"}]}]}},\"meta\":{\"sum\":1}}}}";
    CHECK(parseQqSearch(qqSignedSearch, L"渡口", L"蔡琴") == L"midB");
    const std::string qqLyric =
        "callback({\"lyric\":\"[00:01.00]让我与你握别\\n"
        "[00:05.00]再轻轻抽出我的手\"});";
    CHECK(parseQqLyric(qqLyric).find(L"握别") != std::wstring::npos);
    CHECK(cacheKey(L"蔡琴", L"渡/口") == L"蔡琴___渡_口");
    CHECK(sourceLabel(L"qq", true) == L"QQ音乐歌词 · 缓存");

    // 缓存命中（异步回调，等待完成）
    const std::wstring dir = tempDir();
    writeText(dir + L"/蔡琴___渡口.lrc",
              "[by:jt-online:qq]\n[00:01.00]让我与你握别\n"
              "[00:05.00]再轻轻抽出我的手\n");
    OnlineLyrics online;
    online.setCacheDir(dir);
    std::wstring gotLrc, gotLabel;
    bool done = false;
    OnlineLyrics::Events ev;
    ev.onReady = [&](const std::wstring &lrc, const std::wstring &label) {
        gotLrc = lrc;
        gotLabel = label;
        done = true;
    };
    ev.onFailed = [&] { done = true; };
    online.setEvents(ev);
    online.fetch(L"渡口", L"蔡琴");
    for (int i = 0; i < 100 && !done; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(done);
    CHECK(gotLabel == L"QQ音乐歌词 · 缓存");
    CHECK(gotLrc.find(L"握别") != std::wstring::npos);
}

void testEqAndVisual()
{
    CHECK(eq::kBandCount == 9);
    CHECK(eq::bandFreqs().front() == 62.0);
    CHECK(eq::presets().size() == 9);
    CHECK(eq::clampGain(99.0) == 12.0);
    const double old5[5] = {-2, 4, 6, 2, -4};
    const auto gains = eq::migrateGains(old5, 5);
    CHECK(gains[2] == 4.0);
    CHECK(gains[8] == -4.0);

    CHECK(visual::levelToDb(1.0) == 0.0);
    CHECK_NEAR(visual::levelToDb(0.1), -20.0, 0.001);
    std::vector<float> fft(512, 0.0f);
    fft[23] = 1.0f;
    const auto bands = visual::spectrumBands(fft, 44100.0, 32);
    CHECK(bands.size() == 32);
    const std::vector<float> samples = {0.5f, -0.25f, -1.0f, 0.1f,
                                        0.2f, 0.8f, 0.0f, -0.4f};
    const auto peaks = visual::waveformPeaks(samples, 2, 2);
    CHECK(peaks.size() == 4);
    CHECK_NEAR(peaks[2], 0.2, 1e-6); // float 容差（曾致 CI 静默失败）
    visual::PeakHold hold;
    hold.update(0.8, 2, 0.1);
    CHECK(hold.peak == 0.8);
    visual::Needle needle;
    for (int i = 0; i < 300; ++i)
        needle.step(0.7, 1.0 / 60.0);
    CHECK_NEAR(needle.angle, 0.7, 0.01);
    // 功率表刻度映射：端点、刻度点（原图实测占比归一）、单调
    CHECK_NEAR(visual::powerMeterDbToNormalized(-60.0), 0.0, 1e-9);
    CHECK_NEAR(visual::powerMeterDbToNormalized(-40.0), 0.142, 1e-9);
    CHECK_NEAR(visual::powerMeterDbToNormalized(-30.0), 0.329, 1e-9);
    CHECK_NEAR(visual::powerMeterDbToNormalized(-20.0), 0.498, 1e-9);
    CHECK_NEAR(visual::powerMeterDbToNormalized(-10.0), 0.656, 1e-9);
    CHECK_NEAR(visual::powerMeterDbToNormalized(-5.0), 0.756, 1e-9);
    CHECK_NEAR(visual::powerMeterDbToNormalized(0.0), 0.885, 1e-9);
    CHECK_NEAR(visual::powerMeterDbToNormalized(3.0), 1.0, 1e-9);
    CHECK(visual::powerMeterDbToNormalized(-20.0) <
          visual::powerMeterDbToNormalized(-10.0));
}

void testJsonAndTheme()
{
    // JSON 往返 + Qt 格式兼容（字母序、整数无小数）
    const auto v = json::parse("{\"b\":1,\"a\":\"渡口\",\"arr\":[1,2.5,true,null]}");
    CHECK(v.has_value());
    CHECK(v->find(L"a")->asString() == L"渡口");
    CHECK(v->find(L"arr")->asArray().size() == 4);
    CHECK(!json::parse("{bad").has_value());
    const std::string out = json::stringify(*v);
    CHECK(out.find("\"b\": 1") != std::string::npos);

    // Theme 默认值与皮肤覆盖
    theme::Theme t = theme::defaultTheme();
    CHECK(t.colors.accent == (theme::Color{0xD4, 0x2B, 0x3A, 255}));
    CHECK(theme::applyJson(t, "{\"name\":\"pink\",\"colors\":{\"accent\":\"#FF88AA\","
                              "\"bg\":\"bad\"},\"metrics\":{\"cornerRadius\":10,"
                              "\"rowHeight\":999},\"images\":{\"background\":\"bg.png\"}}"));
    CHECK(t.name == L"pink");
    CHECK(t.colors.accent == (theme::Color{0xFF, 0x88, 0xAA, 255}));
    CHECK(t.colors.bg == (theme::Color{0x09, 0x0A, 0x0C, 255})); // 坏值回退
    CHECK(t.metrics.cornerRadius == 10.0);
    CHECK(t.metrics.rowHeight == 42.0); // 越界回退
    CHECK(t.images.background == L"bg.png");
    // 导出再导入往返
    theme::Theme t2 = theme::defaultTheme();
    CHECK(theme::applyJson(t2, theme::toJson(t)));
    CHECK(t2.colors.accent == t.colors.accent);
    CHECK(!theme::applyJson(t2, "not json"));
    // 颜色解析
    theme::Color c;
    CHECK(theme::parseColor(L"#80FF0000", c) && c.a == 0x80 && c.r == 0xFF);
    CHECK(!theme::parseColor(L"#12345", c));
}

void testAppController()
{
    const std::wstring dir = tempDir();
    {
        AppController app;
        app.setStatePath(dir + L"/state.json");
        app.playlist()->setStoragePath(dir + L"/playlist.json");
        app.playlist()->addPaths({L"D:/m/a.mp3", L"D:/m/b.mp3", L"D:/m/c.mp3"});
        app.playlist()->setCurrentIndex(2);
        CHECK(app.nextIndex(false) == 0); // 列表循环回绕
        CHECK(app.previousIndex() == 1);
        app.setRepeatMode(AppController::RepeatMode::RepeatOne);
        CHECK(app.nextIndex(false) == 2);
        CHECK(app.nextIndex(true) == 0);
        app.setRepeatMode(AppController::RepeatMode::Shuffle);
        for (int i = 0; i < 20; ++i) {
            const int idx = app.nextIndex(false);
            CHECK(idx >= 0 && idx < 3 && idx != 2);
        }
        // 随机上一首按播放历史回退，不是列表上一个：
        // 依次播 0 -> 2 -> 1，上一首应回 2，再按回 0
        app.playlist()->setCurrentIndex(1);
        app.playAtIndex(0);
        app.playAtIndex(2);
        app.playAtIndex(1);
        CHECK(app.previousIndex() == 2);
        app.playPrevious();
        CHECK(app.playlist()->currentIndex() == 2);
        CHECK(app.previousIndex() == 0);
        app.playPrevious();
        CHECK(app.playlist()->currentIndex() == 0);
        app.playlist()->setCurrentIndex(1);
        app.player()->setVolume(0.33);
        app.setLyricsFontSize(60); // 字号上限 60px
        app.setLyricsColor(L"#D4A84B");
        app.setLyricsOffsetMs(-500);
        app.setOnlineLyricsEnabled(false);
        app.setAutoPlayOnOpen(true);
        app.setLyricsCoverBg(false);
        app.setLyricsBgDir(L"D:/bg-images");
        app.setUiMode(L"cat");
        app.setUiMode(L"bogus"); // 非法值忽略
        CHECK(app.uiMode() == L"cat");
        app.saveState();
    }
    AppController restored;
    restored.setStatePath(dir + L"/state.json");
    restored.playlist()->setStoragePath(dir + L"/playlist.json");
    restored.restoreState();
    CHECK(restored.playlist()->totalCount() == 3);
    CHECK(restored.playlist()->currentIndex() == 1);
    CHECK(restored.repeatMode() == AppController::RepeatMode::Shuffle);
    CHECK_NEAR(restored.player()->volume(), 0.33, 1e-9);
    CHECK(restored.lyricsFontSize() == 60);
    CHECK(restored.lyricsColor() == L"#D4A84B");
    CHECK(restored.lyricsOffsetMs() == -500);
    CHECK(!restored.onlineLyricsEnabled());
    CHECK(restored.autoPlayOnOpen()); // 打开播放落盘恢复
    CHECK(!restored.lyricsCoverBg()); // 背景封面开关落盘恢复
    CHECK(restored.lyricsBgDir() == L"D:/bg-images");
    CHECK(restored.uiMode() == L"cat"); // 界面模式落盘恢复
}

void testSourceEngine()
{
    const std::wstring dir = tempDir();
    // 自写测试音源（非第三方脚本）：校验 lx 兼容层与取链回退顺序
    const std::wstring badPath = dir + L"/bad.js";
    writeText(badPath,
              "/*\n * @name 测试坏源\n * @version 0.1\n */\n"
              "lx.on('request', async () => { throw new Error('nope'); });\n"
              "lx.send('inited', { sources: { kw: { type: 'music' } } });\n");
    const std::wstring goodPath = dir + L"/good.js";
    writeText(goodPath,
              "/*\n * @name 测试音源\n * @version 1.2\n * @author jt\n */\n"
              "const { utils } = lx;\n"
              "lx.on('request', ({ action, source, info }) => {\n"
              "  if (action !== 'musicUrl') return Promise.reject(new Error('bad action'));\n"
              "  const digest = utils.crypto.md5('abc');\n"
              "  const b64 = utils.buffer.bufToString(\n"
              "    utils.buffer.from('hello', 'utf-8'), 'base64');\n"
              "  return new Promise((resolve, reject) => {\n"
              "    utils.zlib.inflate(\n"
              "      utils.buffer.from('eJzLSM3JyVfIKlEoyEmsTC1SyEDlAwC4rwuf', 'base64'),\n"
              "      (err, buf) => {\n"
              "        if (err) return reject(err);\n"
              "        const text = utils.buffer.bufToString(buf, 'utf-8');\n"
              "        resolve('https://example.com/' + source + '/' + info.type +\n"
              "          '/' + info.musicInfo.songmid + '?md5=' + digest +\n"
              "          '&b64=' + b64 + '&z=' + encodeURIComponent(text));\n"
              "      });\n"
              "  });\n"
              "});\n"
              "lx.send('inited', { sources: { kw: { type: 'music' },\n"
              "                                wy: { type: 'music' } } });\n");

    online::SourceEngine engine;
    // 无音源时给出导入提示
    auto none = engine.resolveMusicUrlSync("kw", "320k", "{}");
    CHECK(!none.ok);
    CHECK(none.error.find(L"导入") != std::wstring::npos);

    std::wstring error;
    CHECK(engine.importSource(badPath, &error));
    CHECK(engine.importSource(goodPath, &error));
    CHECK(engine.sources().size() == 2);
    // 重复导入同路径：替换原条目不新增，也不能死锁卡住
    CHECK(engine.importSource(goodPath, &error));
    CHECK(engine.sources().size() == 2);
    CHECK(engine.sources()[1].name == L"测试音源");
    CHECK(engine.sources()[1].version == L"1.2");
    CHECK(engine.sources()[1].platforms.size() == 2);

    // 坏源在前：失败后自动换下一个
    auto result = engine.resolveMusicUrlSync(
        "kw", "flac", "{\"songmid\":\"abc123\"}");
    CHECK(result.ok);
    CHECK(result.url.find(L"https://example.com/kw/flac/abc123") == 0);
    CHECK(result.url.find(L"md5=900150983cd24fb0d6963f7d28e17f72") !=
          std::wstring::npos);
    CHECK(result.url.find(L"b64=aGVsbG8=") != std::wstring::npos);
    CHECK(result.url.find(L"hello%20jt%20player") != std::wstring::npos);
    CHECK(result.sourceName == L"测试音源");

    // 禁用好源后只剩坏源 -> 失败；上移/删除管理接口
    engine.setEnabled(1, false);
    CHECK(!engine.resolveMusicUrlSync("kw", "320k", "{}").ok);
    engine.setEnabled(1, true);
    engine.moveSource(1, -1);
    CHECK(engine.sources()[0].name == L"测试音源");
    engine.removeSource(1);
    CHECK(engine.sources().size() == 1);

    // 无效脚本导入被拒
    const std::wstring junkPath = dir + L"/junk.js";
    writeText(junkPath, "this is not a source script");
    CHECK(!engine.importSource(junkPath, &error));
    CHECK(!error.empty());

    // 一键更新：@updateUrl 解析 + 校验后替换/失败保留旧版/相同不换
    {
        const std::string v2 =
            "/*\n * @name 测试音源\n * @version 2.0\n"
            " * @updateUrl https://example.com/good.js\n */\n"
            "lx.on('request', async () => 'https://example.com/v2');\n"
            "lx.send('inited', { sources: { kw: { type: 'music' } } });\n";
        auto header = online::parseScriptHeader(goodPath, v2);
        CHECK(header.updateUrl == L"https://example.com/good.js");
        // 一键更新链接：URL 导入的用本地保存的导入链接优先，
        // 文件导入的才用脚本 @updateUrl
        {
            online::SourceInfo info;
            info.url = L"https://example.com/imported.js";
            info.updateUrl = L"https://example.com/good.js";
            CHECK(online::sourceUpdateUrl(info) ==
                  L"https://example.com/imported.js");
            info.url.clear();
            CHECK(online::sourceUpdateUrl(info) ==
                  L"https://example.com/good.js");
            info.updateUrl = L"ftp://example.com/good.js";
            CHECK(online::sourceUpdateUrl(info).empty());
        }
        bool unchanged = false;
        CHECK(engine.updateSource(
            goodPath, std::vector<uint8_t>(v2.begin(), v2.end()), &error,
            &unchanged));
        CHECK(!unchanged);
        CHECK(engine.sources()[0].version == L"2.0");
        CHECK(engine.sources()[0].updateUrl ==
              L"https://example.com/good.js");
        // 内容相同：已是最新
        CHECK(engine.updateSource(
            goodPath, std::vector<uint8_t>(v2.begin(), v2.end()), &error,
            &unchanged));
        CHECK(unchanged);
        // 坏新版：校验失败，旧版保留
        const std::string junk = "not a source";
        CHECK(!engine.updateSource(
            goodPath, std::vector<uint8_t>(junk.begin(), junk.end()),
            &error, &unchanged));
        CHECK(engine.sources()[0].version == L"2.0");
        std::vector<uint8_t> onDisk;
        CHECK(text::readFileBytes(goodPath, onDisk));
        CHECK(std::string(onDisk.begin(), onDisk.end()) == v2);
    }
}


int playFile(const std::wstring &path)
{
    AppController app;
    app.setOnlineLyricsEnabled(false);
    app.player()->openPath(path, true); // 播放线程异步打开
    app.player()->flushCommands(10000);
    if (app.player()->state() == PlayerEngine::State::Error) {
        std::printf("open failed: %s\n",
                    text::wideToUtf8(app.player()->errorString()).c_str());
        return 1;
    }
    std::printf("playing: %s / %s  %.1fs  %dHz %dkbps\n",
                text::wideToUtf8(app.player()->title()).c_str(),
                text::wideToUtf8(app.player()->artist()).c_str(),
                app.player()->duration(), app.player()->sampleRate(),
                app.player()->bitrateKbps());
    for (int i = 0; i < 50; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        app.tick();
        if (i % 10 == 0)
            std::printf("  pos %.1f  level %.2f/%.2f\n",
                        app.player()->positionNow(),
                        app.player()->getLevels()[0],
                        app.player()->getLevels()[1]);
    }
    app.player()->stop();
    app.player()->flushCommands(2000);
    std::printf("ok\n");
    return 0;
}


void testOnlineSearch()
{
    // 酷我解析（字段形态同真实接口）
    const std::string kw =
        "{\"TOTAL\":\"2\",\"abslist\":[{"
        "\"SONGNAME\":\"晴天\",\"ARTIST\":\"周杰伦\",\"ALBUM\":\"叶惠美\","
        "\"ALBUMID\":\"1293\",\"MUSICRID\":\"MUSIC_228908\","
        "\"DURATION\":\"269\",\"web_albumpic_short\":\"120/a/b.jpg\","
        "\"N_MINFO\":\"level:ff,bitrate:2000,format:flac,size:30Mb;"
        "level:p,bitrate:320,format:mp3,size:10Mb;"
        "level:h,bitrate:128,format:mp3,size:4Mb\"}]}";
    auto kwr = online::parseKuwoSearch(kw, 1);
    CHECK(kwr.ok && kwr.total == 2 && kwr.tracks.size() == 1);
    CHECK(kwr.tracks[0].songmid == L"228908");
    CHECK(kwr.tracks[0].intervalSec == 269);
    CHECK(kwr.tracks[0].qualities.size() == 3);
    CHECK(kwr.tracks[0].musicInfoJson.find("\"songmid\":228908") !=
          std::string::npos);
    // 网易云 cloudsearch 解析
    const std::string wy =
        "{\"result\":{\"songCount\":1,\"songs\":[{"
        "\"id\":347208,\"name\":\"晴天\",\"dt\":269000,"
        "\"ar\":[{\"name\":\"周杰伦\"}],"
        "\"al\":{\"id\":34209,\"name\":\"叶惠美\","
        "\"picUrl\":\"https://p1.music.126.net/x.jpg\"},"
        "\"l\":{\"br\":128000,\"size\":4000000},"
        "\"h\":{\"br\":320000,\"size\":10000000},"
        "\"sq\":{\"br\":900000,\"size\":28000000}}]}}";
    auto wyr = online::parseNeteaseSearch(wy, 1);
    CHECK(wyr.ok && wyr.tracks.size() == 1);
    CHECK(wyr.tracks[0].singer == L"周杰伦");
    CHECK(wyr.tracks[0].qualities.size() == 3);
    // QQ client_search_cp 解析
    const std::string tx =
        "{\"code\":0,\"data\":{\"song\":{\"totalnum\":1,\"list\":[{"
        "\"mid\":\"0039MnYb0qxYhV\",\"name\":\"晴天\","
        "\"singer\":[{\"name\":\"周杰伦\"}],"
        "\"album\":{\"name\":\"叶惠美\",\"mid\":\"000MkMni19ClKG\"},"
        "\"interval\":269,\"file\":{\"media_mid\":\"004Z8Ihr0JIu5s\","
        "\"size_128mp3\":4310000,\"size_320mp3\":10780000,"
        "\"size_flac\":28700000,\"size_hires\":0}}]}}}";
    auto txr = online::parseQqSearch(tx, 1);
    CHECK(txr.ok && txr.tracks.size() == 1);
    CHECK(txr.tracks[0].strMediaMid == L"004Z8Ihr0JIu5s");
    CHECK(txr.tracks[0].musicInfoJson.find("strMediaMid") !=
          std::string::npos);
    // 音质降级链：从 flac 起只含可用档
    auto chain = online::qualityFallbackChain(txr.tracks[0], "flac");
    CHECK(chain.size() == 3 && chain[0] == "flac" && chain[2] == "128k");
    // QQ 签名搜索：请求体形状 + zzc 签名向量（与实测可用的请求逐字节一致）
    const std::string qqPayload = online::qqSearchPayload(L"晴天", 1, 30);
    CHECK(qqPayload.find("\"DoSearchForQQMusicDesktop\"") !=
          std::string::npos);
    CHECK(online::qqZzcSign(qqPayload) ==
          "zzc3919dc2wsqcis8uwgfnligyhyyvnnah5fyd0ff2c11");
    CHECK(online::qqZzcSign("abc") ==
          "zzc163db6e8l6noj1uu5ylcp8kabaw6rnxos4b998e04e");
    // 签名搜索响应解析（search.data.body.song.list + meta 总数）
    const std::string txSigned =
        "{\"search\":{\"code\":0,\"data\":{\"body\":{\"song\":{\"list\":["
        "{\"mid\":\"0039MnYb0qxYhV\",\"name\":\"晴天\","
        "\"singer\":[{\"name\":\"周杰伦\"}],"
        "\"album\":{\"name\":\"叶惠美\",\"mid\":\"000MkMni19ClKG\"},"
        "\"interval\":269,\"file\":{\"media_mid\":\"003Qui1q2u1Zho\","
        "\"size_128mp3\":4317292,\"size_320mp3\":10792943,"
        "\"size_flac\":55397039,\"size_hires\":0}}]}},"
        "\"meta\":{\"estimate_sum\":912,\"sum\":30}}}}";
    auto txsr = online::parseQqSearch(txSigned, 1);
    CHECK(txsr.ok && txsr.tracks.size() == 1 && txsr.total == 912);
    CHECK(txsr.tracks[0].strMediaMid == L"003Qui1q2u1Zho");
    CHECK(txsr.tracks[0].qualities.size() == 3);
    // smartbox 兜底解析
    const std::string txBox =
        "{\"code\":0,\"data\":{\"song\":{\"count\":1,\"itemlist\":["
        "{\"mid\":\"0039MnYb0qxYhV\",\"name\":\"晴天\","
        "\"singer\":\"周杰伦\"}]}}}";
    auto txbr = online::parseQqSmartbox(txBox, 1);

    // QQ歌单链接导入：ID 提取 + cdinfo 解析
    CHECK(online::extractQqPlaylistId(
              L"https://y.qq.com/n/ryqq/playlist/7256912605")
          == L"7256912605");
    CHECK(online::extractQqPlaylistId(
              L"https://c.y.qq.com/base/fcgi-bin/u?disstid=123456789")
          == L"123456789");
    CHECK(online::extractQqPlaylistId(L"7256912605") == L"7256912605");
    CHECK(online::extractQqPlaylistId(L"https://example.com/x").empty());
    const std::string qqCd =
        "{\"cdlist\":[{\"dissname\":\"我的&#27468;单\",\"songlist\":["
        "{\"songname\":\"晴天\",\"songmid\":\"mid123\","
        "\"strMediaMid\":\"media123\",\"albumname\":\"叶惠美\","
        "\"albummid\":\"alb123\",\"interval\":269,"
        "\"singer\":[{\"name\":\"周杰伦\"}],"
        "\"sizeflac\":30000000,\"size320\":10000000,"
        "\"size128\":4000000}]}]}";
    auto qqPl = online::parseQqPlaylist(qqCd);
    CHECK(qqPl.ok);
    CHECK(qqPl.name == L"我的歌单");
    CHECK(qqPl.tracks.size() == 1);
    CHECK(qqPl.tracks[0].songmid == L"mid123");
    CHECK(qqPl.tracks[0].strMediaMid == L"media123");
    CHECK(qqPl.tracks[0].singer == L"周杰伦");
    CHECK(!qqPl.tracks[0].musicInfoJson.empty());
    // 歌单导入多平台：链接识别（QQ/网易云/酷我）
    auto refTx = online::parsePlaylistLink(
        L"https://i2.y.qq.com/n3/other/pages/details/playlist.html?id=9827386125");
    CHECK(refTx.platform == "tx" && refTx.id == L"9827386125");
    auto refWy = online::parsePlaylistLink(
        L"https://music.163.com/#/playlist?id=3778678");
    CHECK(refWy.platform == "wy" && refWy.id == L"3778678");
    auto refWy2 = online::parsePlaylistLink(
        L"https://music.163.com/playlist?id=123456789&userid=1");
    CHECK(refWy2.platform == "wy" && refWy2.id == L"123456789");
    auto refKw = online::parsePlaylistLink(
        L"https://www.kuwo.cn/playlist_detail/910553346");
    CHECK(refKw.platform == "kw" && refKw.id == L"910553346");
    auto refKw2 = online::parsePlaylistLink(
        L"https://m.kuwo.cn/yinyue/playlist?pid=12345678");
    CHECK(refKw2.platform == "kw" && refKw2.id == L"12345678");
    CHECK(online::parsePlaylistLink(L"https://example.com/x").platform.empty());
    CHECK(online::parsePlaylistLink(L"7256912605").platform == "tx");
    // 网易云歌单解析（v6 形状，tracks 截断时 allTrackIds 全量）
    const std::string wyPlBody =
        "{\"code\":200,\"playlist\":{\"name\":\"热歌榜\",\"trackCount\":2,"
        "\"trackIds\":[{\"id\":111},{\"id\":222}],\"tracks\":["
        "{\"name\":\"晴天\",\"id\":111,\"dt\":269000,"
        "\"ar\":[{\"name\":\"周杰伦\"}],"
        "\"al\":{\"name\":\"叶惠美\",\"id\":555,\"picUrl\":\"https://p/x.jpg\"},"
        "\"sq\":{\"br\":999000,\"size\":30000000},"
        "\"h\":{\"br\":320000,\"size\":10000000}}]}}";
    auto wyPl = online::parseNeteasePlaylist(wyPlBody);
    CHECK(wyPl.ok && wyPl.name == L"热歌榜");
    CHECK(wyPl.tracks.size() == 1 && wyPl.allTrackIds.size() == 2);
    CHECK(wyPl.tracks[0].platform == "wy");
    CHECK(wyPl.tracks[0].songmid == L"111");
    CHECK(wyPl.tracks[0].singer == L"周杰伦");
    CHECK(wyPl.tracks[0].intervalSec == 269);
    CHECK(wyPl.tracks[0].qualities.size() == 2);
    auto wyDetail = online::parseNeteaseSongDetail(
        "{\"songs\":[{\"name\":\"稻香\",\"id\":222,\"duration\":223000,"
        "\"artists\":[{\"name\":\"周杰伦\"}],"
        "\"album\":{\"name\":\"魔杰座\",\"id\":666}}]}");
    CHECK(wyDetail.size() == 1 && wyDetail[0].songmid == L"222");
    CHECK(wyDetail[0].albumName == L"魔杰座");
    // 酷我歌单解析（nplserver 与 playListInfo 两种形状）
    auto kwPl = online::parseKuwoPlaylist(
        "{\"title\":\"酷我歌单\",\"total\":1,\"musiclist\":["
        "{\"id\":\"MUSIC_12345\",\"name\":\"晴天\",\"artist\":\"周杰伦\","
        "\"album\":\"叶惠美\",\"albumid\":555,\"duration\":269,"
        "\"formats\":\"MP3H|MP3|FLAC\"}]}");
    CHECK(kwPl.ok && kwPl.name == L"酷我歌单" && kwPl.total == 1);
    CHECK(kwPl.tracks.size() == 1 && kwPl.tracks[0].platform == "kw");
    CHECK(kwPl.tracks[0].songmid == L"12345");
    CHECK(kwPl.tracks[0].qualities.size() == 3);
    auto kwPl2 = online::parseKuwoPlaylist(
        "{\"code\":200,\"data\":{\"name\":\"网页歌单\",\"total\":1,"
        "\"musicList\":[{\"rid\":67890,\"name\":\"稻香\","
        "\"artist\":\"周杰伦\",\"album\":\"魔杰座\",\"albumid\":666,"
        "\"duration\":223,\"pic\":\"http://img.kuwo.cn/x.jpg\"}]}}");
    CHECK(kwPl2.ok && kwPl2.tracks.size() == 1);
    CHECK(kwPl2.tracks[0].songmid == L"67890");
    CHECK(kwPl2.tracks[0].imgUrl == L"https://img.kuwo.cn/x.jpg");
    // QQ 巅峰榜·热歌解析（JSONP 包裹，songlist[].data 形状）
    auto txTop = online::parseQqTopList(
        "MusicJsonCallbacktoplist({\"songlist\":[{\"data\":{"
        "\"songname\":\"晴天\",\"songmid\":\"mid123\","
        "\"strMediaMid\":\"media123\",\"albumname\":\"叶惠美\","
        "\"albummid\":\"alb123\",\"interval\":269,"
        "\"singer\":[{\"name\":\"周杰伦\"}],"
        "\"sizeflac\":30000000,\"size128\":4000000}}]})");
    CHECK(txTop.ok && txTop.tracks.size() == 1);
    CHECK(txTop.tracks[0].platform == "tx");
    CHECK(txTop.tracks[0].songmid == L"mid123");
    CHECK(txTop.tracks[0].singer == L"周杰伦");
    CHECK(!txTop.tracks[0].musicInfoJson.empty());
    CHECK(txbr.ok && txbr.tracks.size() == 1);
    CHECK(txbr.tracks[0].singer == L"周杰伦");
    CHECK(online::sanitizeFileName(L"a/b:c") == L"a_b_c");
    CHECK(online::guessExtension(L"https://x/y.flac?sig=1", L"") == L"flac");
    CHECK(online::guessExtension(L"https://x/y", L"audio/mpeg") == L"mp3");
    // 写标签：mp3 ID3v2 + flac Vorbis Comment
    const std::wstring dir = tempDir();
    const std::wstring mp3 = text::joinPath(dir, L"t.mp3");
    text::writeFileBytes(mp3, std::vector<uint8_t>(2000, 0xFF));
    CHECK(online::writeTags(mp3, L"晴天", L"周杰伦", L"叶惠美",
                            {0xFF, 0xD8, 1, 2}));
    std::vector<uint8_t> bytes;
    CHECK(text::readFileBytes(mp3, bytes) && bytes.size() > 2000 &&
          bytes[0] == 'I' && bytes[1] == 'D' && bytes[2] == '3');
    const std::wstring flac = text::joinPath(dir, L"t.flac");
    std::vector<uint8_t> flacData = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34};
    flacData.resize(4 + 4 + 34 + 100, 0);
    text::writeFileBytes(flac, flacData);
    // FLAC 位深解析：24bit 与 16bit（STREAMINFO bps-1 位段）
    {
        std::vector<uint8_t> head(42, 0);
        std::memcpy(head.data(), "fLaC", 4);
        head[20] = 0x01; head[21] = 0x70; // 23 -> 24bit
        CHECK(online::flacBitDepthFromBytes(head.data(), head.size()) == 24);
        head[20] = 0x00; head[21] = 0xF0; // 15 -> 16bit
        CHECK(online::flacBitDepthFromBytes(head.data(), head.size()) == 16);
        CHECK(online::flacBitDepthFromBytes(head.data(), 10) == 0);
    }
    CHECK(online::writeTags(flac, L"晴天", L"周杰伦", L"叶惠美", {}));
    CHECK(text::readFileBytes(flac, bytes) && bytes.size() > flacData.size());
}

// 在线更新：版本比较 / Release 解析 / zip 解压（store+deflate/CRC/穿越）
void testUpdater()
{
    CHECK(updater::compareVersions(L"v1.1.0", L"1.0.0") > 0);
    CHECK(updater::compareVersions(L"1.0.0", L"v1.0.0") == 0);
    CHECK(updater::compareVersions(L"1.0", L"1.0.1") < 0);
    CHECK(updater::compareVersions(L"2.0.0-beta", L"1.9.9") > 0);
    CHECK(updater::crc32(reinterpret_cast<const uint8_t *>("123456789"), 9) ==
          0xCBF43926u);
    // PE 架构/完整性：完整 x64 通过，x86 与截断（节数据越过文件尾）拒绝
    {
        std::vector<uint8_t> pe(0x200, 0);
        auto set16 = [&pe](size_t off, uint32_t x) {
            pe[off] = uint8_t(x);
            pe[off + 1] = uint8_t(x >> 8);
        };
        auto set32 = [&set16](size_t off, uint32_t x) {
            set16(off, x);
            set16(off + 2, x >> 16);
        };
        pe[0] = 'M';
        pe[1] = 'Z';
        set32(0x3C, 0x80);          // e_lfanew
        set32(0x80, 0x00004550);    // PE\0\0
        set16(0x84, 0x8664);        // AMD64
        set16(0x86, 1);             // 1 个节
        set16(0x94, 0xF0);          // 可选头大小
        set16(0x98, 0x20B);         // PE32+
        set32(0x188 + 16, 0x10);    // 节原始数据大小
        set32(0x188 + 20, 0x1F0);   // 节原始数据偏移（0x1F0+0x10=文件尾）
        CHECK(updater::isX64PeImage(pe.data(), pe.size()));
        std::vector<uint8_t> x86 = pe;
        x86[0x84] = 0x4C;
        x86[0x85] = 0x01; // IMAGE_FILE_MACHINE_I386
        CHECK(!updater::isX64PeImage(x86.data(), x86.size()));
        pe.resize(0x1F8); // 截断：节数据越过文件尾
        CHECK(!updater::isX64PeImage(pe.data(), pe.size()));
    }
    const std::string release =
        "{\"tag_name\":\"v1.1.0\",\"assets\":["
        "{\"name\":\"Source code.zip\",\"browser_download_url\":"
        "\"https://example.com/src.zip\",\"size\":10},"
        "{\"name\":\"JT-Player-Win32.zip\",\"browser_download_url\":"
        "\"https://example.com/JT-Player-Win32.zip\",\"size\":12345},"
        "{\"name\":\"JT-Player-x64.zip\",\"browser_download_url\":"
        "\"https://example.com/JT-Player-x64.zip\",\"size\":23456}]}";
    auto info = updater::parseLatestRelease(release, L"1.0.0");
    CHECK(info.ok && info.hasUpdate && info.version == L"1.1.0");
    CHECK(info.assetUrl == L"https://example.com/JT-Player-x64.zip");
    CHECK(info.assetSize == 23456);
    auto same = updater::parseLatestRelease(release, L"1.1.0");
    CHECK(same.ok && !same.hasUpdate);
    // 源码包不能当更新包
    auto srcOnly = updater::parseLatestRelease(
        "{\"tag_name\":\"v2.0.0\",\"assets\":[{\"name\":\"v2.0.0.zip\","
        "\"browser_download_url\":\"https://example.com/"
        "archive/refs/tags/v2.0.0.zip\"}]}",
        L"1.0.0");
    CHECK(srcOnly.ok && !srcOnly.hasUpdate);
    auto noAsset = updater::parseLatestRelease(
        "{\"tag_name\":\"v2.0.0\",\"assets\":[]}", L"1.0.0");
    CHECK(noAsset.ok && !noAsset.hasUpdate && !noAsset.message.empty());
    CHECK(!updater::parseLatestRelease("not json", L"1.0.0").ok);
    // 更新源：GitHub 仓库与 latest 接口地址
    CHECK(std::wstring(updater::repoUrl()) ==
          L"https://github.com/aki/JT-Player");
    CHECK(std::wstring(updater::latestReleaseApiUrl()) ==
          L"https://api.github.com/repos/aki/JT-Player/releases/latest");

    // 手工组 zip：a.txt 存 store，skins/b.json 存 deflate（存储块流）
    auto put16 = [](std::vector<uint8_t> &v, uint32_t x) {
        v.push_back(uint8_t(x));
        v.push_back(uint8_t(x >> 8));
    };
    auto put32 = [&put16](std::vector<uint8_t> &v, uint32_t x) {
        put16(v, x);
        put16(v, x >> 16);
    };
    struct Entry {
        std::string name;
        int method;
        std::vector<uint8_t> raw;
        std::vector<uint8_t> comp;
    };
    const std::vector<uint8_t> rawA = {'h', 'e', 'l', 'l', 'o'};
    const std::string jsonText = "{\"name\":\"x\"}";
    const std::vector<uint8_t> rawB(jsonText.begin(), jsonText.end());
    std::vector<uint8_t> deflateB = {0x01}; // BFINAL + 存储块
    put16(deflateB, uint32_t(rawB.size()));
    put16(deflateB, ~uint32_t(rawB.size()) & 0xFFFF);
    deflateB.insert(deflateB.end(), rawB.begin(), rawB.end());
    const std::vector<Entry> entries = {
        {"JTPlayer.exe", 0, rawA, rawA},
        {"skins/b.json", 8, rawB, deflateB},
    };
    std::vector<uint8_t> zip;
    std::vector<uint32_t> offsets;
    for (const Entry &e : entries) {
        offsets.push_back(uint32_t(zip.size()));
        put32(zip, 0x04034b50);
        put16(zip, 20);
        put16(zip, 0);
        put16(zip, uint32_t(e.method));
        put16(zip, 0);
        put16(zip, 0);
        put32(zip, updater::crc32(e.raw.data(), e.raw.size()));
        put32(zip, uint32_t(e.comp.size()));
        put32(zip, uint32_t(e.raw.size()));
        put16(zip, uint32_t(e.name.size()));
        put16(zip, 0);
        zip.insert(zip.end(), e.name.begin(), e.name.end());
        zip.insert(zip.end(), e.comp.begin(), e.comp.end());
    }
    const uint32_t cdStart = uint32_t(zip.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const Entry &e = entries[i];
        put32(zip, 0x02014b50);
        put16(zip, 20);
        put16(zip, 20);
        put16(zip, 0);
        put16(zip, uint32_t(e.method));
        put16(zip, 0);
        put16(zip, 0);
        put32(zip, updater::crc32(e.raw.data(), e.raw.size()));
        put32(zip, uint32_t(e.comp.size()));
        put32(zip, uint32_t(e.raw.size()));
        put16(zip, uint32_t(e.name.size()));
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put32(zip, 0);
        put32(zip, offsets[i]);
        zip.insert(zip.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cdSize = uint32_t(zip.size()) - cdStart;
    put32(zip, 0x06054b50);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, uint32_t(entries.size()));
    put16(zip, uint32_t(entries.size()));
    put32(zip, cdSize);
    put32(zip, cdStart);
    put16(zip, 0);
    const std::wstring dir = tempDir();
    std::wstring error;
    CHECK(updater::extractZip(zip, dir, error));
    std::vector<uint8_t> out;
    CHECK(text::readFileBytes(text::joinPath(dir, L"JTPlayer.exe"), out) &&
          out == rawA);
    CHECK(text::readFileBytes(text::joinPath(dir, L"skins/b.json"), out) &&
          out == rawB);
    // CRC 损坏应拒绝
    std::vector<uint8_t> bad = zip;
    bad[42] ^= 0xFF; // 第一个条目数据区（本地头30+文件名12）
    CHECK(!updater::extractZip(bad, tempDir(), error));
    // 路径穿越应拒绝（改条目名为 ../evil.txt 需同长：JTPlayer.exe 12 字符）
    std::vector<uint8_t> evil = zip;
    const std::string evilName = "../evil.txt";
    for (size_t i = 0; i + evilName.size() <= evil.size(); ++i) {
        if (std::memcmp(&evil[i], "JTPlayer.exe", 12) == 0)
            std::memcpy(&evil[i], evilName.data(), evilName.size());
    }
    CHECK(!updater::extractZip(evil, tempDir(), error));
}

} // namespace

int wmain(int argc, wchar_t *argv[])
{
    if (argc >= 3 && std::wstring(argv[1]) == L"--play")
        return playFile(argv[2]);

    testFormats();
    testEngineBasics();
    testPlaylist();
    testDownloadBatchAndQueue();
    testLyrics();
    testOnlineLyrics();
    testEqAndVisual();
    testJsonAndTheme();
    testAppController();
    testSourceEngine();
    testOnlineSearch();
    testUpdater();
    std::printf("== %d passed, %d failed ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
