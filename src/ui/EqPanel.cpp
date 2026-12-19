#include "ui/EqPanel.h"

#include "audio/EqSettings.h"
#include "audio/PlayerEngine.h"
#include "ui/Theme.h"

#include <QCheckBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSlider>
#include <QVBoxLayout>

EqPanel::EqPanel(PlayerEngine *player, QWidget *parent)
    : QDialog(parent), m_player(player)
{
    setWindowTitle(QStringLiteral("EQ / DSP"));
    setModal(false);
    setFixedSize(460, 380);
    setStyleSheet(QStringLiteral(
        "QDialog{background:#12141A;}"
        "QLabel{color:#ECEAE6;background:transparent;}"
        "QCheckBox{color:#ECEAE6;background:transparent;}"
        "QSlider::groove:vertical{width:4px;background:#2A2E38;border-radius:2px;}"
        "QSlider::handle:vertical{height:14px;width:22px;margin:0 -9px;"
        "background:#3DDBD9;border-radius:3px;}"
        "QSlider::sub-page:vertical{background:#2A2E38;}"
        "QSlider::add-page:vertical{background:#3DDBD9;}"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(10);

    auto *head = new QHBoxLayout;
    auto *title = new QLabel(QStringLiteral("● PARAMETRIC EQ  5-BAND"));
    title->setFont(theme::monoFont(12, true));
    title->setStyleSheet(QStringLiteral("color:#D4A84B;"));
    head->addWidget(title);
    head->addStretch();
    m_enable = new QCheckBox(QStringLiteral("启用"));
    m_enable->setFont(theme::uiFont(12));
    head->addWidget(m_enable);
    root->addLayout(head);

    if (!m_player->eqAvailable()) {
        auto *warn = new QLabel(QStringLiteral(
            "未找到 bass_fx.dll，EQ 不生效（请确认 DLL 在程序目录）"));
        warn->setFont(theme::uiFont(12));
        warn->setStyleSheet(QStringLiteral("color:#D42B3A;"));
        root->addWidget(warn);
    }

    // 9 档预设：3x3 机架按钮，当前档青色描边
    auto *grid = new QGridLayout;
    grid->setSpacing(6);
    const auto &table = eq::presets();
    for (int i = 0; i < int(table.size()); ++i) {
        auto *b = new QPushButton(QStringLiteral("%1 %2")
                                      .arg(QString::fromLatin1(table[i].name),
                                           QString::fromUtf8(table[i].label)));
        b->setFont(theme::uiFont(12));
        b->setFocusPolicy(Qt::NoFocus);
        b->setFixedHeight(32);
        connect(b, &QPushButton::clicked, this,
                [this, i] { m_player->setEqPreset(i); });
        m_presetBtns[i] = b;
        grid->addWidget(b, i / 3, i % 3);
    }
    root->addLayout(grid);

    // 5 段竖滑杆：+12..-12 dB，0.5 步进（滑杆整数 x2）
    auto *bands = new QHBoxLayout;
    bands->setSpacing(8);
    for (int i = 0; i < eq::kBandCount; ++i) {
        auto *col = new QVBoxLayout;
        col->setSpacing(4);
        auto *gain = new QLabel(QStringLiteral("0"));
        gain->setFont(theme::monoFont(11));
        gain->setAlignment(Qt::AlignCenter);
        gain->setStyleSheet(QStringLiteral("color:#3DDBD9;"));
        auto *slider = new QSlider(Qt::Vertical);
        slider->setRange(-24, 24);
        slider->setSingleStep(1);
        slider->setPageStep(2);
        slider->setTickPosition(QSlider::TicksBothSides);
        slider->setTickInterval(12);
        slider->setFixedHeight(150);
        slider->setFocusPolicy(Qt::NoFocus);
        auto *freq = new QLabel(QString::fromLatin1(eq::bandLabels()[i])
                                + QStringLiteral("Hz"));
        freq->setFont(theme::monoFont(11));
        freq->setAlignment(Qt::AlignCenter);
        freq->setStyleSheet(QStringLiteral("color:#8B909A;"));
        col->addWidget(gain);
        col->addWidget(slider, 0, Qt::AlignHCenter);
        col->addWidget(freq);
        bands->addLayout(col, 1);
        m_sliders[i] = slider;
        m_gainLabels[i] = gain;
        connect(slider, &QSlider::valueChanged, this, [this, i](int v) {
            if (!m_syncing)
                m_player->setEqGain(i, v / 2.0);
        });
    }
    root->addLayout(bands, 1);

    auto *foot = new QHBoxLayout;
    auto *reset = new QPushButton(QStringLiteral("重置平直"));
    reset->setFont(theme::uiFont(12));
    reset->setStyleSheet(theme::buttonStyle());
    reset->setFocusPolicy(Qt::NoFocus);
    connect(reset, &QPushButton::clicked, this,
            [this] { m_player->setEqPreset(0); });
    foot->addWidget(reset);
    foot->addStretch();
    auto *closeBtn = new QPushButton(QStringLiteral("关闭"));
    closeBtn->setFont(theme::uiFont(12));
    closeBtn->setStyleSheet(theme::buttonStyle());
    closeBtn->setFocusPolicy(Qt::NoFocus);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::close);
    foot->addWidget(closeBtn);
    root->addLayout(foot);

    connect(m_enable, &QCheckBox::toggled, this, [this](bool on) {
        if (!m_syncing)
            m_player->setEqEnabled(on);
    });
    connect(m_player, &PlayerEngine::eqChanged, this, &EqPanel::refresh);
    refresh();
}

void EqPanel::refresh()
{
    m_syncing = true;
    m_enable->setChecked(m_player->eqEnabled());
    for (int i = 0; i < int(m_presetBtns.size()); ++i) {
        const bool active = m_player->eqEnabled() && m_player->eqPreset() == i;
        m_presetBtns[i]->setStyleSheet(active
            ? QStringLiteral("QPushButton{background:#1A1D24;color:#3DDBD9;"
                             "border:1px solid #3DDBD9;border-radius:3px;}")
            : theme::buttonStyle());
    }
    for (int i = 0; i < eq::kBandCount; ++i) {
        const double db = m_player->eqGain(i);
        m_sliders[i]->setValue(int(db * 2));
        m_gainLabels[i]->setText(
            QStringLiteral("%1%2").arg(db > 0 ? "+" : "")
                .arg(QString::number(db, 'f', db == int(db) ? 0 : 1)));
    }
    m_syncing = false;
}
