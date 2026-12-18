#include "PlaybackBar.h"
#include "../../common/theme/ReviewStyle.h"
#include <QGridLayout>
#include "CommandPresentation.h"

#include "playback/api/IPlaybackService.h"
#include "playback/api/Timecode.h"

#include <QHBoxLayout>
#include <QApplication>
#include <QActionGroup>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionSlider>
#include <QPainterPath>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QTimer>
#include <QVariant>
#include <cmath>
#include <limits>

namespace cgplay {

using review::Glyph;
namespace {

// A configured foreground can be indistinguishable from the composited
// button surface. Keep it when readable, otherwise use the higher contrast.
QColor playForeground(const QColor& surface, const QColor& requested)
{
    const auto luminance = [](const QColor& c) {
        const auto linear = [](double v) {
            return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear(c.redF()) + 0.7152 * linear(c.greenF()) + 0.0722 * linear(c.blueF());
    };
    const double bg = luminance(surface);
    const double fg = luminance(requested);
    if (requested.alpha() == 255 && (qMax(bg, fg) + 0.05) >= 4.5 * (qMin(bg, fg) + 0.05))
        return requested;
    const double blackContrast = (bg + 0.05) / 0.05;
    const double whiteContrast = 1.05 / (bg + 0.05);
    return blackContrast > whiteContrast ? QColor(Qt::black) : QColor(Qt::white);
}

QString normalizeTranslationMode(const QString& modeId)
{
    const QString normalized = modeId.trimmed().toLower();
    if (normalized == QStringLiteral("high-quality") ||
        normalized == QStringLiteral("manual-high-quality")) {
        return QStringLiteral("high-quality");
    }
    return QStringLiteral("quick-playback");
}

QString translationModeLabel(const QString& modeId)
{
    return normalizeTranslationMode(modeId) == QStringLiteral("high-quality")
        ? QString::fromUtf8(u8"高质")
        : QString::fromUtf8(u8"快速");
}

QString speedLabel(double multiplier)
{
    return QStringLiteral("%1x").arg(multiplier, 0, 'f', multiplier < 1.0 ? 2 : 1);
}

class VolumePopupWidget final : public QWidget
{
public:
    explicit VolumePopupWidget(QWidget* parent)
        : QWidget(parent, Qt::Popup | Qt::FramelessWindowHint)
    {
        setObjectName(QStringLiteral("PlaybackBarVolumePopup"));
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_NoSystemBackground, true);
        setAutoFillBackground(false);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(18, 23, 29, 230));
        painter.drawRoundedRect(rect().adjusted(0, 0, -1, -1), 7, 7);
    }
};

class SmoothVolumeSlider : public QSlider
{
public:
    explicit SmoothVolumeSlider(QWidget* parent = nullptr)
        : QSlider(Qt::Horizontal, parent)
    {
        setFocusPolicy(Qt::NoFocus);
        setMouseTracking(true);
        setTracking(true);
        setSingleStep(1);
        setPageStep(25);
    }

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) {
            _setValueFromPosition(event->position().toPoint());
            event->accept();
            return;
        }
        QSlider::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (event->buttons() & Qt::LeftButton) {
            _setValueFromPosition(event->position().toPoint());
            event->accept();
            return;
        }
        QSlider::mouseMoveEvent(event);
    }

private:
    void _setValueFromPosition(const QPoint& pos)
    {
        QStyleOptionSlider opt;
        initStyleOption(&opt);
        const QRect groove = style()->subControlRect(
            QStyle::CC_Slider, &opt, QStyle::SC_SliderGroove, this);
        const QRect handle = style()->subControlRect(
            QStyle::CC_Slider, &opt, QStyle::SC_SliderHandle, this);

        const int sliderMin = groove.x();
        const int sliderMax = groove.right() - handle.width() + 1;
        const int x = qBound(sliderMin, pos.x() - handle.width() / 2, sliderMax);
        const int span = qMax(1, sliderMax - sliderMin);
        const double ratio = static_cast<double>(x - sliderMin) / static_cast<double>(span);
        setSliderPosition(minimum() + qRound(ratio * (maximum() - minimum())));
    }
};

} // namespace

PlaybackBar::PlaybackBar(std::shared_ptr<IPlaybackService> playback, QWidget* parent)
    : QWidget(parent)
    , _playback(std::move(playback))
{
    setFixedHeight(70);
    auto* layout = new QGridLayout(this);
    layout->setContentsMargins(21, 0, 21, 0);
    layout->setHorizontalSpacing(10);
    _readout = new QHBoxLayout;
    _readout->setSpacing(12);
    auto* transport = new QHBoxLayout;
    transport->setSpacing(24);
    auto* controls = new QHBoxLayout;
    controls->setSpacing(10);
    layout->addLayout(_readout,0,0,Qt::AlignLeft|Qt::AlignVCenter);
    layout->addLayout(transport,0,1,Qt::AlignCenter);
    layout->addLayout(controls,0,2,Qt::AlignRight|Qt::AlignVCenter);
    layout->setColumnStretch(0,1);
    layout->setColumnStretch(2,1);
    _first = _makeBtn({}, QStringLiteral("跳到开头"), 38);
    _first->setObjectName(QStringLiteral("PlaybackBarGotoStart"));
    _first->setProperty("commandId",QStringLiteral("playback.gotoStart"));
    _last = _makeBtn({}, QStringLiteral("跳到结尾"), 38);
    _last->setObjectName(QStringLiteral("PlaybackBarGotoEnd"));
    _last->setProperty("commandId",QStringLiteral("playback.gotoEnd"));
    connect(_first, &QToolButton::clicked, this, [this] { if (_playback) _playback->gotoStart(); });
    connect(_last, &QToolButton::clicked, this, [this] { if (_playback) _playback->gotoEnd(); });
    transport->addWidget(_first);

    _btnPrev = _makeBtn(QString(), QString::fromUtf8("后退"), 30);
    _btnPrev->setObjectName(QStringLiteral("PlaybackBarPreviousFrame"));
    _btnPrev->setProperty("commandId", QStringLiteral("playback.previousFrame"));
    transport->addWidget(_btnPrev);

    _btnPlay = _makeBtn(QString(), QString::fromUtf8("播放 / 暂停"), 36, true);
    _btnPlay->setObjectName(QStringLiteral("PlaybackBarPlayToggle"));
    _btnPlay->setProperty("commandId", QStringLiteral("playback.toggle"));
    _btnPlay->installEventFilter(this);
    const auto refreshPress = [this] {
        if (_playPressedColor != (_btnPlay->underMouse() ? _playHoverColor : _playColor))
            _refreshPlayGlyph();
    };
    // Keep visual state on the button. The host disconnects the bar's
    // action handlers when routing clicks through the command dispatcher.
    connect(_btnPlay, &QToolButton::pressed, _btnPlay, refreshPress);
    connect(_btnPlay, &QToolButton::released, _btnPlay, refreshPress);
    transport->addWidget(_btnPlay);

    _btnNext = _makeBtn(QString(), QString::fromUtf8("前进"), 30);
    _btnNext->setObjectName(QStringLiteral("PlaybackBarNextFrame"));
    _btnNext->setProperty("commandId", QStringLiteral("playback.nextFrame"));
    transport->addWidget(_btnNext);
    transport->addWidget(_last);

    _btnNavigationStep = _makeBtn(QString(), QStringLiteral("快进 / 后退步长"), 32);
    _btnNavigationStep->setObjectName(QStringLiteral("PlaybackBarNavigationStep"));
    _btnNavigationStep->setFixedWidth(62);
    _btnNavigationStep->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _btnNavigationStep->setPopupMode(QToolButton::InstantPopup);
    auto* navigationMenu = new QMenu(_btnNavigationStep);
    auto* navigationGroup = new QActionGroup(navigationMenu);
    navigationGroup->setExclusive(true);
    for (const bool seconds : {true, false}) {
        if (!seconds) navigationMenu->addSeparator();
        for (const int amount : {1, 5, 10}) {
            auto* action = navigationMenu->addAction(QStringLiteral("%1 %2")
                .arg(amount).arg(seconds ? QStringLiteral("秒") : QStringLiteral("帧")));
            action->setObjectName(QStringLiteral("PlaybackBarNavigation%1%2")
                .arg(seconds ? QStringLiteral("Seconds") : QStringLiteral("Frames")).arg(amount));
            action->setCheckable(true);
            action->setProperty("navigationSeconds", seconds);
            action->setProperty("navigationAmount", amount);
            navigationGroup->addAction(action);
            connect(action, &QAction::triggered, this, [this, seconds, amount] {
                setNavigationStep(seconds, amount);
            });
        }
    }
    _btnNavigationStep->setMenu(navigationMenu);
    _btnNavigationStep->hide();
    _refreshNavigationStep();


    _lblFrame = new QToolButton(this);
    _lblFrame->setObjectName(QStringLiteral("PlaybackBarTimeDisplay"));
    _lblFrame->setText(QStringLiteral("00:00:00:00"));
    _lblFrame->setFocusPolicy(Qt::NoFocus);
    _lblFrame->setCursor(Qt::PointingHandCursor);
    _lblFrame->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _lblFrame->setMinimumSize(154,38);
    _readout->addWidget(_lblFrame);
    connect(_lblFrame, &QToolButton::clicked, this, [this] { setDisplaySeconds(!_displaySeconds); });
    _refreshTimeDisplay();


    _btnTranslation = _makeBtn(QString::fromUtf8("译"), QString::fromUtf8("启动翻译"), 30);
    _btnTranslation->setObjectName(QStringLiteral("PlaybackBarTranslationToggle"));
    _btnTranslation->setProperty("commandId", QStringLiteral("translation.toggle"));
    _btnTranslation->setFixedSize(40, 32);
    _btnTranslation->setCheckable(true);
    _btnTranslation->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _btnTranslation->hide();
    connect(_btnTranslation, &QToolButton::toggled, this, &PlaybackBar::translationVisibilityToggled);

    _btnTranslationMode = _makeBtn(QString(), QString::fromUtf8(u8"翻译模式"), 30);
    _btnTranslationMode->setObjectName(QStringLiteral("PlaybackBarTranslationMode"));
    _btnTranslationMode->setProperty("commandId", QStringLiteral("translation.mode"));
    _btnTranslationMode->setFixedSize(40, 32);
    _btnTranslationMode->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _btnTranslationMode->setPopupMode(QToolButton::InstantPopup);
    auto* modeMenu = new QMenu(_btnTranslationMode);
    auto* modeGroup = new QActionGroup(modeMenu);
    modeGroup->setExclusive(true);
    _actQuickMode = modeMenu->addAction(QString::fromUtf8(u8"快速播放"));
    _actQuickMode->setObjectName(QStringLiteral("PlaybackBarTranslationModeQuick"));
    _actQuickMode->setCheckable(true);
    _actQuickMode->setData(QStringLiteral("quick-playback"));
    modeGroup->addAction(_actQuickMode);
    _actHighQualityMode = modeMenu->addAction(QString::fromUtf8(u8"高质量翻译"));
    _actHighQualityMode->setObjectName(QStringLiteral("PlaybackBarTranslationModeHighQuality"));
    _actHighQualityMode->setCheckable(true);
    _actHighQualityMode->setData(QStringLiteral("high-quality"));
    modeGroup->addAction(_actHighQualityMode);
    connect(modeGroup, &QActionGroup::triggered, this, [this](QAction* action) {
        if (!action) {
            return;
        }
        const QString normalized = normalizeTranslationMode(action->data().toString());
        if (_translationMode == normalized) {
            _updateTranslationModeButton();
            return;
        }
        _translationMode = normalized;
        _updateTranslationModeButton();
        Q_EMIT translationModeChanged(_translationMode);
    });
    _btnTranslationMode->setMenu(modeMenu);
    _btnTranslationMode->hide();
    _updateTranslationModeButton();

    _btnSpeed = _makeBtn(speedLabel(_playback ? _playback->speedMultiplier() : 1.0), QStringLiteral("播放倍速"), 48);
    _btnSpeed->setObjectName(QStringLiteral("PlaybackBarSpeed"));
    _btnSpeed->setProperty("commandId", QStringLiteral("playback.setSpeed"));
    _btnSpeed->setFixedSize(40, 32);
    _btnSpeed->setToolTip(QString::fromUtf8(u8"播放倍速"));
    _btnSpeed->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _btnSpeed->setPopupMode(QToolButton::InstantPopup);
    auto* speedMenu = new QMenu(_btnSpeed);
    const QList<double> speedOptions = {0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 4.0, 8.0};
    for (const double multiplier : speedOptions) {
        auto* action = speedMenu->addAction(speedLabel(multiplier));
        connect(action, &QAction::triggered, this, [this, multiplier] {
            if (_playback) {
                const double mediaFps = _playback->fps() > 0.0 ? _playback->fps() : 24.0;
                _playback->setSpeed(mediaFps * multiplier);
            }
        });
    }
    _btnSpeed->setMenu(speedMenu);
    _btnSpeed->setFixedSize(63,36);

    _btnLoop = _makeBtn("LP", QString::fromUtf8("循环模式"), 30);
    _btnLoop->setFixedSize(40, 32);
    _btnLoop->setObjectName(QStringLiteral("PlaybackBarLoop"));
    _btnLoop->setProperty("commandId", QStringLiteral("playback.loop"));


    _btnMute = _makeBtn(QString(), QString::fromUtf8("静音"), 29);
    const bool initiallyMuted = _playback && _playback->isMuted();
    _btnMute->setObjectName(QStringLiteral("PlaybackBarMute"));
    _btnMute->setProperty("commandId", QStringLiteral("audio.openVolume"));
    _btnMute->setProperty("cgplay.preserveStateIcon", true);
    // The main speaker button only opens the volume popup. Mute selection is
    // represented by the popup action, so this button must not take on the
    // global checked/accent background.
    _btnMute->setCheckable(false);
    _more = _makeBtn({}, QStringLiteral("播放步长与字幕翻译"), 34);
    _more->setObjectName(QStringLiteral("PlaybackBarMore"));
    auto* menu = new QMenu(_more);
    _more->setMenu(menu);
    _more->setPopupMode(QToolButton::InstantPopup);
    navigationMenu->setTitle(QStringLiteral("快进 / 后退步长"));
    menu->addMenu(navigationMenu);
    auto* toggle = menu->addAction(QStringLiteral("显示翻译字幕"));
    toggle->setCheckable(true);
    toggle->setObjectName(QStringLiteral("ReviewTranslationToggle"));
    connect(toggle, &QAction::triggered, _btnTranslation, &QToolButton::click);
    connect(menu, &QMenu::aboutToShow, this, [this,toggle,navigationMenu] {
        toggle->setChecked(translationVisible());
        navigationMenu->setTitle(QStringLiteral("快进 / 后退步长  ·  %1").arg(_btnNavigationStep->text()));
    });
    modeMenu->setTitle(QStringLiteral("翻译模式"));
    menu->addMenu(modeMenu);
    controls->addWidget(_more);
    controls->addWidget(_btnLoop);
    controls->addWidget(_btnSpeed);
    controls->addWidget(_btnMute);
    _inlineVolume = new SmoothVolumeSlider(this);
    _inlineVolume->setObjectName(QStringLiteral("PlaybackBarInlineVolume"));
    _inlineVolume->setAccessibleName(QStringLiteral("播放音量"));
    _inlineVolume->setRange(0,1000);
    _inlineVolume->setFixedSize(104,32);
    controls->addWidget(_inlineVolume);
    _expand = _makeBtn({},QStringLiteral("全屏"),36);
    _expand->setObjectName(QStringLiteral("PlaybackBarFullscreen"));
    _expand->setProperty("commandId",QStringLiteral("view.fullscreen"));
    controls->addWidget(_expand);
    connect(_expand, &QToolButton::clicked, this, &PlaybackBar::fullscreenRequested);

    auto* volumePopup = new VolumePopupWidget(this);
    volumePopup->setProperty("cgplay.commandPresentation.owner", QVariant::fromValue<QObject*>(this));
    volumePopup->setStyleSheet(QStringLiteral(
        "QToolButton#PlaybackBarMutePopup{background:transparent;color:#F4F7FB;border:0;"
        "padding:6px 10px;text-align:left;}"
        "QToolButton#PlaybackBarMutePopup:checked{color:#FFFFFF;background:rgba(255,138,61,51);}"));
    auto* volumeLayout = new QHBoxLayout(volumePopup);
    volumeLayout->setContentsMargins(8, 5, 8, 5);
    volumeLayout->setSpacing(8);
    auto* volumeLabel = new QLabel(QStringLiteral("100%"), volumePopup);
    volumeLabel->setMinimumWidth(38);
    volumeLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    volumeLabel->setStyleSheet(QStringLiteral("color:#F4F7FB;font-size:11px;font-weight:700;"));

    _volSlider = new SmoothVolumeSlider(volumePopup);
    _volSlider->setRange(0, 1000);
    _pendingVolumeValue = _playback ? qBound(0,qRound(_playback->getVolume()*1000.f),1000) : 1000;
    _volSlider->setValue(_pendingVolumeValue);
    _inlineVolume->setValue(_pendingVolumeValue);
    volumeLabel->setText(QStringLiteral("%1%").arg(qRound(_pendingVolumeValue/10.)));
    connect(_inlineVolume,&QSlider::valueChanged,_volSlider,&QSlider::setValue);
    connect(_volSlider,&QSlider::valueChanged,_inlineVolume,&QSlider::setValue);
    connect(_inlineVolume,&QSlider::sliderReleased,this,&PlaybackBar::_applyPendingVolume);
    _volSlider->setFixedWidth(150);
    _volSlider->setMinimumHeight(28);
    volumeLayout->addWidget(_volSlider);
    volumeLayout->addWidget(volumeLabel);
    auto* mutePopupButton = new QToolButton(volumePopup);
    mutePopupButton->setObjectName(QStringLiteral("PlaybackBarMutePopup"));
    mutePopupButton->setProperty("commandId", QStringLiteral("audio.toggleMute"));
    mutePopupButton->setText(QString::fromUtf8(u8"静音"));
    mutePopupButton->setCheckable(true);
    mutePopupButton->setChecked(initiallyMuted);
    volumeLayout->addWidget(mutePopupButton);
    connect(_btnMute, &QToolButton::clicked, this, [this, volumePopup, mutePopupButton] {
        mutePopupButton->setChecked(_playback && _playback->isMuted());
        volumePopup->adjustSize();
        const QPoint global = _btnMute->mapToGlobal(
            QPoint(_btnMute->width() - volumePopup->width(), -volumePopup->height() - 4));
        volumePopup->move(global);
        volumePopup->show();
        volumePopup->raise();
    });

    if (_playback) {
        _volumeApplyTimer = new QTimer(this);
        _volumeApplyTimer->setSingleShot(true);
        _volumeApplyTimer->setTimerType(Qt::PreciseTimer);
        connect(_volumeApplyTimer, &QTimer::timeout, this, &PlaybackBar::_applyPendingVolume);

        connect(_btnPlay, &QToolButton::clicked, this, [this] { _playback->togglePlay(); });
        connect(_btnPrev, &QToolButton::clicked, this, [this] { _playback->seekRelative(-navigationStepFrames()); });
        connect(_btnNext, &QToolButton::clicked, this, [this] { _playback->seekRelative(navigationStepFrames()); });
        connect(mutePopupButton, &QToolButton::clicked, this, [this, mutePopupButton] {
            _playback->setMute(mutePopupButton->isChecked());
        });
        connect(_playback->signalProxy(), &PlaybackServiceSignals::playbackStateChanged, this, &PlaybackBar::_onStateChanged);

        connect(_volSlider, &QSlider::valueChanged, this, &PlaybackBar::_queueVolumeValue);
        connect(_volSlider, &QSlider::sliderReleased, this, &PlaybackBar::_applyPendingVolume);
        connect(_volSlider, &QSlider::valueChanged, this, [volumeLabel](int value) {
            volumeLabel->setText(QStringLiteral("%1%").arg(qRound(value / 10.0)));
        });

        connect(_playback->signalProxy(), &PlaybackServiceSignals::volumeChanged, this, [this, volumeLabel](float value) {
            if (_volSlider->isSliderDown() || _inlineVolume->isSliderDown()) {
                return;
            }
            _pendingVolumeValue = qBound(0, qRound(value * 1000.0f), 1000);
            const QSignalBlocker block(_inlineVolume);
            _inlineVolume->setValue(_pendingVolumeValue);
            volumeLabel->setText(QStringLiteral("%1%").arg(qRound(_pendingVolumeValue / 10.0)));
            if (_volSlider->value() != _pendingVolumeValue) {
                _volSlider->blockSignals(true);
                _volSlider->setValue(_pendingVolumeValue);
                _volSlider->blockSignals(false);
            }
        });

        connect(_playback->signalProxy(), &PlaybackServiceSignals::muteChanged, this, [this](bool muted) {
            const QIcon stateIcon = review::icon(muted ? Glyph::Muted : Glyph::Speaker);
            _btnMute->setIcon(stateIcon);
            _btnMute->setProperty("cgplay.originalIcon", QVariant::fromValue(stateIcon));
            _btnMute->setProperty("cgplay.lastStyledIconKey", QVariant());
            updateCommandPresentationState(_btnMute, QStringLiteral("打开音量控制"),
                muted ? QStringLiteral("当前已静音；单击打开音量") : QStringLiteral("单击打开音量"));
        });
        connect(_playback->signalProxy(), &PlaybackServiceSignals::muteChanged, mutePopupButton, &QToolButton::setChecked);

        connect(_playback->signalProxy(), &PlaybackServiceSignals::currentFrameChanged, this, [this](int, int) {
            _refreshTimeDisplay();
        });

        connect(_btnLoop, &QToolButton::clicked, this, [this] {
            if (_playback) {
                _playback->setLoop((_playback->loopMode() + 1) % 3);
            }
        });
        connect(_playback->signalProxy(), &PlaybackServiceSignals::playbackOptionsChanged,
            this, &PlaybackBar::_refreshPlaybackOptions);
    }
    _refreshPlaybackOptions();
    updateCommandPresentationState(_btnMute, QStringLiteral("打开音量控制"),
        initiallyMuted ? QStringLiteral("当前已静音；单击打开音量") : QStringLiteral("单击打开音量"));
    applyReviewStyle();
    _updateResponsiveLayout();
}

PlaybackBar::~PlaybackBar() = default;

void PlaybackBar::setProgressButton(QToolButton* progress)
{
    if (!progress || _progress) return;
    _progress = progress;
    _readout->addWidget(progress);
    progress->setStyleSheet(review::flatButtons(15) + QStringLiteral(
        "QToolButton{padding:0 10px 0 17px;border-radius:0;border-left:1px solid %1;}").arg(review::border().name()));
    _updateResponsiveLayout();
}

void PlaybackBar::applyReviewStyle()
{
    for (auto* button : {_first,_last,_btnPrev,_btnNext,_btnLoop,_btnMute,_more,_expand,_btnSpeed}) {
        button->setStyleSheet(review::flatButtons(15));
        button->setIconSize(QSize(22,22));
    }
    _first->setIcon(review::icon(Glyph::SkipBack));
    _last->setIcon(review::icon(Glyph::SkipNext));
    _btnPrev->setIcon(review::icon(Glyph::Prev));
    _btnNext->setIcon(review::icon(Glyph::Next));
    _btnMute->setIcon(review::icon(_playback && _playback->isMuted()?Glyph::Muted:Glyph::Speaker));
    _expand->setIcon(review::icon(Glyph::Expand));
    _more->setIcon(review::icon(Glyph::More));
    const auto accent = review::accent();
    const auto hover = accent.lighter(113);
    const auto pressed = accent.darker(112);
    _btnPlay->setFixedSize(48, 48);
    _btnPlay->setStyleSheet(QStringLiteral("QToolButton{background:%1;border:none;border-radius:24px;padding:0;}"
        "QToolButton:hover{background:%2;} QToolButton:pressed{background:%3;}")
        .arg(accent.name(), hover.name(), pressed.name()));
    _btnPlay->setIconSize(QSize(28, 28));
    _btnPlay->setToolButtonStyle(Qt::ToolButtonIconOnly);
    _btnPlay->setText({});
    setPlayButtonColors(accent, hover, pressed, review::onAccent());
    _lblFrame->setStyleSheet(QStringLiteral("QToolButton{font:700 23px 'Consolas';color:%1;background:transparent;"
        "border:none;padding:0;} QToolButton:hover{color:%2;}").arg(review::text().name(),review::accent().name()));
    const QString volumeStyle = QStringLiteral(
        "QSlider{background:transparent;border:none;padding:0;}"
        "QSlider::groove:horizontal{background:%1;height:5px;border-radius:2px;}"
        "QSlider::sub-page:horizontal{background:%2;border-radius:2px;}"
        "QSlider::handle:horizontal{background:%2;width:14px;height:14px;margin:-5px 0;border-radius:7px;}")
        .arg(review::mix(review::bar(),review::text(),22).name(),review::accent().name());
    _inlineVolume->setStyleSheet(volumeStyle);
    _volSlider->setStyleSheet(volumeStyle);
    _refreshPlaybackOptions();
    update();
}

int PlaybackBar::navigationStepFrames() const
{
    if (!_navigationInSeconds) return _navigationStepAmount;
    const double mediaFps = _playback ? _playback->fps() : 24.0;
    const double fps = std::isfinite(mediaFps) && mediaFps > 0.0 && mediaFps <= 1000000.0
        ? mediaFps : 24.0;
    return static_cast<int>(std::clamp(std::round(_navigationStepAmount * fps),
        1.0, static_cast<double>(std::numeric_limits<int>::max())));
}

void PlaybackBar::setNavigationStep(bool inSeconds, int amount)
{
    const int validAmount = amount == 1 || amount == 10 ? amount : 5;
    if (_navigationInSeconds == inSeconds && _navigationStepAmount == validAmount) return;
    _navigationInSeconds = inSeconds;
    _navigationStepAmount = validAmount;
    _refreshNavigationStep();
    Q_EMIT navigationStepChanged(inSeconds, validAmount);
}

void PlaybackBar::_refreshNavigationStep()
{
    const QString step = QStringLiteral("%1%2").arg(_navigationStepAmount)
        .arg(_navigationInSeconds ? QStringLiteral("秒") : QStringLiteral("帧"));
    _btnNavigationStep->setText(step);
    _btnNavigationStep->setProperty("cgplay.originalText", step);
    _btnNavigationStep->setToolTip(QStringLiteral("快进 / 后退步长，当前 %1；单击切换帧数或秒数").arg(step));
    for (auto* action : _btnNavigationStep->menu()->actions()) {
        if (!action->isCheckable()) continue;
        action->setChecked(action->property("navigationSeconds").toBool() == _navigationInSeconds &&
            action->property("navigationAmount").toInt() == _navigationStepAmount);
    }
    updateCommandPresentationState(_btnPrev, QStringLiteral("后退"), QStringLiteral("每次后退 %1").arg(step));
    updateCommandPresentationState(_btnNext, QStringLiteral("前进"), QStringLiteral("每次前进 %1").arg(step));
}

void PlaybackBar::setDisplaySeconds(bool enabled)
{
    if (_displaySeconds == enabled) return;
    _displaySeconds = enabled;
    _refreshTimeDisplay();
    Q_EMIT displaySecondsChanged(enabled);
}

void PlaybackBar::_refreshTimeDisplay()
{
    if (!_lblFrame) return;
    const int frame = _playback ? _playback->currentFrame() : 0;
    const double fps = _playback ? _playback->fps() : 24.0;
    const QString text = _displaySeconds
        ? QStringLiteral("%1 秒").arg(formatFrameSeconds(frame, fps))
        : formatFrameTimecode(frame, fps);
    if (_lblFrame->text() != text) _lblFrame->setText(text);
    _lblFrame->setProperty("cgplay.originalText", text);
    _lblFrame->setToolTip(_displaySeconds
        ? QStringLiteral("当前按秒显示，单击切换为时间码")
        : QStringLiteral("当前按时间码显示，单击切换为秒数"));
    _lblFrame->setAccessibleName(QStringLiteral("播放进度 %1").arg(text));
}

void PlaybackBar::_refreshPlaybackOptions()
{
    const double multiplier = _playback ? _playback->speedMultiplier() : 1.0;
    const int mode = _playback ? _playback->loopMode() : 0;
    _btnSpeed->setText(speedLabel(multiplier));
    _btnSpeed->setProperty("cgplay.originalText", _btnSpeed->text());
    updateCommandPresentationState(_btnSpeed, QStringLiteral("播放倍速"),
        QStringLiteral("当前：%1").arg(speedLabel(multiplier)));
    _btnLoop->setText(mode == 0 ? "LP" : (mode == 1 ? "1" : "AB"));
    _btnLoop->setProperty("cgplay.originalText", _btnLoop->text());
    _btnLoop->setIcon(review::icon(Glyph::Loop,mode==0 ? review::secondary() : review::accent()));
    _btnLoop->setToolButtonStyle(mode==0 ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextOnly);
    updateCommandPresentationState(_btnLoop, QStringLiteral("循环模式"),
        mode == 0 ? QStringLiteral("当前：循环播放") :
        (mode == 1 ? QStringLiteral("当前：单次播放") : QStringLiteral("当前：往返播放")));
}

void PlaybackBar::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    _updateResponsiveLayout();
}

void PlaybackBar::_updateResponsiveLayout()
{
    const int w = width();
    _inlineVolume->setVisible(w >= 1000);
    _first->setVisible(w >= 760);
    _last->setVisible(w >= 760);
    if (_progress) _progress->setVisible(w >= 760);
    _btnLoop->setVisible(w >= 660);
    _expand->setVisible(w >= 600);
    _lblFrame->setMinimumWidth(w < 700 ? 108 : 154);
}

void PlaybackBar::setTranslationVisible(bool visible)
{
    if (!_btnTranslation) {
        return;
    }
    const QSignalBlocker blocker(_btnTranslation);
    _btnTranslation->setChecked(visible);
    refreshCommandPresentation(_btnTranslation);
}

bool PlaybackBar::translationVisible() const
{
    return _btnTranslation && _btnTranslation->isChecked();
}

void PlaybackBar::setTranslationMode(const QString& modeId)
{
    const QString normalized = normalizeTranslationMode(modeId);
    if (_translationMode == normalized) {
        _updateTranslationModeButton();
        return;
    }
    _translationMode = normalized;
    _updateTranslationModeButton();
}

QString PlaybackBar::translationMode() const
{
    return _translationMode;
}

QToolButton* PlaybackBar::_makeBtn(const QString& text, const QString& tip, int size, bool accent)
{
    auto* button = new QToolButton(this);
    button->setText(text);
    button->setToolTip(tip);
    button->setFocusPolicy(Qt::NoFocus);
    button->setFixedSize(qMax(32, size), qMax(32, size));
    button->setCursor(Qt::PointingHandCursor);
    button->setAutoRaise(false);
    button->setToolButtonStyle(Qt::ToolButtonIconOnly);
    button->setAccessibleName(tip);
    Q_UNUSED(accent)
    return button;
}

void PlaybackBar::_updateTranslationModeButton()
{
    if (_actQuickMode) {
        _actQuickMode->setChecked(_translationMode == QStringLiteral("quick-playback"));
    }
    if (_actHighQualityMode) {
        _actHighQualityMode->setChecked(_translationMode == QStringLiteral("high-quality"));
    }
    if (!_btnTranslationMode) {
        return;
    }
    _btnTranslationMode->setText(translationModeLabel(_translationMode));
    updateCommandPresentationState(_btnTranslationMode, QStringLiteral("翻译模式"),
        _translationMode == QStringLiteral("high-quality")
            ? QString::fromUtf8(u8"高质量翻译：手动策略边界，当前播放不等待、不暂停")
            : QString::fromUtf8(u8"快速播放：优先显示 quick 字幕，增强层逐句回退"));
}

void PlaybackBar::setPlayButtonColors(const QColor& background, const QColor& hover,
                                      const QColor& pressed, const QColor& foreground)
{
    _playColor = playForeground(background, foreground);
    _playHoverColor = playForeground(hover, foreground);
    _playPressedColor = playForeground(pressed, foreground);
    if (_btnPlay->toolButtonStyle() == Qt::ToolButtonTextOnly) {
        _btnPlay->setStyleSheet(_btnPlay->styleSheet() +
            QStringLiteral("QToolButton{color:%1;padding:0;} QToolButton:hover{color:%2;} QToolButton:pressed{color:%3;}")
                .arg(_playColor.name(), _playHoverColor.name(), _playPressedColor.name()));
    }
    _refreshPlayGlyph();
}

bool PlaybackBar::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == _btnPlay && _playHoverColor != _playColor &&
        (event->type() == QEvent::Enter || event->type() == QEvent::Leave))
        _refreshPlayGlyph();
    return QWidget::eventFilter(watched, event);
}

void PlaybackBar::_refreshPlayGlyph()
{
    if (_btnPlay->toolButtonStyle() == Qt::ToolButtonTextOnly) {
        _btnPlay->setText(_playing ? QStringLiteral("暂停") : QStringLiteral("播放"));
        return;
    }
    const QColor color = _btnPlay->isDown() ? _playPressedColor :
        _btnPlay->underMouse() ? _playHoverColor : _playColor;
    const auto icon = review::icon(_playing ? Glyph::Pause : Glyph::Play, color, _btnPlay->iconSize().width());
    _btnPlay->setIcon(icon);
}

void PlaybackBar::_onStateChanged(int state)
{
    _playing = state != 0;
    updateCommandPresentationState(_btnPlay, _playing ? QStringLiteral("暂停") : QStringLiteral("播放"));
    _refreshPlayGlyph();
}

void PlaybackBar::_queueVolumeValue(int sliderValue)
{
    _pendingVolumeValue = qBound(0, sliderValue, 1000);
    if (!_volumeApplyTimer) {
        _applyPendingVolume();
        return;
    }
    if (!_volumeApplyTimer->isActive()) {
        _volumeApplyTimer->start(16);
    }
}

void PlaybackBar::_applyPendingVolume()
{
    if (!_playback) {
        return;
    }
    _playback->setVolume(_pendingVolumeValue / 1000.0f);
}

void PlaybackBar::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.fillRect(rect(), review::track());
    p.fillRect(0,0,width(),1,review::border());
    p.fillRect(0,height()-1,width(),1,review::border());
}

} // namespace cgplay
