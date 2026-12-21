#include "playback/api/Timecode.h"
#include "ViewerWidget.h"
#include "ReviewInspector.h"
#include "../../common/theme/ReviewStyle.h"
#include <QLineEdit>
#include <QDoubleValidator>
#include <QLocale>
#include <QFontMetrics>

#include "TlViewport.h"
#include "common/theme/BackdropRenderer.h"
#include "ocio/OcioManager.h"
#include "playback/api/IPlaybackService.h"

#include <QDragEnterEvent>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QApplication>
#include <QFocusEvent>
#include <QFrame>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QKeyEvent>
#include <QLinearGradient>
#include <QMimeData>
#include <QMenu>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QTimer>
#include <QPixmap>
#include <QPen>
#include <QIcon>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace cgplay {

namespace {

constexpr const char* kViewerBg = "#050505";
constexpr const char* kButtonBorder = "rgba(255,255,255,0.070)";
constexpr const char* kButtonFill = "rgba(12,16,21,0.62)";
constexpr const char* kButtonHover = "#202832";
constexpr const char* kAccent = "#ff8c32";
constexpr const char* kText = "#d8dee7";
constexpr const char* kMutedText = "#c7d0da";

QColor runtimeColor(const char* name, const QColor& fallback)
{
    if (!qApp) return fallback;
    const QColor value(qApp->property(name).toString());
    return value.isValid() ? value : fallback;
}

QString runtimeString(const char* name, const QString& fallback = {})
{
    if (!qApp) return fallback;
    const QString value = qApp->property(name).toString().trimmed();
    return value.isEmpty() ? fallback : value;
}

int runtimeInt(const char* name, int fallback)
{
    if (!qApp) return fallback;
    bool ok = false;
    const int value = qApp->property(name).toInt(&ok);
    return ok ? value : fallback;
}

QColor runtimeThemeColor(const char* name, const QColor& fallback)
{
    const QColor value = runtimeColor(name, fallback);
    return value.isValid() ? value : fallback;
}

QString colorCss(const QColor& color)
{
    return color.name(QColor::HexArgb);
}

QColor blendThemeColor(const QColor& foreground, const QColor& backdrop, int foregroundOpacity)
{
    QColor result = backdrop;
    result.setRed((foreground.red() * foregroundOpacity + backdrop.red() * (100 - foregroundOpacity)) / 100);
    result.setGreen((foreground.green() * foregroundOpacity + backdrop.green() * (100 - foregroundOpacity)) / 100);
    result.setBlue((foreground.blue() * foregroundOpacity + backdrop.blue() * (100 - foregroundOpacity)) / 100);
    result.setAlpha(255);
    return result;
}

QColor contrastingThemeText(const QColor& background)
{
    const int luminance = (background.red() * 299 + background.green() * 587 + background.blue() * 114) / 1000;
    return luminance >= 150 ? QColor(QStringLiteral("#111418")) : QColor(Qt::white);
}

void drawRuntimeBackdrop(QPainter& painter, const QRect& target, const QWidget* surface)
{
    BackdropRenderOptions options;
    options.underlay = runtimeColor("cgplay.viewerColor", QColor(kViewerBg));
    options.readabilityWashAlpha = 24;
    drawApplicationBackdrop(painter, target, surface, options);
}

class ElidedLabel final : public QLabel
{
public:
    using QLabel::QLabel;
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setPen(palette().color(foregroundRole()));
        p.drawText(rect(),Qt::AlignLeft|Qt::AlignVCenter,fontMetrics().elidedText(text(),Qt::ElideMiddle,width()));
    }
};

QToolButton* _makeButton(QWidget* parent, const QString& text, const QString& tooltip, bool checkable = false)
{
    auto* button = new QToolButton(parent);
    button->setText(text);
    button->setToolTip(tooltip);
    button->setCheckable(checkable);
    button->setCursor(Qt::PointingHandCursor);
    button->setAutoRaise(false);
    button->setStyleSheet(review::flatButtons());
    button->setFixedSize(32, 30);
    return button;
}

QToolButton* _makeTextButton(QWidget* parent, const QString& text, const QString& tooltip, bool checkable = false)
{
    auto* button = new QToolButton(parent);
    button->setText(text);
    button->setToolTip(tooltip);
    button->setCheckable(checkable);
    button->setCursor(Qt::PointingHandCursor);
    button->setAutoRaise(false);
    button->setStyleSheet(review::flatButtons(15));
    int width = 40;
    if (text == QStringLiteral("Fit")) {
        width = 38;
    } else if (text == QStringLiteral("1:1")) {
        width = 38;
    } else if (text == QStringLiteral("LUT")) {
        width = 42;
    } else if (text == QStringLiteral("OCIO")) {
        width = 50;
    }
    button->setFixedSize(width, 30);
    return button;
}

} // namespace

struct ViewerWidget::Private
{
    QString viewId;
    std::shared_ptr<IPlaybackService> playback;
    std::shared_ptr<OcioManager> ocio;

    QVBoxLayout* rootLayout = nullptr;
    QWidget* toolbar = nullptr;
    QWidget* footer = nullptr;
    QLabel* format = nullptr;
    QLabel* status = nullptr;
    QToolButton* showNotes = nullptr;
    QToolButton* transform = nullptr;
    QToolButton* zoomMenu = nullptr;
    QLineEdit* exposure = nullptr;
    QToolButton* channels = nullptr;
    QToolButton* passes = nullptr;
    QLabel* exposureIcon = nullptr;
    QLabel* exposureLabel = nullptr;
    std::unique_ptr<ReviewInspector> inspector;
    QString mediaName;
    QString transformText;
    void refreshLabels()
    {
        if (!shotLabel || !transform || !zoomMenu) return;
        const QString title=mediaName.isEmpty()?QStringLiteral("未打开媒体"):mediaName;
        if (shotLabel->text()!=title) {
            shotLabel->setText(title);
            shotLabel->setToolTip(mediaName.toHtmlEscaped());
        }
        const int occupied = 311 + (passes && !passes->isHidden() ? 147 : 0) +
            (channels && !channels->isHidden() ? 73 : 0);
        const int room = qBound(60, footer->width() - occupied, 362);
        transform->setFixedWidth(qMin(room,transform->fontMetrics().horizontalAdvance(transformText)+24));
        transform->setText(transform->fontMetrics().elidedText(transformText,Qt::ElideMiddle,room-16));
        transform->setToolTip(transformText+QStringLiteral("  ·  打开色彩设置"));
        zoomMenu->setText(autoFit?QStringLiteral("适应  ﹀"):QStringLiteral("%1%  ﹀").arg(qRound(zoom*100.)));
    }
    QLabel* shotLabel = nullptr;
    QLabel* zoomLabel = nullptr;
    QLabel* timecodeLabel = nullptr;

    QToolButton* fitButton = nullptr;
    QToolButton* oneToOneButton = nullptr;
    QToolButton* zoomOutButton = nullptr;
    QToolButton* zoomInButton = nullptr;
    QToolButton* lutButton = nullptr;
    QToolButton* ocioButton = nullptr;
    QToolButton* alphaButton = nullptr;
    QToolButton* compareButton = nullptr;
    QToolButton* tileButton = nullptr;
    QToolButton* fullscreenButton = nullptr;
    QToolButton* moreButton = nullptr;
    QFrame* zoomSeparator = nullptr;
    QFrame* colorSeparator = nullptr;

    TlViewport* viewport = nullptr;
    QWidget* overlay = nullptr;

    bool panning = false;
    QPoint panGlobalStart;
    double zoom = 1.0;
    bool autoFit = true;
    bool timecodeVisible = false;
    bool alphaChannelVisible = false;
    int previewBlend = -1;
    ReviewInspector::Matte previewBackground = ReviewInspector::Matte::Black;
    bool invalidated = false;
    bool overlayRepaintQueued = false;
    QRect lastViewportSignalRect;
    bool hasLastViewportSignalRect = false;
    QElapsedTimer panThrottle;
};

ViewerWidget::ViewerWidget(
    std::shared_ptr<IPlaybackService> playback,
    std::shared_ptr<OcioManager> ocio,
    QWidget* parent)
    : QWidget(parent)
    , _p(std::make_unique<Private>())
{
    static quint64 sNextViewId = 1;
    _p->playback = std::move(playback);
    _p->ocio = std::move(ocio);
    _p->viewId = QStringLiteral("view-%1").arg(sNextViewId++);

    setAcceptDrops(true);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setAttribute(Qt::WA_OpaquePaintEvent);

    _setupUI();
    _applyRuntimeTheme();
    _setupViewport();
    if (_p->playback && _p->playback->player()) _p->inspector->bind(_p->playback->player());
    _connectPlayback();
    _applyOcioOptions();

    connect(this, &ViewerWidget::zoomChanged, this, [this](double zoom) {
        _p->refreshLabels();
        if (_p->zoomLabel) {
            _p->zoomLabel->setText(QStringLiteral("%1%").arg(static_cast<int>(zoom * 100.0 + 0.5)));
        }
    });

    if (_p->fitButton) {
        connect(_p->fitButton, &QToolButton::clicked, this, &ViewerWidget::fitToWindow);
    }
    if (_p->oneToOneButton) {
        connect(_p->oneToOneButton, &QToolButton::clicked, this, &ViewerWidget::zoom1to1);
    }
    if (_p->zoomOutButton) {
        connect(_p->zoomOutButton, &QToolButton::clicked, this, &ViewerWidget::zoomOut);
    }
    if (_p->zoomInButton) {
        connect(_p->zoomInButton, &QToolButton::clicked, this, &ViewerWidget::zoomIn);
    }
    if (_p->lutButton && _p->ocio) {
        connect(_p->lutButton, &QToolButton::clicked, this, [this] {
            _p->ocio->showSettings(this);
        });
    }
    if (_p->compareButton) {
        connect(_p->compareButton, &QToolButton::clicked, this, &ViewerWidget::compareRequested);
    }
    if (_p->tileButton) {
        connect(_p->tileButton, &QToolButton::clicked, this, &ViewerWidget::compareTileRequested);
    }
    if (_p->fullscreenButton) {
        connect(_p->fullscreenButton, &QToolButton::clicked, this, &ViewerWidget::fullscreenRequested);
    }
    if (_p->ocioButton && _p->ocio) {
        connect(_p->ocioButton, &QToolButton::toggled, _p->ocio.get(), &OcioManager::setEnabled);
        connect(_p->ocio.get(), &OcioManager::enabledChanged, this, [this](bool) {
            _applyOcioOptions();
        });
    }
    if (_p->alphaButton) {
        connect(_p->alphaButton, &QToolButton::toggled, this, &ViewerWidget::setAlphaChannelVisible);
    }
}

ViewerWidget::~ViewerWidget()
{
    invalidateView();
}

void ViewerWidget::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event && (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)) {
        _applyRuntimeTheme();
    }
}

void ViewerWidget::_applyRuntimeTheme()
{
    if (!_p) return;
    // Palette notifications can repeat while polishing the widget hierarchy.
    const auto applyStyle = [](QWidget* widget, const QString& css) {
        if (widget->styleSheet() != css) widget->setStyleSheet(css);
    };
    const auto panel=review::panel(),text=review::text(),border=review::border();
    const auto viewer=runtimeThemeColor("cgplay.viewerColor",QColor(kViewerBg));
    if (!_p->toolbar || !_p->footer || !_p->showNotes) return;
    applyStyle(_p->toolbar,QStringLiteral("#viewerChrome{background:%1;border:0;border-bottom:1px solid %2;}")
               .arg(review::bar().name(),border.name()));
    applyStyle(_p->footer,QStringLiteral("#ViewerDisplayStrip{background:%1;border:0;border-top:1px solid %2;}"
            "QLabel{padding:0;background:transparent;font-size:14px;color:%3;}"
            "QLineEdit#ViewerExposure{border:none;color:%4;font:600 14px 'Segoe UI';background:transparent;padding:0;}"
            "QLineEdit#ViewerExposure:hover,QLineEdit#ViewerExposure:focus{background:%5;border-radius:4px;}")
            .arg(review::studio()?QStringLiteral("#15181b"):review::bar().name(),border.name(),
                 review::secondary().name(),text.name(),review::hover().name()));
    applyStyle(_p->shotLabel,QStringLiteral("QLabel{color:%1;background:transparent;font:600 16px 'Segoe UI';}").arg(text.name()));
    applyStyle(_p->format,QStringLiteral("QLabel{color:%1;background:transparent;border:1px solid %2;border-radius:5px;"
            "font:600 12px 'Segoe UI';padding:0 6px;}").arg(review::secondary().name(),border.name()));
    if (_p->exposureIcon) _p->exposureIcon->setPixmap(
        review::icon(review::Glyph::Exposure).pixmap(QSize(17,17),devicePixelRatioF()));
    _p->fullscreenButton->setIcon(review::icon(review::Glyph::Expand));
    _p->moreButton->setIcon(review::icon(review::Glyph::More));
    _p->showNotes->setIcon(review::icon(_p->showNotes->isChecked()?review::Glyph::Eye:review::Glyph::HideEye));
    if (_p->timecodeLabel) {
        applyStyle(_p->timecodeLabel, QStringLiteral(
            "QLabel{color:%1;background:%2;border:1px solid %3;border-radius:8px;padding:6px 12px;font-family:Consolas,'Courier New',monospace;font-size:16px;font-weight:700;}")
            .arg(colorCss(text), colorCss(blendThemeColor(runtimeThemeColor("cgplay.timelineColor", panel), viewer, 86)), colorCss(border)));
    }
    for (auto* separator : findChildren<QFrame*>(QStringLiteral("viewerToolbarSeparator"))) {
        applyStyle(separator, QStringLiteral("background:%1;border:0;").arg(colorCss(border)));
    }
    for (auto* button : findChildren<QToolButton*>()) {
        if (button->property("cgplay.customStyleApplied").toBool()) continue;
        if (button==_p->transform) applyStyle(button,review::flatButtons(14));
        else applyStyle(button,review::flatButtons(15)+QStringLiteral("QToolButton{font-weight:600;}"));
    }
    update();
    if (_p->viewport) _p->viewport->update();
}

QString ViewerWidget::viewId() const
{
    return _p->viewId;
}

IPlaybackService* ViewerWidget::playbackService() const
{
    return _p->playback.get();
}

QWidget* ViewerWidget::overlayParentWidget() const
{
    return _p->viewport;
}

QRect ViewerWidget::overlayGeometry() const
{
    return _p->viewport ? _p->viewport->rect() : QRect();
}

void ViewerWidget::attachOverlay(QWidget* overlay)
{
    if (!overlay || !_p->viewport) {
        return;
    }
    if (_p->overlay && _p->overlay != overlay) {
        detachOverlay(_p->overlay);
    }
    _p->overlay = overlay;
    // The provider calls show() after attach. Transfer the visibility
    // preference to the new overlay too, including across plugin reload.
    overlay->setProperty("cgplay.notesVisible",_p->showNotes->isChecked());
    overlay->setParent(_p->viewport);
    overlay->installEventFilter(this);
    requestOverlayRefresh();
}

void ViewerWidget::detachOverlay(QWidget* overlay)
{
    if (!overlay) {
        return;
    }
    if (_p->overlay == overlay) {
        _p->overlay->removeEventFilter(this);
        _p->overlay = nullptr;
    }
    overlay->setParent(nullptr);
}

void ViewerWidget::requestOverlayRefresh()
{
    _refreshOverlayGeometry();
}

QPointF ViewerWidget::imageToWidget(const QPointF& point, int imageWidth, int imageHeight) const
{
    if (!_p->viewport) {
        return point;
    }
    return _p->viewport->imageToWidget(point.x(), point.y(), imageWidth, imageHeight);
}

QPointF ViewerWidget::widgetToImage(const QPointF& point, int imageWidth, int imageHeight) const
{
    if (!_p->viewport) {
        return point;
    }
    return _p->viewport->widgetToImage(point.x(), point.y(), imageWidth, imageHeight);
}

QRectF ViewerWidget::visibleVideoRect() const
{
    if (!_p->viewport) {
        return QRectF();
    }
    const QPointF topLeft = imageToWidget(QPointF(0, 0), _mediaW, _mediaH);
    const QPointF bottomRight = imageToWidget(QPointF(_mediaW, _mediaH), _mediaW, _mediaH);
    return QRectF(topLeft, bottomRight);
}

double ViewerWidget::zoom() const
{
    return _p->viewport ? _p->viewport->zoom() / _p->viewport->devicePixelRatioF() : 1.0;
}

QPointF ViewerWidget::viewPos() const
{
    if (!_p->viewport) {
        return {};
    }
    const ftk::V2I vp = _p->viewport->viewPos();
    const double dpr = _p->viewport->devicePixelRatioF();
    return QPointF(vp.x / dpr, vp.y / dpr);
}

TlViewport* ViewerWidget::viewport() const
{
    return _p->viewport;
}

void ViewerWidget::invalidateView()
{
    if (_p->viewId.isEmpty() || _p->invalidated) {
        return;
    }
    _p->invalidated = true;
    Q_EMIT viewInvalidated(_p->viewId);
}

void ViewerWidget::_setupUI()
{
    _p->rootLayout = new QVBoxLayout(this);
    _p->rootLayout->setContentsMargins(0, 0, 0, 0);
    _p->rootLayout->setSpacing(0);

    _p->toolbar = new QWidget(this);
    _p->toolbar->setObjectName(QStringLiteral("viewerChrome"));
    _p->toolbar->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    _p->toolbar->setFixedHeight(52);
    _p->toolbar->setAttribute(Qt::WA_StyledBackground, true);
    _p->toolbar->setStyleSheet(QStringLiteral("#viewerChrome{background:%1;border-bottom:1px solid %2;}")
        .arg(colorCss(runtimeThemeColor("cgplay.toolbarColor", QColor(kButtonFill))),
             colorCss(runtimeThemeColor("cgplay.borderColor", QColor(QStringLiteral("#303B47"))))));

    auto* toolbarRow=_p->toolbar;
    auto* toolbarLayout=new QHBoxLayout(toolbarRow);
    toolbarLayout->setContentsMargins(19,0,13,0);
    toolbarLayout->setSpacing(8);
    _p->shotLabel = new ElidedLabel(QStringLiteral("未打开媒体"),toolbarRow);
    _p->shotLabel->setTextFormat(Qt::PlainText);
    _p->shotLabel->setObjectName(QStringLiteral("ViewerFilename"));
    _p->shotLabel->setSizePolicy(QSizePolicy::Fixed,QSizePolicy::Preferred);
    _p->shotLabel->setMinimumWidth(25);
    toolbarLayout->addWidget(_p->shotLabel);
    _p->format=new QLabel(toolbarRow);
    _p->format->setObjectName(QStringLiteral("ViewerFormat"));
    _p->format->setFixedHeight(23);
    _p->format->setSizePolicy(QSizePolicy::Fixed,QSizePolicy::Fixed);
    _p->format->setAlignment(Qt::AlignCenter);
    _p->format->hide();
    toolbarLayout->addWidget(_p->format);
    toolbarLayout->addStretch(1);

    _p->fitButton = _makeTextButton(_p->toolbar, QStringLiteral("Fit"), QString::fromUtf8("适配窗口 (F)"));
    _p->oneToOneButton = _makeTextButton(_p->toolbar, QStringLiteral("1:1"), QString::fromUtf8("1:1 原始比例 (1)"));
    _p->fitButton->setProperty("commandId", QStringLiteral("view.fitToWindow"));
    _p->oneToOneButton->setProperty("commandId", QStringLiteral("view.zoom1to1"));
    _p->zoomOutButton = _makeButton(_p->toolbar, QStringLiteral("-"), QString::fromUtf8("缩小"));
    _p->zoomInButton = _makeButton(_p->toolbar, QStringLiteral("+"), QString::fromUtf8("放大"));
    _p->zoomOutButton->setObjectName(QStringLiteral("ViewerZoomOut"));
    _p->zoomOutButton->setProperty("commandId", QStringLiteral("view.zoomOut"));
    _p->zoomInButton->setObjectName(QStringLiteral("ViewerZoomIn"));
    _p->zoomInButton->setProperty("commandId", QStringLiteral("view.zoomIn"));
    _p->lutButton = _makeTextButton(
        _p->toolbar,
        QStringLiteral("LUT"),
        QString::fromUtf8("打开 LUT / OCIO 设置"));
    _p->lutButton->setObjectName(QStringLiteral("ViewerLutSettings"));
    _p->lutButton->setEnabled(static_cast<bool>(_p->ocio));
    _p->ocioButton = _makeTextButton(_p->toolbar, QStringLiteral("OCIO"), QString::fromUtf8("OCIO 色彩管理"), true);
    _p->alphaButton = _makeTextButton(_p->toolbar, QStringLiteral("A"), QString::fromUtf8("查看 Alpha 通道"), true);
    _p->compareButton = _makeButton(_p->toolbar, QString::fromUtf8("⇄"), QString::fromUtf8("切换对比"));
    _p->tileButton = _makeButton(_p->toolbar, QString::fromUtf8("▦"), QString::fromUtf8("平铺对比"));
    _p->fullscreenButton = _makeButton(_p->toolbar, QString::fromUtf8("⤢"), QString::fromUtf8("全屏 (F11)"));
    _p->lutButton->setProperty("commandId", QStringLiteral("ocio.settings"));
    _p->ocioButton->setProperty("commandId", QStringLiteral("ocio.enable"));
    _p->alphaButton->setProperty("commandId", QStringLiteral("ocio.alpha"));
    _p->tileButton->setProperty("commandId", QStringLiteral("compare.tile"));
    _p->fullscreenButton->setProperty("commandId", QStringLiteral("view.fullscreen"));
    // The compare button opens the panel; it does not toggle A/B media.
    for (auto* button : {_p->fitButton, _p->oneToOneButton, _p->zoomOutButton, _p->zoomInButton,
                         _p->lutButton, _p->ocioButton, _p->alphaButton, _p->compareButton,
                         _p->tileButton, _p->fullscreenButton})
        button->setAccessibleName(button->toolTip());
    _p->zoomLabel = new QLabel(QStringLiteral("100%"),toolbarRow);
    _p->zoomLabel->hide();
    _p->compareButton->setObjectName(QStringLiteral("ViewerReviewCompare"));
    _p->compareButton->setText(QStringLiteral("A/B"));
    _p->compareButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _p->compareButton->setFixedSize(44,34);
    _p->fullscreenButton->setText({});
    _p->fullscreenButton->setIconSize(QSize(21,21));
    _p->fullscreenButton->setFixedSize(38,34);
    _p->showNotes=_makeButton(toolbarRow,{},QStringLiteral("显示或隐藏画面批注"),true);
    _p->showNotes->setObjectName(QStringLiteral("ViewerReviewVisibility"));
    _p->showNotes->setAccessibleName(_p->showNotes->toolTip());
    _p->showNotes->setIconSize(QSize(21,21));
    _p->showNotes->setFixedSize(38,34);
    _p->showNotes->setChecked(true);
    connect(_p->showNotes,&QToolButton::toggled,this,[this](bool visible){
        _p->showNotes->setIcon(review::icon(visible?review::Glyph::Eye:review::Glyph::HideEye));
        if (_p->overlay) {
            _p->overlay->setProperty("cgplay.notesVisible",visible);
            _p->overlay->setVisible(visible);
            if (visible) _refreshOverlayGeometry();
        }
        setFocus();
    });
    _p->zoomMenu=_makeTextButton(toolbarRow,QStringLiteral("适应"),QStringLiteral("适应画面或更改缩放"));
    _p->zoomMenu->setObjectName(QStringLiteral("ViewerZoomMenu"));
    _p->zoomMenu->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _p->zoomMenu->setFixedSize(85,34);
    _p->zoomMenu->setPopupMode(QToolButton::InstantPopup);
    auto* zoom = new QMenu(_p->zoomMenu);
    _p->zoomMenu->setMenu(zoom);
    for (auto* b:{_p->fitButton,_p->oneToOneButton,_p->zoomInButton,_p->zoomOutButton}) {
        b->hide();
        zoom->addAction(b->toolTip(),b,&QToolButton::click);
    }
    for (auto* b:{_p->tileButton,_p->alphaButton}) b->hide();
    for (auto* b:{_p->lutButton,_p->ocioButton}) {
        b->setFixedSize(b==_p->lutButton?48:60,34);
        b->setToolButtonStyle(Qt::ToolButtonTextOnly);
    }
    const auto addSeparator = [toolbarRow, toolbarLayout]() {
        auto* separator = new QFrame(toolbarRow);
        separator->setObjectName(QStringLiteral("viewerToolbarSeparator"));
        separator->setFrameShape(QFrame::VLine);
        separator->setFixedSize(1, 20);
        separator->setStyleSheet(QStringLiteral("background:%1;border:0;")
            .arg(colorCss(runtimeThemeColor("cgplay.borderColor", QColor(QStringLiteral("#303B47"))))));
        toolbarLayout->addWidget(separator);
        return separator;
    };

    toolbarLayout->addWidget(_p->zoomMenu);
    _p->zoomSeparator = addSeparator();
    toolbarLayout->addWidget(_p->compareButton);
    toolbarLayout->addWidget(_p->lutButton);
    toolbarLayout->addWidget(_p->ocioButton);
    _p->colorSeparator = addSeparator();
    toolbarLayout->addWidget(_p->showNotes);
    toolbarLayout->addWidget(_p->fullscreenButton);
    _p->moreButton = _makeButton(_p->toolbar, QStringLiteral("..."), QStringLiteral("\u66f4\u591a\u64ad\u653e\u5668\u63a7\u5236"));
    _p->moreButton->setPopupMode(QToolButton::InstantPopup);
    _p->moreButton->setText({});
    _p->moreButton->setObjectName(QStringLiteral("ViewerMoreControls"));
    auto* moreMenu = new QMenu(_p->moreButton);
    auto* lutAction = moreMenu->addAction(QStringLiteral("LUT \u8bbe\u7f6e"));
    auto* ocioAction = moreMenu->addAction(QStringLiteral("OCIO"));
    ocioAction->setCheckable(true);
    auto* alphaAction = moreMenu->addAction(QStringLiteral("Alpha \u901a\u9053"));
    alphaAction->setCheckable(true);
    moreMenu->addSeparator();
    auto* compareAction = moreMenu->addAction(QStringLiteral("\u6bd4\u8f83"));
    auto* tileAction = moreMenu->addAction(QStringLiteral("\u5e73\u94fa\u6bd4\u8f83"));
    auto* fullscreenAction = moreMenu->addAction(QStringLiteral("\u5168\u5c4f"));
    // These mirror actions must not enter the plugin dispatcher's commandId
    // action lookup or acquire duplicate QAction shortcuts.
    lutAction->setProperty("cgplay.commandPresentation.id", QStringLiteral("ocio.settings"));
    ocioAction->setProperty("cgplay.commandPresentation.id", QStringLiteral("ocio.enable"));
    alphaAction->setProperty("cgplay.commandPresentation.id", QStringLiteral("ocio.alpha"));
    tileAction->setProperty("cgplay.commandPresentation.id", QStringLiteral("compare.tile"));
    fullscreenAction->setProperty("cgplay.commandPresentation.id", QStringLiteral("view.fullscreen"));
    connect(lutAction, &QAction::triggered, this, [this] { if (_p->lutButton) _p->lutButton->click(); });
    connect(ocioAction, &QAction::triggered, this, [this](bool checked) { if (_p->ocioButton) _p->ocioButton->setChecked(checked); });
    connect(alphaAction, &QAction::triggered, this, [this](bool checked) { if (_p->alphaButton) _p->alphaButton->setChecked(checked); });
    connect(compareAction, &QAction::triggered, this, [this] { if (_p->compareButton) _p->compareButton->click(); });
    connect(tileAction, &QAction::triggered, this, [this] { if (_p->tileButton) _p->tileButton->click(); });
    connect(fullscreenAction, &QAction::triggered, this, [this] { if (_p->fullscreenButton) _p->fullscreenButton->click(); });
    connect(moreMenu, &QMenu::aboutToShow, this, [this, ocioAction, alphaAction] {
        ocioAction->setChecked(_p->ocioButton && _p->ocioButton->isChecked());
        alphaAction->setChecked(_p->alphaButton && _p->alphaButton->isChecked());
    });
    _p->moreButton->setMenu(moreMenu);
    _p->moreButton->hide();
    toolbarLayout->addWidget(_p->moreButton);
    toolbarLayout->addStretch();


    _p->rootLayout->addWidget(_p->toolbar, 0);
    _p->footer=new QWidget(this);
    _p->footer->setObjectName(QStringLiteral("ViewerDisplayStrip"));
    _p->footer->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    _p->footer->setFixedHeight(42);
    _p->footer->setAttribute(Qt::WA_StyledBackground);
    auto* strip=new QHBoxLayout(_p->footer);
    strip->setContentsMargins(19,0,13,0);
    strip->setSpacing(9);
    _p->status=new QLabel(QStringLiteral("等待打开媒体"),_p->footer);
    _p->status->setTextFormat(Qt::RichText);
    _p->status->setObjectName(QStringLiteral("ViewerReviewState"));
    strip->addWidget(_p->status);
    _p->channels = _makeTextButton(_p->footer, QStringLiteral("RGB"), QStringLiteral("查看通道"));
    _p->channels->setObjectName(QStringLiteral("ViewerChannels"));
    strip->addWidget(_p->channels);
    _p->passes = _makeTextButton(_p->footer, {}, QStringLiteral("图层与灯光"));
    _p->passes->setObjectName(QStringLiteral("ViewerLayers"));
    strip->addWidget(_p->passes);
    _p->inspector = std::make_unique<ReviewInspector>(this, _p->ocio.get(), _p->channels, _p->passes);
    moreMenu->addSeparator();
    _p->inspector->addMenus(moreMenu);
    strip->addStretch();
    _p->transform=_makeTextButton(_p->footer,{},QStringLiteral("色彩管理"));
    _p->transform->setObjectName(QStringLiteral("ViewerColorSpace"));
    _p->transform->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _p->transform->setEnabled(bool(_p->ocio));
    connect(_p->transform,&QToolButton::clicked,_p->lutButton,&QToolButton::click);
    strip->addWidget(_p->transform);
    auto* exposureIcon = _p->exposureIcon = new QLabel(_p->footer);
    exposureIcon->setPixmap(review::icon(review::Glyph::Exposure).pixmap(QSize(17,17),devicePixelRatioF()));
    strip->addWidget(exposureIcon);
    auto* exposureLabel = _p->exposureLabel = new QLabel(QStringLiteral("曝光"), _p->footer);
    exposureLabel->setObjectName(QStringLiteral("ViewerExposureLabel"));
    strip->addWidget(exposureLabel);
    _p->exposure=new QLineEdit(QStringLiteral("0.00"),_p->footer);
    _p->exposure->setObjectName(QStringLiteral("ViewerExposure"));
    _p->exposure->setAccessibleName(QStringLiteral("曝光补偿"));
    _p->exposure->setToolTip(QStringLiteral("输入曝光补偿 (EV)，按 Enter 生效"));
    auto* validator=new QDoubleValidator(-10.,10.,2,_p->exposure);
    validator->setNotation(QDoubleValidator::StandardNotation);
    validator->setLocale(QLocale::c());
    _p->exposure->setValidator(validator);
    _p->exposure->setFixedSize(56,30);
    _p->exposure->setAlignment(Qt::AlignCenter);
    _p->exposure->setEnabled(bool(_p->ocio));
    _p->exposure->installEventFilter(this);
    if (_p->ocio) connect(_p->exposure,&QLineEdit::returnPressed,this,[this]{
        // Commit explicitly. Focus may already be on the native viewer or be
        // temporarily held by a popup, in which case FocusOut need not fire.
        _p->ocio->setExposure(_p->exposure->text().toFloat());
        _p->exposure->setText(QString::number(_p->ocio->exposure(),'f',2));
        setFocus(Qt::OtherFocusReason);
    });
    strip->addWidget(_p->exposure);
    _p->rootLayout->addWidget(_p->footer);


    _p->timecodeLabel = new QLabel(QStringLiteral("00:00:00:00"), this);
    _p->timecodeLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    _p->timecodeLabel->setStyleSheet(
        QStringLiteral(
            "QLabel {"
            " color: %1;"
            " background: %2;"
            " border: 1px solid %3;"
            " border-radius: 8px;"
            " padding: 6px 12px;"
            " font-family: Consolas, 'Courier New', monospace;"
            " font-size: 16px;"
            " font-weight: 700;"
            " }")
            .arg(colorCss(runtimeThemeColor("cgplay.textColor", QColor(Qt::white))),
                 colorCss(blendThemeColor(runtimeThemeColor("cgplay.timelineColor", QColor(kButtonFill)),
                                           runtimeThemeColor("cgplay.viewerColor", QColor(kViewerBg)), 86)),
                 colorCss(runtimeThemeColor("cgplay.borderColor", QColor(QStringLiteral("#303B47"))))));
    _p->timecodeLabel->hide();
    _updateResponsiveChrome();
}

void ViewerWidget::_updateResponsiveChrome()
{
    if (!_p) return;
    const int w=width();
    const bool compact=w<638;
    for(auto* b:{_p->lutButton,_p->ocioButton,_p->compareButton}) b->setVisible(!compact);
    _p->fullscreenButton->setVisible(w>=390);
    _p->zoomSeparator->setVisible(!compact);
    _p->colorSeparator->setVisible(!compact);
    _p->moreButton->show();
    _p->format->setVisible(!_p->format->text().isEmpty() && w>=530);
    _p->shotLabel->setFixedWidth(qMax(20,qMin(qMax(32,w-(compact?271:526)),
        _p->shotLabel->fontMetrics().horizontalAdvance(_p->shotLabel->text())+7)));
    _p->inspector->sync();
    const bool layered = !_p->passes->isHidden();
    _p->channels->setVisible(w >= 265);
    _p->status->setVisible(w >= (layered ? 510 : 355));
    _p->exposureLabel->setVisible(w >= (layered ? 510 : 355));
    _p->exposureIcon->setVisible(w >= (layered ? 465 : 310));
    _p->transform->setVisible(w >= (layered ? 642 : 505));
    _p->refreshLabels();
    _p->toolbar->layout()->activate();
}

void ViewerWidget::_setupViewport()
{
    if (!_p->playback) {
        return;
    }

    const auto context = _p->playback->context();
    const auto style = _p->playback->style();
    if (!context || !style) {
        return;
    }

    _p->viewport = new TlViewport(context, style, this);
    _p->viewport->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    _p->viewport->setMinimumSize(1, 1);
    _p->viewport->setStyleSheet(QStringLiteral("background:%1;").arg(kViewerBg));
    _p->rootLayout->insertWidget(1,_p->viewport,1);
    _p->viewport->installEventFilter(this);

    if (const auto player = _p->playback->player()) {
        _p->viewport->setPlayer(player);
        _p->viewport->setFrameView(true);
        _p->autoFit = true;

        const auto& info = player->getIOInfo();
        const bool hasVideo = !info.video.empty();
        _p->viewport->setVisible(true);
        if (hasVideo) {
            _mediaW = info.video[0].size.w;
            _mediaH = info.video[0].size.h;
            Q_EMIT resolutionChanged(_mediaW, _mediaH);
        }
        _refreshOverlayGeometry();
    } else {
        // Keep the black viewport as a layout surface even before media is
        // opened.  Hiding it makes Qt shrink ViewerWidget to the 76px chrome
        // size and vertically center the toolbar in the player area.
        _p->viewport->setVisible(true);
    }

    connect(
        _p->viewport,
        &TlViewport::viewPosAndZoomChanged,
        this,
        [this](const ftk::V2I&, double zoom) {
            const double logicalZoom = _p->viewport ? zoom / _p->viewport->devicePixelRatioF() : zoom;
            _p->zoom = logicalZoom;
            _p->autoFit = _p->viewport ? _p->viewport->hasFrameView() : false;
            Q_EMIT zoomChanged(logicalZoom);
            if (!_p->viewId.isEmpty()) {
                Q_EMIT transformChanged(_p->viewId);
            }
            _scheduleOverlayRepaint();
        });

    connect(
        _p->viewport,
        &TlViewport::viewportResized,
        this,
        [this] {
            const QRect rect = overlayGeometry();
            if (!_p->viewId.isEmpty()) {
                if (!_p->hasLastViewportSignalRect || _p->lastViewportSignalRect != rect) {
                    _p->lastViewportSignalRect = rect;
                    _p->hasLastViewportSignalRect = true;
                    Q_EMIT viewportResizedForView(_p->viewId);
                }
            }
            _refreshOverlayGeometry();
        });

    if (!_p->viewId.isEmpty()) {
        Q_EMIT coordinateMapperChanged(_p->viewId);
    }

}

void ViewerWidget::_connectPlayback()
{
    if (!_p->playback) {
        return;
    }

#if CGPLAY_HAS_TLRENDER
    connect(
        _p->playback->signalProxy(),
        &PlaybackServiceSignals::playerReady,
        this,
        [this](const std::shared_ptr<tl::Player>& player) {
            if (!player || !_p->viewport) {
                return;
            }

            _p->viewport->setPlayer(player);
            _p->inspector->bind(player);
            _p->viewport->setFrameView(true);
            _p->autoFit = true;

            const auto& info = player->getIOInfo();
            const bool hasVideo = !info.video.empty();
            _p->viewport->setVisible(true);
            if (hasVideo) {
                _mediaW = info.video[0].size.w;
                _mediaH = info.video[0].size.h;
                Q_EMIT resolutionChanged(_mediaW, _mediaH);
            }

            if (_p->timecodeLabel) {
                _p->timecodeLabel->setText(formatFrameTimecode(_p->playback->currentFrame(), _p->playback->fps()));
                _p->timecodeLabel->setVisible(_p->timecodeVisible);
            }
            _refreshOverlayGeometry();
        });
#endif

    connect(
        _p->playback->signalProxy(),
        &PlaybackServiceSignals::fileOpened,
        this,
        [this](const QString& path) {
            if (!_p->shotLabel) {
                return;
            }
            const QFileInfo info(path);
            _p->mediaName=info.fileName();
            _p->format->setText(info.suffix().toUpper().left(8));
            _p->status->setText(QStringLiteral("<span style='color:#84caba'>●</span>&nbsp;&nbsp; 正在审阅"));
            _p->refreshLabels();
            _updateResponsiveChrome();
        });

    connect(
        _p->playback->signalProxy(),
        &PlaybackServiceSignals::fileClosed,
        this,
        &ViewerWidget::clearMedia);

    connect(
        _p->playback->signalProxy(),
        &PlaybackServiceSignals::currentFrameChanged,
        this,
        [this](int frame, int) {
            if (!_p->timecodeLabel) {
                return;
            }
            if (_p->timecodeVisible) {
                const QString timecode = formatFrameTimecode(frame, _p->playback->fps());
                if (_p->timecodeLabel->text() != timecode) {
                    _p->timecodeLabel->setText(timecode);
                }
                if (!_p->timecodeLabel->isVisible()) {
                    _p->timecodeLabel->show();
                }
            } else if (_p->timecodeLabel->isVisible()) {
                _p->timecodeLabel->hide();
            }
        });

    connect(
        _p->playback->signalProxy(),
        &PlaybackServiceSignals::playbackStateChanged,
        this,
        [this](int) {
            if (_p->timecodeLabel && _p->timecodeVisible && !_p->timecodeLabel->isVisible()) {
                _p->timecodeLabel->show();
            } else if (_p->timecodeLabel && !_p->timecodeVisible && _p->timecodeLabel->isVisible()) {
                _p->timecodeLabel->hide();
            }
        });

    if (_p->ocio) {
        connect(
            _p->ocio.get(),
            &OcioManager::optionsChanged,
            this,
            [this](const tl::OCIOOptions&) {
                _applyOcioOptions();
            });
    }
}

void ViewerWidget::_applyOcioOptions()
{
    if (_p->ocio && _p->transform) {
        QString input=_p->ocio->currentInput();
        if (input.isEmpty()) input=QStringLiteral("自动");
        QString display=_p->ocio->currentDisplay();
        if (display.isEmpty()) display=_p->ocio->currentView();
        _p->transformText=_p->ocio->isEnabled()
            ? QStringLiteral("输入   %1    →    显示   %2").arg(input,display)
            : QStringLiteral("原始色彩    ·    OCIO 关闭");
        if (_p->inspector->bypassColor()) {
            _p->transformText = _p->inspector->dataLayer()
                ? QStringLiteral("数据层   ·   原始数值") : QStringLiteral("Alpha   ·   原始数值");
        } else if (_p->ocio->isEnabled() && !_p->ocio->currentView().isEmpty()) {
            _p->transformText += QStringLiteral("   ·   ") + _p->ocio->currentView();
        }
        _p->exposure->setEnabled(!_p->inspector->bypassColor());
        const QSignalBlocker blocked(_p->exposure);
        _p->exposure->setText(QString::number(_p->ocio->exposure(),'f',2));
        _p->refreshLabels();
    }
    if (_p->ocioButton && _p->ocio) {
        const QSignalBlocker blocker(_p->ocioButton);
        _p->ocioButton->setChecked(_p->ocio->isEnabled());
    }

    if (_p->viewport && _p->ocio) {
        auto options = _p->ocio->currentOptions();
        if (_p->inspector->bypassColor()) options.enabled = false;
        _p->viewport->setOCIOOptions(options);
    }

    if (_p->viewport) {
        tl::DisplayOptions displayOptions;
        if (_p->ocio && !_p->inspector->bypassColor()) {
            const auto snapshot = _p->ocio->exportColorSnapshot();
            const float gain = std::exp2(snapshot.exposure);
            displayOptions.color.enabled = snapshot.exposure != 0.F;
            displayOptions.color.brightness = ftk::V3F(gain, gain, gain);
            displayOptions.levels.enabled = snapshot.gamma != 1.F;
            // tlRender inverts this value when uploading the gamma uniform.
            displayOptions.levels.gamma = snapshot.gamma;
        }
        displayOptions.channels = _p->inspector->channel();
        // OpenEXR stores associated RGB. The viewport also composites its
        // display buffer. Multiplying again would darken soft matte edges.
        using Matte = ReviewInspector::Matte;
        const auto matte = _p->inspector->matte();
        const bool color = displayOptions.channels == ftk::ChannelDisplay::Color;
        const bool alpha = displayOptions.channels == ftk::ChannelDisplay::Alpha;
        const bool opaque = (!color && !alpha) || matte == Matte::Opaque ||
            (color && _p->inspector->dataLayer());
        const int blend = opaque ? int(ftk::AlphaBlend::None) : alpha || _p->inspector->isExr()
            ? int(ftk::AlphaBlend::Premultiplied) : -1;
        if (blend != _p->previewBlend) {
            _p->previewBlend = blend;
            std::vector<ftk::ImageOptions> images;
            if (blend >= 0) {
                ftk::ImageOptions image;
                image.alphaBlend = static_cast<ftk::AlphaBlend>(blend);
                images = { image, image };
            }
            _p->viewport->setImageOptions(images);
        }
        if (matte != _p->previewBackground) {
            _p->previewBackground = matte;
            tl::BackgroundOptions background;
            if (matte == Matte::Checkers) {
                background.type = tl::Background::Checkers;
                background.checkersSize = ftk::Size2I(18,18);
                background.checkersColor = {ftk::Color4F(.2f,.2f,.2f),ftk::Color4F(.66f,.66f,.66f)};
            } else if (matte == Matte::White) background.solidColor = ftk::Color4F(1.f,1.f,1.f);
            _p->viewport->setBackgroundOptions(background);
        }
        _p->viewport->setDisplayOptions({ displayOptions, displayOptions });
    }
}

void ViewerWidget::_refreshOverlayGeometry()
{
    if (_p->overlay && _p->viewport) {
        const QRect rect = overlayGeometry();
        if (_p->overlay->geometry() != rect) {
            _p->overlay->setGeometry(rect);
            _p->overlay->raise();
        }
        _scheduleOverlayRepaint();
    }

    if (_p->timecodeLabel && _p->viewport) {
        const QRect viewportRect = _p->viewport->geometry();
        const QSize labelSize = _p->timecodeLabel->sizeHint();
        const int x = viewportRect.x() + (viewportRect.width() - labelSize.width()) / 2;
        const int y = viewportRect.bottom() - labelSize.height() - 14;
        const QRect labelRect(x, y, labelSize.width(), labelSize.height());
        if (_p->timecodeLabel->geometry() != labelRect) {
            _p->timecodeLabel->setGeometry(labelRect);
        }
        _p->timecodeLabel->raise();
    }
}

void ViewerWidget::_scheduleOverlayRepaint()
{
    if (!_p->overlay || _p->overlayRepaintQueued) {
        return;
    }

    _p->overlayRepaintQueued = true;
    QTimer::singleShot(0, this, [this] {
        _p->overlayRepaintQueued = false;
        if (_p->overlay) {
            _p->overlay->update();
        }
    });
}

void ViewerWidget::clearMedia()
{
    if (_p->viewport) {
        _p->viewport->clearPlayer();
        _p->viewport->setFrameView(true);
        _p->viewport->setVisible(true);
    }
    _p->inspector->bind({});
    _mediaW = 1920;
    _mediaH = 1080;
    if (_p->shotLabel) {
        _p->mediaName.clear();
        _p->format->clear();
        _p->status->setText(QStringLiteral("等待打开媒体"));
        _p->refreshLabels();
        _updateResponsiveChrome();
    }
    if (_p->timecodeLabel) {
        _p->timecodeLabel->setText(QStringLiteral("00:00:00:00"));
        _p->timecodeLabel->setVisible(_p->timecodeVisible);
    }
    Q_EMIT resolutionChanged(0, 0);
    _refreshOverlayGeometry();
}

void ViewerWidget::focusInEvent(QFocusEvent* event)
{
    QWidget::focusInEvent(event);
    if (!_p->viewId.isEmpty()) {
        Q_EMIT viewActivated(_p->viewId);
    }
}

void ViewerWidget::fitToWindow()
{
    if (!_p->viewport) {
        return;
    }
    _p->viewport->setFrameView(true);
    _p->autoFit = true;
    _p->refreshLabels();
    _refreshOverlayGeometry();
}

void ViewerWidget::zoom1to1()
{
    if (!_p->viewport) {
        return;
    }
    _p->viewport->setFrameView(false);
    const double dpr = _p->viewport->devicePixelRatioF();
    _p->viewport->setZoom(dpr, ftk::V2I(qRound(_p->viewport->width() * dpr / 2), qRound(_p->viewport->height() * dpr / 2)));
    _p->autoFit = false;
}

void ViewerWidget::zoomIn()
{
    if (!_p->viewport) {
        return;
    }
    _p->viewport->setFrameView(false);
    _p->viewport->zoomIn();
    _p->autoFit = false;
}

void ViewerWidget::zoomOut()
{
    if (!_p->viewport) {
        return;
    }
    _p->viewport->setFrameView(false);
    _p->viewport->zoomOut();
    _p->autoFit = false;
}

void ViewerWidget::setZoom(double zoom)
{
    if (!_p->viewport) {
        return;
    }
    const double clampedZoom = std::clamp(zoom, 0.05, 32.0);
    _p->viewport->setFrameView(false);
    _p->viewport->setZoom(clampedZoom * _p->viewport->devicePixelRatioF());
    _p->autoFit = false;
}

void ViewerWidget::setChromeVisible(bool visible)
{
    if (_p->toolbar) {
        _p->toolbar->setVisible(visible);
        _p->footer->setVisible(visible);
    }
    _refreshOverlayGeometry();
}

void ViewerWidget::setTimecodeVisible(bool visible)
{
    _p->timecodeVisible = visible;
    if (_p->timecodeLabel) {
        _p->timecodeLabel->setVisible(visible);
    }
    _refreshOverlayGeometry();
}

void ViewerWidget::addInspectionMenus(QMenu* menu)
{
    _p->inspector->addMenus(menu);
}

QString ViewerWidget::inspectionLabel() const
{
    const auto layer = _p->inspector->isExr() && !_p->passes->accessibleName().isEmpty()
        ? _p->passes->accessibleName() + QStringLiteral("   ·   ") : QString();
    return layer + _p->channels->text() + QStringLiteral("   ·   ") + _p->transformText;
}

void ViewerWidget::setAlphaChannelVisible(bool visible)
{
    // The plugin mirrors alphaChannelChanged into its own toggled signal.
    // An unchecked echo when switching A to R/G/B must not wipe that choice.
    if (!visible && _p->inspector->channel() != ftk::ChannelDisplay::Alpha) return;
    _p->inspector->setChannel(visible ? ftk::ChannelDisplay::Alpha : ftk::ChannelDisplay::Color);
}

void ViewerWidget::_inspectionChanged()
{
    const bool visible = _p->inspector->channel() == ftk::ChannelDisplay::Alpha;
    const bool changed = visible != _p->alphaChannelVisible;
    _p->alphaChannelVisible = visible;
    if (_p->alphaButton && _p->alphaButton->isChecked() != visible) {
        const QSignalBlocker blocker(_p->alphaButton);
        _p->alphaButton->setChecked(visible);
    }
    _applyOcioOptions();
    _updateResponsiveChrome();
    if (changed) Q_EMIT alphaChannelChanged(visible);
}

void ViewerWidget::toggleAlphaChannel()
{
    setAlphaChannelVisible(!_p->alphaChannelVisible);
}

bool ViewerWidget::isTimecodeVisible() const
{
    return _p->timecodeVisible;
}

void ViewerWidget::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    _updateResponsiveChrome();
    _refreshOverlayGeometry();
}

void ViewerWidget::dragEnterEvent(QDragEnterEvent* event)
{
    if (event->mimeData()->hasUrls()) {
        event->acceptProposedAction();
        return;
    }
    QWidget::dragEnterEvent(event);
}

void ViewerWidget::dropEvent(QDropEvent* event)
{
    const auto urls = event->mimeData()->urls();
    if (!urls.isEmpty()) {
        Q_EMIT droppedFile(urls.constFirst().toLocalFile());
        event->acceptProposedAction();
        return;
    }
    QWidget::dropEvent(event);
}

void ViewerWidget::wheelEvent(QWheelEvent* event)
{
    if (!_p->viewport) {
        QWidget::wheelEvent(event);
        return;
    }

    const QPoint focus = _p->viewport->mapFrom(this, event->position().toPoint());
    if (!_applyWheelZoom(event, focus)) {
        QWidget::wheelEvent(event);
    }
}

bool ViewerWidget::_applyWheelZoom(QWheelEvent* event, const QPoint& focus)
{
    if (!event || !_p->viewport) return false;
    double steps = event->angleDelta().y() / 120.0;
    if (qFuzzyIsNull(steps)) steps = event->pixelDelta().y() / 120.0;
    if (event->inverted()) steps = -steps;
    if (qFuzzyIsNull(steps)) return false;

    _p->viewport->setFrameView(false);
    const double factor = std::pow(1.1, steps);
    const double dpr = _p->viewport->devicePixelRatioF();
    const double nextZoom = std::clamp(zoom() * factor, 0.05, 32.0);
    _p->viewport->setZoom(nextZoom * dpr, ftk::V2I(qRound(focus.x() * dpr), qRound(focus.y() * dpr)));
    _p->autoFit = false;
    event->accept();
    return true;
}

void ViewerWidget::mousePressEvent(QMouseEvent* event)
{
    if (!_p->viewport) {
        QWidget::mousePressEvent(event);
        return;
    }

    if (event->button() == Qt::MiddleButton ||
        (event->button() == Qt::LeftButton && (event->modifiers() & Qt::AltModifier))) {
        _p->viewport->setFrameView(false);
        _p->panning = true;
        _p->panGlobalStart = event->globalPosition().toPoint();
        _p->panThrottle.restart();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }

    if (event->button() == Qt::LeftButton && event->modifiers() == Qt::NoModifier) {
        if (!_p->viewId.isEmpty()) {
            Q_EMIT viewActivated(_p->viewId);
        }
        Q_EMIT viewportClicked();
        event->accept();
        return;
    }

    QWidget::mousePressEvent(event);
}

void ViewerWidget::mouseMoveEvent(QMouseEvent* event)
{
    if (!_p->panning || !_p->viewport) {
        QWidget::mouseMoveEvent(event);
        return;
    }

    const QPoint globalNow = event->globalPosition().toPoint();
    const QPoint delta = globalNow - _p->panGlobalStart;
    if (delta.isNull() || (_p->panThrottle.isValid() && _p->panThrottle.elapsed() < 8)) {
        event->accept();
        return;
    }
    const ftk::V2I current = _p->viewport->viewPos();
    const double dpr = _p->viewport->devicePixelRatioF();
    _p->viewport->setViewPosAndZoom(ftk::V2I(current.x + qRound(delta.x() * dpr), current.y + qRound(delta.y() * dpr)), _p->viewport->zoom());
    _p->panGlobalStart = globalNow;
    _p->panThrottle.restart();
    _p->autoFit = false;
    event->accept();
}

void ViewerWidget::mouseReleaseEvent(QMouseEvent* event)
{
    if (_p->panning &&
        (event->button() == Qt::MiddleButton || event->button() == Qt::LeftButton)) {
        _p->panning = false;
        unsetCursor();
        _refreshOverlayGeometry();
        event->accept();
        return;
    }

    QWidget::mouseReleaseEvent(event);
}

bool ViewerWidget::eventFilter(QObject* obj, QEvent* event)
{
    if (_p->exposure && obj==_p->exposure && _p->ocio) {
        auto* edit=_p->exposure;
        if (event->type()==QEvent::KeyPress) {
            const int key=static_cast<QKeyEvent*>(event)->key();
            if (key==Qt::Key_Escape) {
                edit->setText(QString::number(_p->ocio->exposure(),'f',2));
                edit->setModified(false);
                setFocus();
                return true;
            }
            if (key==Qt::Key_Up || key==Qt::Key_Down) {
                _p->ocio->setExposure(_p->ocio->exposure()+(key==Qt::Key_Up?.1f:-.1f));
                edit->setText(QString::number(_p->ocio->exposure(),'f',2));
                return true;
            }
        }
        if (event->type()==QEvent::FocusOut) {
            if (edit->isModified() && edit->hasAcceptableInput())
                _p->ocio->setExposure(edit->text().toFloat());
            edit->setText(QString::number(_p->ocio->exposure(),'f',2));
        }
    }
    const bool watchingViewport = (obj == _p->viewport);
    const bool watchingOverlay = (obj == _p->overlay);
    if (!watchingViewport && !watchingOverlay) {
        return QWidget::eventFilter(obj, event);
    }

    switch (event->type()) {
    case QEvent::Wheel:
    {
        auto* wheelEvent = static_cast<QWheelEvent*>(event);
        if (!_p->viewport) {
            break;
        }

        QPoint focus = wheelEvent->position().toPoint();
        if (watchingOverlay && _p->overlay) {
            focus = _p->viewport->mapFromGlobal(_p->overlay->mapToGlobal(focus));
        }
        return _applyWheelZoom(wheelEvent, focus);
    }

    case QEvent::MouseButtonPress:
    {
        auto* mouseEvent = static_cast<QMouseEvent*>(event);
        if (mouseEvent->button() == Qt::MiddleButton ||
            (mouseEvent->button() == Qt::LeftButton && (mouseEvent->modifiers() & Qt::AltModifier))) {
            _p->viewport->setFrameView(false);
            _p->panning = true;
            _p->panGlobalStart = mouseEvent->globalPosition().toPoint();
            if (auto* widget = qobject_cast<QWidget*>(obj)) {
                widget->setCursor(Qt::ClosedHandCursor);
            }
            setCursor(Qt::ClosedHandCursor);
            mouseEvent->accept();
            return true;
        }

        if (mouseEvent->button() == Qt::LeftButton && mouseEvent->modifiers() == Qt::NoModifier) {
            const bool drawingMode =
                watchingOverlay &&
                _p->overlay &&
                _p->overlay->property("cgplay.annotationDrawingMode").toBool();
            if (!drawingMode) {
                if (!_p->viewId.isEmpty()) {
                    Q_EMIT viewActivated(_p->viewId);
                }
                Q_EMIT viewportClicked();
            }
        }
        break;
    }

    case QEvent::MouseMove:
    {
        auto* mouseEvent = static_cast<QMouseEvent*>(event);
        if (!_p->panning || !_p->viewport) {
            break;
        }

        const QPoint globalNow = mouseEvent->globalPosition().toPoint();
        const QPoint delta = globalNow - _p->panGlobalStart;
        const ftk::V2I current = _p->viewport->viewPos();
        const double dpr = _p->viewport->devicePixelRatioF();
        _p->viewport->setViewPosAndZoom(
            ftk::V2I(current.x + qRound(delta.x() * dpr), current.y + qRound(delta.y() * dpr)),
            _p->viewport->zoom());
        _p->panGlobalStart = globalNow;
        _p->autoFit = false;
        _refreshOverlayGeometry();
        mouseEvent->accept();
        return true;
    }

    case QEvent::MouseButtonRelease:
    {
        auto* mouseEvent = static_cast<QMouseEvent*>(event);
        if (_p->panning &&
            (mouseEvent->button() == Qt::MiddleButton || mouseEvent->button() == Qt::LeftButton)) {
            _p->panning = false;
            if (auto* widget = qobject_cast<QWidget*>(obj)) {
                widget->unsetCursor();
            }
            unsetCursor();
            _refreshOverlayGeometry();
            mouseEvent->accept();
            return true;
        }
        break;
    }

    default:
        break;
    }

    return QWidget::eventFilter(obj, event);
}

void ViewerWidget::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    drawRuntimeBackdrop(painter, rect(), this);
}

} // namespace cgplay
