#include "ui/SettingsPanel.h"

#include "app/AppController.h"
#include "audio/PlayerEngine.h"
#include "ui/Theme.h"

#include <QCheckBox>
#include <QColorDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSlider>
#include <QVBoxLayout>

namespace {
// 歌词当前行预设色（机架色板系）
const char *kLyricColors[] = {"#3DDBD9", "#D4A84B", "#D42B3A",
                              "#3ECF8E", "#ECEAE6", "#7AB8FF"};
QLabel *sectionLabel(const QString &text)
{
    auto *l = new QLabel(text);
    l->setFont(theme::monoFont(12, true));
    l->setStyleSheet(QStringLiteral("color:#D4A84B;"));
    return l;
}
QLabel *rowLabel(const QString &text)
{
    auto *l = new QLabel(text);
    l->setFont(theme::uiFont(12));
    l->setFixedWidth(92);
    return l;
}
QLabel *valueLabel()
{
    auto *l = new QLabel;
    l->setFont(theme::monoFont(12));
    l->setStyleSheet(QStringLiteral("color:#3DDBD9;"));
    l->setFixedWidth(64);
    l->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    return l;
}
QPushButton *rackButton(const QString &text)
{
    auto *b = new QPushButton(text);
    b->setFont(theme::uiFont(12));
    b->setStyleSheet(theme::buttonStyle());
    b->setFocusPolicy(Qt::NoFocus);
    return b;
}
} // namespace

SettingsPanel::SettingsPanel(AppController *app, QWidget *parent)
    : QDialog(parent), m_app(app)
{
    setWindowTitle(QStringLiteral("设置"));
    setModal(false);
    setFixedSize(520, 560);
    setStyleSheet(QStringLiteral(
        "QDialog{background:#12141A;}"
        "QLabel{color:#ECEAE6;background:transparent;}"
        "QCheckBox{color:#ECEAE6;background:transparent;}"
        "QSlider::groove:horizontal{height:4px;background:#2A2E38;"
        "border-radius:2px;}"
        "QSlider::handle:horizontal{width:12px;height:12px;margin:-4px 0;"
        "background:#3DDBD9;border-radius:6px;}"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(10);

    auto *title = new QLabel(QStringLiteral("⚙ SETTINGS 设置"));
    title->setFont(theme::monoFont(13, true));
    title->setStyleSheet(QStringLiteral("color:#D4A84B;"));
    root->addWidget(title);

    // ---- 歌词 ----
    root->addWidget(sectionLabel(QStringLiteral("● 歌词 LYRICS")));
    {
        auto *row = new QHBoxLayout;
        row->addWidget(rowLabel(QStringLiteral("字号")));
        m_fontSlider = new QSlider(Qt::Horizontal);
        m_fontSlider->setRange(14, 40);
        m_fontSlider->setFocusPolicy(Qt::NoFocus);
        row->addWidget(m_fontSlider, 1);
        m_fontValue = valueLabel();
        row->addWidget(m_fontValue);
        root->addLayout(row);
    }
    {
        auto *row = new QHBoxLayout;
        row->addWidget(rowLabel(QStringLiteral("当前行颜色")));
        for (int i = 0; i < 6; ++i) {
            auto *b = new QPushButton;
            b->setFixedSize(30, 22);
            b->setFocusPolicy(Qt::NoFocus);
            b->setToolTip(QString::fromLatin1(kLyricColors[i]));
            connect(b, &QPushButton::clicked, this, [this, i] {
                m_app->setLyricsColor(QString::fromLatin1(kLyricColors[i]));
            });
            m_colorBtns[i] = b;
            row->addWidget(b);
        }
        auto *custom = rackButton(QStringLiteral("自定义…"));
        connect(custom, &QPushButton::clicked, this, [this] {
            const QColor c = QColorDialog::getColor(
                QColor(m_app->lyricsColor()), this,
                QStringLiteral("歌词当前行颜色"));
            if (c.isValid())
                m_app->setLyricsColor(c.name());
        });
        row->addWidget(custom);
        row->addStretch();
        root->addLayout(row);
    }
    {
        auto *row = new QHBoxLayout;
        row->addWidget(rowLabel(QStringLiteral("时间偏移")));
        m_offsetSlider = new QSlider(Qt::Horizontal);
        m_offsetSlider->setRange(-30, 30); // x100ms = ±3 秒
        m_offsetSlider->setFocusPolicy(Qt::NoFocus);
        row->addWidget(m_offsetSlider, 1);
        m_offsetValue = valueLabel();
        row->addWidget(m_offsetValue);
        auto *reset = rackButton(QStringLiteral("归零"));
        connect(reset, &QPushButton::clicked, this,
                [this] { m_app->setLyricsOffsetMs(0); });
        row->addWidget(reset);
        root->addLayout(row);
    }
    m_onlineCheck = new QCheckBox(
        QStringLiteral("在线搜索歌词（网易云 / QQ 音乐，带缓存）"));
    m_onlineCheck->setFont(theme::uiFont(12));
    root->addWidget(m_onlineCheck);

    // ---- 播放 ----
    root->addWidget(sectionLabel(QStringLiteral("● 播放 PLAYBACK")));
    {
        auto *row = new QHBoxLayout;
        row->addWidget(rowLabel(QStringLiteral("音量")));
        m_volumeSlider = new QSlider(Qt::Horizontal);
        m_volumeSlider->setRange(0, 100);
        m_volumeSlider->setFocusPolicy(Qt::NoFocus);
        row->addWidget(m_volumeSlider, 1);
        m_volumeValue = valueLabel();
        row->addWidget(m_volumeValue);
        root->addLayout(row);
    }
    {
        auto *row = new QHBoxLayout;
        row->addWidget(rowLabel(QStringLiteral("循环模式")));
        const char *names[] = {"列表循环", "单曲循环", "随机播放"};
        for (int i = 0; i < 3; ++i) {
            auto *b = rackButton(QString::fromUtf8(names[i]));
            connect(b, &QPushButton::clicked, this, [this, i] {
                m_app->setRepeatMode(AppController::RepeatMode(i));
            });
            m_repeatBtns[i] = b;
            row->addWidget(b, 1);
        }
        root->addLayout(row);
    }
    {
        auto *row = new QHBoxLayout;
        m_eqCheck = new QCheckBox(QStringLiteral("EQ 均衡器启用"));
        m_eqCheck->setFont(theme::uiFont(12));
        row->addWidget(m_eqCheck);
        row->addStretch();
        auto *openEq = rackButton(QStringLiteral("打开 EQ 面板"));
        connect(openEq, &QPushButton::clicked, this,
                &SettingsPanel::openEqRequested);
        row->addWidget(openEq);
        root->addLayout(row);
        if (!m_app->player()->eqAvailable()) {
            auto *warn = new QLabel(QStringLiteral(
                "未找到 bass_fx.dll，EQ 不生效（请确认 DLL 在程序目录）"));
            warn->setFont(theme::uiFont(12));
            warn->setStyleSheet(QStringLiteral("color:#D42B3A;"));
            root->addWidget(warn);
        }
    }

    // ---- 关于 ----
    root->addWidget(sectionLabel(QStringLiteral("● 关于 ABOUT")));
    auto *about = new QLabel(QStringLiteral(
        "JT Player（静听）Qt 版 0.3.0\n"
        "音频引擎：BASS / BASS_FX © Un4seen Developments"
        "（非商业免费，商用需授权）\n"
        "格式补齐：FFmpeg（LGPL 动态链接，可替换 DLL）\n"
        "界面：Qt Widgets 自绘"));
    about->setFont(theme::uiFont(12));
    about->setStyleSheet(QStringLiteral("color:#8B909A;"));
    about->setWordWrap(true);
    root->addWidget(about);

    root->addStretch();
    auto *foot = new QHBoxLayout;
    foot->addStretch();
    auto *closeBtn = rackButton(QStringLiteral("关闭"));
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::close);
    foot->addWidget(closeBtn);
    root->addLayout(foot);

    connect(m_fontSlider, &QSlider::valueChanged, this, [this](int v) {
        if (!m_syncing)
            m_app->setLyricsFontSize(v);
    });
    connect(m_offsetSlider, &QSlider::valueChanged, this, [this](int v) {
        if (!m_syncing)
            m_app->setLyricsOffsetMs(v * 100);
    });
    connect(m_onlineCheck, &QCheckBox::toggled, this, [this](bool on) {
        if (!m_syncing)
            m_app->setOnlineLyricsEnabled(on);
    });
    connect(m_eqCheck, &QCheckBox::toggled, this, [this](bool on) {
        if (!m_syncing)
            m_app->player()->setEqEnabled(on);
    });
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int v) {
        if (!m_syncing)
            m_app->player()->setVolume(v / 100.0);
    });
    connect(m_app, &AppController::settingsChanged, this,
            &SettingsPanel::refresh);
    connect(m_app, &AppController::repeatModeChanged, this,
            &SettingsPanel::refresh);
    connect(m_app->player(), &PlayerEngine::eqChanged, this,
            &SettingsPanel::refresh);
    connect(m_app->player(), &PlayerEngine::volumeChanged, this,
            &SettingsPanel::refresh);
    refresh();
}

void SettingsPanel::refresh()
{
    m_syncing = true;
    m_fontSlider->setValue(m_app->lyricsFontSize());
    m_fontValue->setText(QStringLiteral("%1 px").arg(m_app->lyricsFontSize()));
    m_offsetSlider->setValue(m_app->lyricsOffsetMs() / 100);
    m_offsetValue->setText(
        QStringLiteral("%1 ms").arg(m_app->lyricsOffsetMs()));
    m_onlineCheck->setChecked(m_app->onlineLyricsEnabled());
    m_eqCheck->setChecked(m_app->player()->eqEnabled());
    const int vol = int(m_app->player()->volume() * 100);
    m_volumeSlider->setValue(vol);
    m_volumeValue->setText(QStringLiteral("%1%").arg(vol));
    for (int i = 0; i < 3; ++i) {
        const bool active = int(m_app->repeatMode()) == i;
        m_repeatBtns[i]->setStyleSheet(active
            ? QStringLiteral("QPushButton{background:#1A1D24;color:#3DDBD9;"
                             "border:1px solid #3DDBD9;border-radius:3px;"
                             "padding:4px 10px;}")
            : theme::buttonStyle());
    }
    for (int i = 0; i < 6; ++i) {
        const bool active =
            m_app->lyricsColor().compare(
                QString::fromLatin1(kLyricColors[i]),
                Qt::CaseInsensitive) == 0;
        m_colorBtns[i]->setStyleSheet(
            QStringLiteral("QPushButton{background:%1;border:%2;"
                           "border-radius:3px;}")
                .arg(QString::fromLatin1(kLyricColors[i]),
                     active ? QStringLiteral("2px solid #ECEAE6")
                            : QStringLiteral("1px solid #2A2E38")));
    }
    m_syncing = false;
}
