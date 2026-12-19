#pragma once
// Widgets 主窗口：布局对齐 JS 版截图（顶栏/左列表/中央歌词大屏/右属性仪表/
// 双 VU 条+波形/底栏播放键居中）。仪表 20fps 局部刷新，仅播放且可见时跑。
#include <QByteArray>
#include <QMainWindow>
#include <QPixmap>
#include <QTimer>

class AppController;
class WaveformScanner;
class QLabel;
class QListView;
class QLineEdit;
class QPushButton;
class QSlider;
class LevelMeterWidget;
class AnalogVuWidget;
class SpectrumWidget;
class WaveformWidget;
class DiscWidget;
class LyricsWidget;
class EqPanel;
class SettingsPanel;

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    MainWindow(AppController *controller, WaveformScanner *waveform,
               QWidget *parent = nullptr);

protected:
    void closeEvent(QCloseEvent *e) override;
    void dragEnterEvent(QDragEnterEvent *e) override;
    void dropEvent(QDropEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    void showEvent(QShowEvent *e) override;
    void hideEvent(QHideEvent *e) override;
    void changeEvent(QEvent *e) override;

private:
    void buildUi();
    void connectSignals();
    void refreshTrackInfo();   // 切歌/状态变化：标题、属性表、封面
    void refreshTransport();   // 播放键、状态、循环模式文字
    void loadCover(const QString &path, const QByteArray &data);
    void updateMeterTimer();   // 仅播放+可见才跑 20fps
    void onMeterTick();
    void applySettings();      // 歌词字号/颜色立即生效
    void openEqPanel();

    AppController *m_app;
    WaveformScanner *m_waveform;
    QTimer m_meterTimer;

    QLabel *m_nowPlaying = nullptr;
    QLabel *m_stateLabel = nullptr;
    QLabel *m_coverThumb = nullptr;
    QLabel *m_titleLabel = nullptr;
    QLabel *m_artistLabel = nullptr;
    QLabel *m_badgeLabel = nullptr;
    QListView *m_list = nullptr;
    QLineEdit *m_search = nullptr;
    QLabel *m_countLabel = nullptr;
    LyricsWidget *m_lyrics = nullptr;
    DiscWidget *m_disc = nullptr;
    QLabel *m_coverSquare = nullptr;
    QLabel *m_metaLabel = nullptr;   // 右栏属性表（富文本）
    QLabel *m_tagLabel = nullptr;    // FLAC/lossless/44100/16bit
    AnalogVuWidget *m_vuL = nullptr;
    AnalogVuWidget *m_vuR = nullptr;
    SpectrumWidget *m_spectrum = nullptr;
    LevelMeterWidget *m_meter = nullptr;
    WaveformWidget *m_wave = nullptr;
    QLabel *m_posLabel = nullptr;
    QLabel *m_durLabel = nullptr;
    QLabel *m_trackLabel = nullptr;
    QLabel *m_timeLabel = nullptr;
    QLabel *m_rateLabel = nullptr;
    QPushButton *m_playBtn = nullptr;
    QPushButton *m_repeatBtn = nullptr;
    QPushButton *m_vocalBtn = nullptr;
    QPushButton *m_eqBtn = nullptr;
    EqPanel *m_eqPanel = nullptr;
    SettingsPanel *m_settingsPanel = nullptr;
    QSlider *m_volume = nullptr;
    QString m_coverKeyLoaded;
    QPixmap m_coverPixmap; // 缩放后封面（<=640），背景/缩略图共用
};
