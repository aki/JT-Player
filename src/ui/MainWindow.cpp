#include "ui/MainWindow.h"
#include "app/AppController.h"
#include "audio/WaveformScanner.h"
#include "ui/EqPanel.h"
#include "ui/LyricsWidget.h"
#include "ui/Meters.h"
#include "ui/SettingsPanel.h"
#include "ui/Theme.h"

#include <QCloseEvent>
#include <QDragEnterEvent>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMimeData>
#include <QPainter>
#include <QPushButton>
#include <QSlider>
#include <QStyledItemDelegate>
#include <QVBoxLayout>

// 播放列表行：序号 / 歌名 / 歌手 / 时长，当前行红底
class PlaylistDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        return QSize(0, 34);
    }
    void paint(QPainter *p, const QStyleOptionViewItem &opt,
               const QModelIndex &idx) const override
    {
        const bool current = idx.data(PlaylistModel::CurrentRole).toBool();
        const bool selected = opt.state & QStyle::State_Selected;
        p->fillRect(opt.rect, current ? QColor(0x4A, 0x14, 0x1C)
                        : selected ? theme::panel2() : theme::panel());
        if (current)
            p->fillRect(QRect(opt.rect.left(), opt.rect.top(), 3, opt.rect.height()),
                        theme::accent());
        const QRect r = opt.rect.adjusted(8, 0, -8, 0);
        p->setFont(theme::monoFont(11));
        p->setPen(current ? theme::accent() : theme::muted());
        p->drawText(QRect(r.left(), r.top(), 28, r.height()),
                    Qt::AlignVCenter,
                    QStringLiteral("%1").arg(idx.row() + 1, 2, 10, QLatin1Char('0')));
        const double dur = idx.data(PlaylistModel::DurationRole).toDouble();
        const QString durText = dur > 0 ? theme::fmtTime(dur) : QStringLiteral("--:--");
        p->setPen(theme::muted());
        p->drawText(QRect(r.right() - 44, r.top(), 44, r.height()),
                    Qt::AlignRight | Qt::AlignVCenter, durText);
        const QString artist = idx.data(PlaylistModel::ArtistRole).toString();
        int artistW = 0;
        if (!artist.isEmpty()) {
            artistW = 84;
            p->setFont(theme::uiFont(12));
            p->drawText(QRect(r.right() - 44 - artistW, r.top(), artistW, r.height()),
                        Qt::AlignRight | Qt::AlignVCenter,
                        p->fontMetrics().elidedText(artist, Qt::ElideRight, artistW - 6));
        }
        p->setFont(theme::uiFont(13, current));
        p->setPen(current ? theme::ink() : QColor(0xC9, 0xC6, 0xBE));
        const int titleW = r.width() - 28 - 44 - artistW - 8;
        p->drawText(QRect(r.left() + 28, r.top(), titleW, r.height()),
                    Qt::AlignVCenter,
                    p->fontMetrics().elidedText(
                        idx.data(PlaylistModel::TitleRole).toString(),
                        Qt::ElideRight, titleW));
    }
};

static QLabel *makeLabel(const QString &text, int px, const QColor &color,
                         bool bold = false, bool mono = false)
{
    auto *l = new QLabel(text);
    l->setFont(mono ? theme::monoFont(px, bold) : theme::uiFont(px, bold));
    l->setStyleSheet(QStringLiteral("color:%1;background:transparent;")
                         .arg(color.name()));
    return l;
}
static QPushButton *makeButton(const QString &text)
{
    auto *b = new QPushButton(text);
    b->setFont(theme::uiFont(12));
    b->setStyleSheet(theme::buttonStyle());
    b->setFocusPolicy(Qt::NoFocus);
    return b;
}
static QWidget *panelBox(QWidget *child)
{
    auto *w = new QWidget;
    w->setStyleSheet(QStringLiteral("background:#12141A;border:1px solid #2A2E38;"));
    auto *lay = new QVBoxLayout(w);
    lay->setContentsMargins(6, 6, 6, 6);
    lay->addWidget(child);
    return w;
}

MainWindow::MainWindow(AppController *controller, WaveformScanner *waveform,
                       QWidget *parent)
    : QMainWindow(parent), m_app(controller), m_waveform(waveform)
{
    setWindowTitle(QStringLiteral("JT Player"));
    resize(1280, 800);
    setMinimumSize(1024, 640);
    setAcceptDrops(true);
    setStyleSheet(QStringLiteral("QMainWindow{background:#090A0C;}"));
    buildUi();
    connectSignals();
    m_meterTimer.setInterval(50); // 20fps
    connect(&m_meterTimer, &QTimer::timeout, this, &MainWindow::onMeterTick);
    refreshTrackInfo();
    refreshTransport();
}

void MainWindow::buildUi()
{
    auto *central = new QWidget;
    auto *root = new QVBoxLayout(central);
    root->setContentsMargins(6, 4, 6, 4);
    root->setSpacing(6);

    // 顶栏
    auto *top = new QHBoxLayout;
    top->addWidget(makeLabel(QStringLiteral("● JT Player  静听HiFi音乐，享HiFi人生"),
                             12, theme::muted()));
    m_nowPlaying = makeLabel(QString(), 13, theme::accent(), true);
    m_nowPlaying->setAlignment(Qt::AlignCenter);
    top->addWidget(m_nowPlaying, 1);
    m_stateLabel = makeLabel(QStringLiteral("● PAUSED"), 11, theme::muted(), false, true);
    top->addWidget(m_stateLabel);
    root->addLayout(top);

    auto *middle = new QHBoxLayout;
    middle->setSpacing(6);

    // 左栏
    auto *left = new QVBoxLayout;
    left->setSpacing(6);
    auto *head = new QHBoxLayout;
    m_coverThumb = new QLabel;
    m_coverThumb->setFixedSize(58, 58);
    m_coverThumb->setStyleSheet(QStringLiteral("background:#1A1D24;border:1px solid #2A2E38;"));
    m_coverThumb->setAlignment(Qt::AlignCenter);
    head->addWidget(m_coverThumb);
    auto *headText = new QVBoxLayout;
    m_titleLabel = makeLabel(QStringLiteral("—"), 15, theme::signal(), true);
    m_artistLabel = makeLabel(QString(), 12, theme::muted());
    m_badgeLabel = makeLabel(QString(), 10, theme::gold(), false, true);
    headText->addWidget(m_titleLabel);
    headText->addWidget(m_artistLabel);
    headText->addWidget(m_badgeLabel);
    headText->addStretch();
    head->addLayout(headText, 1);
    left->addLayout(head);

    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("搜索歌名/歌手"));
    m_search->setFont(theme::uiFont(12));
    m_search->setStyleSheet(QStringLiteral(
        "QLineEdit{background:#1A1D24;color:#ECEAE6;border:1px solid #2A2E38;"
        "border-radius:3px;padding:5px 8px;}"));
    m_search->hide();
    left->addWidget(m_search);

    m_list = new QListView;
    m_list->setModel(m_app->playlist());
    m_list->setItemDelegate(new PlaylistDelegate(m_list));
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setUniformItemSizes(true);
    m_list->setStyleSheet(QStringLiteral(
        "QListView{background:#12141A;border:1px solid #2A2E38;outline:none;}"
        "QScrollBar:vertical{background:#12141A;width:8px;}"
        "QScrollBar::handle:vertical{background:#2A2E38;border-radius:4px;}"));
    left->addWidget(m_list, 1);

    auto *leftBtns = new QHBoxLayout;
    m_countLabel = makeLabel(QStringLiteral("曲目 0"), 11, theme::muted());
    leftBtns->addWidget(m_countLabel);
    auto *searchBtn = makeButton(QStringLiteral("搜索"));
    auto *addBtn = makeButton(QStringLiteral("添加"));
    auto *folderBtn = makeButton(QStringLiteral("文件夹"));
    auto *clearBtn = makeButton(QStringLiteral("清空"));
    leftBtns->addStretch();
    leftBtns->addWidget(searchBtn);
    leftBtns->addWidget(addBtn);
    leftBtns->addWidget(folderBtn);
    leftBtns->addWidget(clearBtn);
    left->addLayout(leftBtns);
    auto *leftWidget = new QWidget;
    leftWidget->setLayout(left);
    leftWidget->setFixedWidth(320);
    middle->addWidget(leftWidget);

    connect(searchBtn, &QPushButton::clicked, this, [this] {
        m_search->setVisible(!m_search->isVisible());
        if (m_search->isVisible())
            m_search->setFocus();
        else {
            m_search->clear();
            m_app->playlist()->setFilter(QString());
        }
    });
    connect(addBtn, &QPushButton::clicked, this, [this] {
        const QStringList files = QFileDialog::getOpenFileNames(
            this, QStringLiteral("添加音频文件"), QString(),
            QStringLiteral("音频 (*.mp3 *.flac *.ogg *.wav *.m4a *.aac *.opus *.webm *.mp4 *.wma *.ape *.dsf *.dff);;所有文件 (*)"));
        QList<QUrl> urls;
        for (const QString &f : files)
            urls.append(QUrl::fromLocalFile(f));
        if (!urls.isEmpty())
            m_app->addFilesAndPlay(urls);
    });
    connect(folderBtn, &QPushButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(
            this, QStringLiteral("添加文件夹"));
        if (!dir.isEmpty())
            m_app->playlist()->addFolderPath(dir);
    });
    connect(clearBtn, &QPushButton::clicked, m_app->playlist(),
            &PlaylistModel::clear);

    // 中央：歌词大屏 + VU 条 + 波形
    auto *center = new QVBoxLayout;
    center->setSpacing(6);
    m_lyrics = new LyricsWidget;
    m_lyrics->setModel(m_app->lyrics());
    center->addWidget(m_lyrics, 1);
    auto *meterHead = new QHBoxLayout;
    meterHead->addWidget(makeLabel(QStringLiteral("POWER · DUAL VU METERS"),
                                   10, theme::signal(), false, true));
    meterHead->addStretch();
    meterHead->addWidget(makeLabel(QStringLiteral("HI-RES · BALLISTIC"),
                                   10, theme::muted(), false, true));
    center->addLayout(meterHead);
    m_meter = new LevelMeterWidget;
    center->addWidget(m_meter);
    auto *waveRow = new QHBoxLayout;
    m_posLabel = makeLabel(QStringLiteral("00:00"), 11, theme::signal(), false, true);
    m_durLabel = makeLabel(QStringLiteral("00:00"), 11, theme::signal(), false, true);
    m_wave = new WaveformWidget;
    waveRow->addWidget(m_posLabel);
    waveRow->addWidget(m_wave, 1);
    waveRow->addWidget(m_durLabel);
    center->addLayout(waveRow);
    middle->addLayout(center, 1);

    // 右栏
    auto *right = new QVBoxLayout;
    right->setSpacing(6);
    auto *cdHead = new QHBoxLayout;
    cdHead->addWidget(makeLabel(QStringLiteral("● CD-CHAMBER / MASTER"),
                                10, theme::signal(), false, true));
    cdHead->addStretch();
    cdHead->addWidget(makeLabel(QStringLiteral("LASER READING"),
                                10, theme::muted(), false, true));
    right->addLayout(cdHead);
    auto *cdRow = new QHBoxLayout;
    m_disc = new DiscWidget;
    m_disc->setFixedSize(140, 140);
    m_coverSquare = new QLabel;
    m_coverSquare->setFixedSize(140, 140);
    m_coverSquare->setStyleSheet(QStringLiteral("background:#1A1D24;border:1px solid #2A2E38;"));
    m_coverSquare->setAlignment(Qt::AlignCenter);
    cdRow->addWidget(m_disc);
    cdRow->addWidget(m_coverSquare);
    cdRow->addStretch();
    right->addLayout(cdRow);
    m_tagLabel = makeLabel(QString(), 11, theme::signal(), false, true);
    right->addWidget(m_tagLabel);
    right->addWidget(makeLabel(QStringLiteral("● AUDIO METADATA"),
                               10, theme::gold(), false, true));
    m_metaLabel = makeLabel(QString(), 12, theme::ink());
    m_metaLabel->setTextFormat(Qt::RichText);
    right->addWidget(m_metaLabel);
    right->addWidget(makeLabel(QStringLiteral("● DUAL ANALOG VU        L / R STEREO"),
                               10, theme::signal(), false, true));
    auto *vuRow = new QHBoxLayout;
    m_vuL = new AnalogVuWidget;
    m_vuR = new AnalogVuWidget;
    vuRow->addWidget(panelBox(m_vuL), 1);
    vuRow->addWidget(panelBox(m_vuR), 1);
    right->addLayout(vuRow);
    right->addWidget(makeLabel(QStringLiteral("● RTA-3100 / FFT SPECTRUM   32-BAND"),
                               10, theme::signal(), false, true));
    m_spectrum = new SpectrumWidget;
    right->addWidget(panelBox(m_spectrum), 1);
    auto *rightWidget = new QWidget;
    rightWidget->setLayout(right);
    rightWidget->setFixedWidth(320);
    middle->addWidget(rightWidget);
    root->addLayout(middle, 1);

    // 底栏：左信息 / 中央播放键居中 / 右音量
    auto *bottom = new QHBoxLayout;
    auto *bottomLeft = new QHBoxLayout;
    auto *bottomRight = new QHBoxLayout;
    auto *gearBtn = makeButton(QStringLiteral("⚙"));
    gearBtn->setFont(theme::uiFont(16));
    gearBtn->setFixedSize(40, 36);
    gearBtn->setToolTip(QStringLiteral("设置"));
    bottomLeft->addWidget(gearBtn);
    connect(gearBtn, &QPushButton::clicked, this, [this] {
        if (!m_settingsPanel) {
            m_settingsPanel = new SettingsPanel(m_app, this);
            connect(m_settingsPanel, &SettingsPanel::openEqRequested, this,
                    &MainWindow::openEqPanel);
        }
        m_settingsPanel->show();
        m_settingsPanel->raise();
        m_settingsPanel->activateWindow();
    });
    m_vocalBtn = makeButton(QStringLiteral("VOCAL"));
    m_eqBtn = makeButton(QStringLiteral("EQ OFF"));
    bottomLeft->addWidget(m_vocalBtn);
    bottomLeft->addWidget(m_eqBtn);
    m_trackLabel = makeLabel(QStringLiteral("TRACK -- / --"), 11, theme::muted(), false, true);
    m_timeLabel = makeLabel(QStringLiteral("00:00"), 20, theme::signal(), true, true);
    m_rateLabel = makeLabel(QString(), 11, theme::gold(), false, true);
    bottomLeft->addWidget(m_trackLabel);
    bottomLeft->addWidget(m_timeLabel);
    bottomLeft->addWidget(m_rateLabel);
    auto *bottomLeftW = new QWidget;
    bottomLeftW->setLayout(bottomLeft);
    bottomLeftW->setFixedWidth(512);
    bottom->addWidget(bottomLeftW);
    bottom->addStretch(1);
    auto *prevBtn = makeButton(QStringLiteral("⏮"));
    m_playBtn = makeButton(QStringLiteral("▶"));
    auto *nextBtn = makeButton(QStringLiteral("⏭"));
    m_repeatBtn = makeButton(QStringLiteral("列表循环"));
    prevBtn->setFixedSize(48, 40);
    m_playBtn->setFixedSize(56, 44);
    m_playBtn->setFont(theme::uiFont(18, true));
    nextBtn->setFixedSize(48, 40);
    bottom->addWidget(prevBtn);
    bottom->addWidget(m_playBtn);
    bottom->addWidget(nextBtn);
    bottom->addWidget(m_repeatBtn);
    bottom->addStretch(1);
    bottomRight->addStretch();
    bottomRight->addWidget(makeLabel(QStringLiteral("VOLUME"), 10, theme::muted(), false, true));
    m_volume = new QSlider(Qt::Horizontal);
    m_volume->setRange(0, 100);
    m_volume->setFixedWidth(130);
    m_volume->setStyleSheet(QStringLiteral(
        "QSlider::groove:horizontal{height:4px;background:#2A2E38;border-radius:2px;}"
        "QSlider::handle:horizontal{width:12px;height:12px;margin:-4px 0;"
        "background:#3DDBD9;border-radius:6px;}"));
    bottomRight->addWidget(m_volume);
    auto *bottomRightW = new QWidget;
    bottomRightW->setLayout(bottomRight);
    bottomRightW->setFixedWidth(512);
    bottom->addWidget(bottomRightW);
    root->addLayout(bottom);

    setCentralWidget(central);
    connect(prevBtn, &QPushButton::clicked, m_app, &AppController::playPrevious);
    connect(nextBtn, &QPushButton::clicked, m_app, &AppController::playNext);
    connect(m_playBtn, &QPushButton::clicked, m_app, &AppController::togglePlayPause);
    connect(m_repeatBtn, &QPushButton::clicked, m_app, &AppController::cycleRepeatMode);
}

void MainWindow::connectSignals()
{
    PlayerEngine *player = m_app->player();
    PlaylistModel *playlist = m_app->playlist();
    connect(player, &PlayerEngine::fileChanged, this, [this] {
        refreshTrackInfo();
        m_waveform->scan(m_app->player()->currentPath());
    });
    connect(player, &PlayerEngine::stateChanged, this, [this] {
        refreshTransport();
        updateMeterTimer();
    });
    connect(player, &PlayerEngine::positionChanged, this, [this] {
        // 250ms 粗进度：时间标签（仪表 tick 里另有实时进度）
        if (!m_app->player()->playing())
            onMeterTick();
    });
    connect(player, &PlayerEngine::volumeChanged, this, [this] {
        m_volume->setValue(int(m_app->player()->volume() * 100));
    });
    connect(m_volume, &QSlider::valueChanged, this, [this](int v) {
        m_app->player()->setVolume(v / 100.0);
    });
    connect(m_app, &AppController::currentChanged, this,
            &MainWindow::refreshTrackInfo);
    connect(m_app, &AppController::repeatModeChanged, this,
            &MainWindow::refreshTransport);
    connect(playlist, &PlaylistModel::countChanged, this, [this] {
        m_countLabel->setText(QStringLiteral("曲目 %1")
                                  .arg(m_app->playlist()->totalCount()));
        refreshTransport();
    });
    connect(playlist, &PlaylistModel::currentIndexChanged, this, [this] {
        const int row = m_app->playlist()->currentRow();
        if (row >= 0)
            m_list->scrollTo(m_app->playlist()->index(row));
        refreshTransport();
    });
    connect(m_list, &QListView::doubleClicked, this,
            [this](const QModelIndex &idx) { m_app->playAtRow(idx.row()); });
    connect(m_search, &QLineEdit::textChanged, playlist, &PlaylistModel::setFilter);
    connect(m_wave, &WaveformWidget::seekRequested, this, [this](double ratio) {
        PlayerEngine *p = m_app->player();
        if (p->duration() > 0)
            p->seek(ratio * p->duration());
    });
    connect(m_lyrics, &LyricsWidget::seekRequested, this,
            [this](double sec) {
                m_app->player()->seek(
                    qMax(0.0, sec - m_app->lyricsOffsetMs() / 1000.0));
            });
    connect(m_waveform, &WaveformScanner::peaksChanged, this, [this] {
        m_wave->setPeaks(m_waveform->peaks());
    });
    connect(m_waveform, &WaveformScanner::scanningChanged, this, [this] {
        m_wave->setScanning(m_waveform->scanning());
    });
    connect(m_vocalBtn, &QPushButton::clicked, player,
            &PlayerEngine::toggleVocal);
    connect(m_eqBtn, &QPushButton::clicked, this, &MainWindow::openEqPanel);
    connect(player, &PlayerEngine::eqChanged, this, [this] {
        PlayerEngine *p = m_app->player();
        const bool vocal = p->eqEnabled() && p->eqPreset() == 1;
        m_eqBtn->setText(p->eqEnabled() ? QStringLiteral("EQ ON")
                                        : QStringLiteral("EQ OFF"));
        m_eqBtn->setStyleSheet(p->eqEnabled()
            ? QStringLiteral("QPushButton{background:#1A1D24;color:#3DDBD9;"
                             "border:1px solid #3DDBD9;border-radius:3px;"
                             "padding:4px 10px;}")
            : theme::buttonStyle());
        m_vocalBtn->setStyleSheet(vocal
            ? QStringLiteral("QPushButton{background:#4A141C;color:#ECEAE6;"
                             "border:1px solid #D42B3A;border-radius:3px;"
                             "padding:4px 10px;}")
            : theme::buttonStyle());
    });
    connect(m_app, &AppController::settingsChanged, this,
            &MainWindow::applySettings);
    applySettings();
    m_volume->setValue(int(player->volume() * 100));
    m_waveform->scan(player->currentPath());
}

void MainWindow::applySettings()
{
    m_lyrics->setFontSize(m_app->lyricsFontSize());
    m_lyrics->setCurrentColor(QColor(m_app->lyricsColor()));
}

void MainWindow::openEqPanel()
{
    if (!m_eqPanel)
        m_eqPanel = new EqPanel(m_app->player(), this);
    m_eqPanel->show();
    m_eqPanel->raise();
    m_eqPanel->activateWindow();
}

void MainWindow::loadCover(const QString &path, const QByteArray &data)
{
    // 内嵌封面优先于同目录图片；key 含数据大小防同路径切歌不刷新
    const QString key = path + QLatin1Char('|') + QString::number(data.size());
    if (key == m_coverKeyLoaded)
        return;
    m_coverKeyLoaded = key;
    m_coverPixmap = QPixmap();
    QPixmap pm;
    if (!data.isEmpty())
        pm.loadFromData(data);
    if (pm.isNull() && !path.isEmpty())
        pm.load(path);
    if (!pm.isNull())
        m_coverPixmap = pm.scaled(640, 640, Qt::KeepAspectRatio,
                                  Qt::SmoothTransformation);
    auto thumb = [this](int side) {
        if (m_coverPixmap.isNull())
            return QPixmap();
        const QPixmap scaled = m_coverPixmap.scaled(
            side, side, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
        return scaled.copy((scaled.width() - side) / 2,
                           (scaled.height() - side) / 2, side, side);
    };
    m_coverThumb->setPixmap(thumb(58));
    m_coverSquare->setPixmap(thumb(140));
    if (m_coverPixmap.isNull()) {
        m_coverThumb->setText(QStringLiteral("JT"));
        m_coverSquare->setText(QStringLiteral("JT"));
    }
    m_lyrics->setCover(m_coverPixmap);
}

void MainWindow::refreshTrackInfo()
{
    PlayerEngine *p = m_app->player();
    const QString title = m_app->currentTitle();
    const QString artist = m_app->currentArtist();
    const QString album = m_app->currentAlbum();
    m_titleLabel->setText(title.isEmpty() ? QStringLiteral("—") : title);
    m_artistLabel->setText(artist);
    m_nowPlaying->setText(title.isEmpty() ? QString()
        : QStringLiteral("正在播放：%1%2").arg(title,
              artist.isEmpty() ? QString() : QStringLiteral(" - ") + artist));
    QStringList badges;
    if (p->lossless())
        badges << QStringLiteral("HI-FI 无损");
    if (!p->formatName().isEmpty())
        badges << p->formatName();
    if (p->sampleRate() > 0)
        badges << QStringLiteral("%1kHz").arg(p->sampleRate() / 1000.0, 0, 'f', 1);
    m_badgeLabel->setText(badges.join(QStringLiteral("  ")));
    QStringList tags;
    if (!p->formatName().isEmpty()) tags << p->formatName();
    if (p->lossless()) tags << QStringLiteral("lossless");
    if (p->sampleRate() > 0) tags << QString::number(p->sampleRate());
    if (p->bitDepth() > 0) tags << QStringLiteral("%1bit").arg(p->bitDepth());
    m_tagLabel->setText(tags.join(QStringLiteral("   ")));
    auto row = [](const QString &k, const QString &v) {
        return QStringLiteral("<tr><td style='color:#8B909A'>%1</td>"
                              "<td align='right'>%2</td></tr>")
            .arg(k, v.isEmpty() ? QStringLiteral("—") : v.toHtmlEscaped());
    };
    m_metaLabel->setText(QStringLiteral("<table width='100%'>%1%2%3%4%5%6%7%8</table>")
        .arg(row(QStringLiteral("曲目名称"), title),
             row(QStringLiteral("主唱歌手"), artist),
             row(QStringLiteral("所属专辑"), album),
             row(QStringLiteral("音频编码"),
                 p->codecName().isEmpty() ? p->formatName()
                     : QStringLiteral("%1 (%2)").arg(p->formatName(),
                                                     p->codecName())),
             row(QStringLiteral("采样频率"),
                 p->sampleRate() ? QStringLiteral("%1 Hz").arg(p->sampleRate()) : QString()),
             row(QStringLiteral("码率 / 位深"),
                 p->bitrateKbps() ? QStringLiteral("%1 kbps · %2-bit")
                                        .arg(p->bitrateKbps()).arg(p->bitDepth())
                                  : QString()),
             row(QStringLiteral("输出设备"), QStringLiteral("系统默认")),
             row(QStringLiteral("音质等级"),
                 p->lossless() ? QStringLiteral("LOSSLESS") : QString())));
    m_rateLabel->setText(p->bitrateKbps()
        ? QStringLiteral("%1 KBPS  %2").arg(p->bitrateKbps()).arg(p->formatName())
        : QString());
    m_durLabel->setText(theme::fmtTime(p->duration()));
    m_lyrics->setPlaceholder(title, artist);
    loadCover(p->coverPath(), p->coverData());
    refreshTransport();
}

void MainWindow::refreshTransport()
{
    PlayerEngine *p = m_app->player();
    const bool playing = p->playing();
    m_playBtn->setText(playing ? QStringLiteral("❚❚") : QStringLiteral("▶"));
    m_stateLabel->setText(playing ? QStringLiteral("● PLAYING")
                                  : QStringLiteral("● PAUSED"));
    m_disc->setSpinning(playing);
    m_lyrics->setPlaying(playing);
    switch (m_app->repeatMode()) {
    case AppController::RepeatMode::ListLoop:
        m_repeatBtn->setText(QStringLiteral("列表循环")); break;
    case AppController::RepeatMode::RepeatOne:
        m_repeatBtn->setText(QStringLiteral("单曲循环")); break;
    case AppController::RepeatMode::Shuffle:
        m_repeatBtn->setText(QStringLiteral("随机播放")); break;
    }
    const int cur = m_app->playlist()->currentIndex();
    const int total = m_app->playlist()->totalCount();
    m_trackLabel->setText(total > 0
        ? QStringLiteral("TRACK %1 / %2").arg(cur + 1, 2, 10, QLatin1Char('0'))
              .arg(total, 2, 10, QLatin1Char('0'))
        : QStringLiteral("TRACK -- / --"));
    if (!playing) { // 暂停仪表归零，定时器停后无重绘
        m_meter->reset(); m_vuL->reset(); m_vuR->reset(); m_spectrum->reset();
    }
}

void MainWindow::updateMeterTimer()
{
    const bool run = m_app->player()->playing() && isVisible() && !isMinimized();
    if (run && !m_meterTimer.isActive())
        m_meterTimer.start();
    else if (!run)
        m_meterTimer.stop();
}

void MainWindow::onMeterTick()
{
    PlayerEngine *p = m_app->player();
    if (!p->playing()) {
        const double pos = p->positionNow();
        m_posLabel->setText(theme::fmtTime(pos));
        m_timeLabel->setText(theme::fmtTime(pos));
        if (p->duration() > 0)
            m_wave->setProgress(pos / p->duration());
        m_app->lyrics()->setPosition(pos + m_app->lyricsOffsetMs() / 1000.0);
        return;
    }
    const QVariantList levels = p->getLevels();
    const double l = levels.value(0).toDouble();
    const double r = levels.value(1).toDouble();
    m_meter->setLevels(l, r);
    m_vuL->setLevel(l);
    m_vuR->setLevel(r);
    m_spectrum->setValues(p->getSpectrum(32));
    m_disc->advance(3.6); // 20fps * 3.6° = 72°/s
    const double pos = p->positionNow();
    m_posLabel->setText(theme::fmtTime(pos));
    m_timeLabel->setText(theme::fmtTime(pos));
    if (p->duration() > 0)
        m_wave->setProgress(pos / p->duration());
    m_app->lyrics()->setPosition(pos + m_app->lyricsOffsetMs() / 1000.0);
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    m_app->saveState();
    QMainWindow::closeEvent(e);
}
void MainWindow::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->mimeData()->hasUrls())
        e->acceptProposedAction();
}
void MainWindow::dropEvent(QDropEvent *e)
{
    QList<QUrl> urls;
    for (const QUrl &u : e->mimeData()->urls())
        if (u.isLocalFile())
            urls.append(u);
    if (!urls.isEmpty())
        m_app->addFilesAndPlay(urls);
}
void MainWindow::keyPressEvent(QKeyEvent *e)
{
    switch (e->key()) {
    case Qt::Key_Space:
        if (!m_search->hasFocus()) m_app->togglePlayPause();
        break;
    case Qt::Key_Delete: {
        QVariantList rows;
        for (const QModelIndex &idx : m_list->selectionModel()->selectedIndexes())
            rows.append(idx.row());
        if (!rows.isEmpty())
            m_app->playlist()->removeRowsAt(rows);
        break;
    }
    case Qt::Key_Left:
        m_app->player()->seek(qMax(0.0, m_app->player()->positionNow() - 5));
        break;
    case Qt::Key_Right:
        m_app->player()->seek(m_app->player()->positionNow() + 5);
        break;
    default:
        QMainWindow::keyPressEvent(e);
    }
}
void MainWindow::showEvent(QShowEvent *e)
{
    QMainWindow::showEvent(e);
    updateMeterTimer();
}
void MainWindow::hideEvent(QHideEvent *e)
{
    m_meterTimer.stop();
    QMainWindow::hideEvent(e);
}
void MainWindow::changeEvent(QEvent *e)
{
    QMainWindow::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange)
        updateMeterTimer();
}
