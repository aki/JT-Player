#pragma once
// 设置面板（底栏齿轮打开）：歌词字号/颜色/时间偏移、在线歌词开关、
// EQ 开关与入口、音量、循环模式、关于。改动立即生效并持久化到 state.json。
#include <QDialog>

class AppController;
class QCheckBox;
class QLabel;
class QPushButton;
class QSlider;

class SettingsPanel : public QDialog
{
    Q_OBJECT
public:
    explicit SettingsPanel(AppController *app, QWidget *parent = nullptr);

signals:
    void openEqRequested(); // 点「打开 EQ 面板」由主窗口弹出 EqPanel

private:
    void refresh(); // 从 AppController/引擎状态同步控件（防信号回环）
    AppController *m_app;
    QSlider *m_fontSlider = nullptr;
    QLabel *m_fontValue = nullptr;
    QSlider *m_offsetSlider = nullptr;
    QLabel *m_offsetValue = nullptr;
    QCheckBox *m_onlineCheck = nullptr;
    QCheckBox *m_eqCheck = nullptr;
    QSlider *m_volumeSlider = nullptr;
    QLabel *m_volumeValue = nullptr;
    QPushButton *m_repeatBtns[3] = {};
    QPushButton *m_colorBtns[6] = {};
    bool m_syncing = false;
};
