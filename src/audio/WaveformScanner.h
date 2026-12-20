#pragma once
// 波形预扫描（Win32 版，剥离自 Qt 版）：后台线程用 BASS decode channel
// 整曲解码，算峰值桶给波形控件；BASS 扫不了的格式回退 FFmpeg 解码。
// 结果按 路径+大小+修改时间 缓存（内存，上限 kMaxCacheEntries 首，
// 超出淘汰最旧），切歌回来不用重扫，也不会随听歌数量无限涨内存。
//
// 线程约定（重要，W1 接 UI 时处理）：
// - scan()/peaks()/scanning()/currentPath()/setEvents() 在调用方（UI）线程调用；
// - 缓存命中/空路径/开始扫描的事件在调用方线程同步触发；
// - 后台扫描完成的事件在扫描线程触发，调用方必须自行切回 UI 线程
//   （如 PostMessage 到主窗口）再读 peaks()/重绘，不要在回调里直接碰 UI；
// - 已切歌的旧扫描结果按 generation 丢弃（不入缓存、不发事件）；
// - peaks() 返回的引用在下一次 scan() 或下一次扫描完成前有效，
//   UI 侧若要跨帧持有请自行拷贝一份。
#include <functional>
#include <memory>
#include <string>
#include <vector>

class WaveformScanner {
public:
    static constexpr int kBuckets = 900;
    static constexpr int kMaxCacheEntries = 4;

    struct Events {
        std::function<void()> onPeaksChanged;
        std::function<void()> onScanningChanged;
    };
    void setEvents(Events events);

    WaveformScanner();
    ~WaveformScanner();
    WaveformScanner(const WaveformScanner &) = delete;
    WaveformScanner &operator=(const WaveformScanner &) = delete;

    const std::vector<double> &peaks() const; // 交织 [L,R,...] 0..1
    bool scanning() const;
    const std::wstring &currentPath() const;

    // 扫描指定文件（空路径清空）；已缓存则直接出结果
    void scan(const std::wstring &path);

private:
    // 共享状态：后台线程持有 shared_ptr，扫描器先析构也不会悬空
    struct Shared;
    std::shared_ptr<Shared> m_shared;
};
