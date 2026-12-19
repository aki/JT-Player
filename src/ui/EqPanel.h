#pragma once
// EQ 面板：9 档预设按钮 + 9 段竖滑杆（机架风自绘样式），
// 操作直接写 PlayerEngine，状态变化时同步刷新（防信号回环）。
#include "audio/EqSettings.h"
#include <QDialog>
#include <array>

class PlayerEngine;
class QPushButton;
class QSlider;
class QLabel;
class QCheckBox;

class EqPanel : public QDialog
{
    Q_OBJECT
public:
    explicit EqPanel(PlayerEngine *player, QWidget *parent = nullptr);

private:
    void refresh(); // 从引擎状态同步按钮/滑杆
    PlayerEngine *m_player;
    QCheckBox *m_enable = nullptr;
    std::array<QPushButton *, 9> m_presetBtns = {};
    std::array<QSlider *, eq::kBandCount> m_sliders = {};
    std::array<QLabel *, eq::kBandCount> m_gainLabels = {};
    bool m_syncing = false;
};
