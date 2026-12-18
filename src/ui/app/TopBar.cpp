#include "TopBar.h"
#include <QFileIconProvider>
#include <QFileInfo>
#include <QDir>
#include "../../common/theme/ReviewStyle.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QToolTip>
#include <QApplication>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QWindow>

#include <cmath>

namespace cgplay {

using review::Glyph;

struct TopBar::Private
{
    QLabel* logoLabel = nullptr;
    QPushButton* btnFile = nullptr;
    QPushButton* btnView = nullptr;
    QPushButton* btnWindow = nullptr;
    QPushButton* btnOtio = nullptr;
    QPushButton* btnColor = nullptr;
    QPushButton* btnAudio = nullptr;
    QPushButton* btnPlayback = nullptr;
    QPushButton* btnHelp = nullptr;

    QLabel* lblFPS = nullptr;
    QLabel* lblDecoder = nullptr;
    QLabel* lblCodec = nullptr;
    QLabel* lblResolution = nullptr;
    QPushButton* btnSettings = nullptr;
    QPushButton* btnMenu = nullptr;
    QPushButton* btnMin = nullptr;
    QPushButton* btnMax = nullptr;
    QPushButton* btnClose = nullptr;
    QToolButton* focus = nullptr;
    QToolButton* left = nullptr;
    QToolButton* right = nullptr;
    QString title;
    QRect titleRect;

    QPoint dragPos;
    bool dragging = false;
};

TopBar::TopBar(QWidget* parent)
    : QWidget(parent)
    , _p(std::make_unique<Private>())
{
    setFixedHeight(58);
    _setupUI();
    applyReviewStyle();
}

TopBar::~TopBar() = default;

QPushButton* TopBar::fileMenuBtn() const { return _p->btnFile; }
QPushButton* TopBar::viewMenuBtn() const { return _p->btnView; }
QPushButton* TopBar::windowMenuBtn() const { return _p->btnWindow; }
QPushButton* TopBar::otioMenuBtn() const { return _p->btnOtio; }
QPushButton* TopBar::colorMenuBtn() const { return _p->btnColor; }
QPushButton* TopBar::audioMenuBtn() const { return _p->btnAudio; }
QPushButton* TopBar::playMenuBtn() const { return _p->btnPlayback; }
QPushButton* TopBar::helpMenuBtn() const { return _p->btnHelp; }
QLabel* TopBar::fpsLabel() const { return _p->lblFPS; }
QLabel* TopBar::decoderLabel() const { return _p->lblDecoder; }
QLabel* TopBar::codecLabel() const { return _p->lblCodec; }
QLabel* TopBar::resolutionLabel() const { return _p->lblResolution; }
QPushButton* TopBar::settingsButton() const { return _p->btnSettings; }
QPushButton* TopBar::menuButton() const { return _p->btnMenu; }

QPushButton* TopBar::_makeMenuBtn(const QString& text)
{
    auto* btn = new QPushButton(text, this);
    btn->setFlat(true);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setFixedHeight(46);
    btn->setProperty("cgplay.menuButton",true);
    return btn;
}

QPushButton* TopBar::_makeWindowBtn(const QString& text, const QString& tip, bool danger)
{
    auto* btn = new QPushButton(text, this);
    btn->setFlat(true);
    btn->setToolTip(tip);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setFixedSize(39, 34);
    btn->setAccessibleName(tip);
    btn->setProperty("danger",danger);
    return btn;
}

QLabel* TopBar::_makeStatusLabel(const QString& text)
{
    auto* label = new QLabel(text, this);
    label->setStyleSheet(
        "QLabel{color:#dce1e8;background:transparent;font-family:'Segoe UI';font-size:12px;padding:0 10px;}");
    return label;
}

void TopBar::_setupUI()
{
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(18, 0, 10, 0);
    layout->setSpacing(0);

    auto* badge = new QLabel(this);
    badge->setFixedSize(34,34);
    auto icon = qApp->windowIcon();
    if (icon.isNull()) icon = QFileIconProvider().icon(QFileInfo(QCoreApplication::applicationFilePath()));
    badge->setPixmap(icon.pixmap(QSize(34,34),devicePixelRatioF()));
    badge->setAttribute(Qt::WA_TransparentForMouseEvents);
    badge->setStyleSheet("background:transparent;padding:0;border:none;");
    layout->addWidget(badge, 0, Qt::AlignVCenter);
    layout->addSpacing(9);
    _p->logoLabel = new QLabel("CGPlay", this);
    _p->logoLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    layout->addWidget(_p->logoLabel);
    layout->addSpacing(16);

    _p->btnFile = _makeMenuBtn(QStringLiteral("文件"));
    _p->btnView = _makeMenuBtn(QStringLiteral("视图"));
    _p->btnWindow = _makeMenuBtn(QStringLiteral("窗口"));
    _p->btnOtio = _makeMenuBtn(QStringLiteral("OTIO"));
    _p->btnColor = _makeMenuBtn(QStringLiteral("颜色"));
    _p->btnAudio = _makeMenuBtn(QStringLiteral("音频"));
    _p->btnPlayback = _makeMenuBtn(QStringLiteral("播放"));
    _p->btnHelp = _makeMenuBtn(QStringLiteral("帮助"));

    for(auto* button : {_p->btnFile, _p->btnView, _p->btnPlayback, _p->btnColor,
                         _p->btnAudio, _p->btnWindow, _p->btnHelp, _p->btnOtio})
        layout->addWidget(button);
    // OTIO stays reachable in the overflow menu on every width.
    _p->btnOtio->hide();
    layout->addStretch();

    _p->lblFPS = _makeStatusLabel("-- FPS");
    _p->lblDecoder = _makeStatusLabel("--");
    _p->lblCodec = _makeStatusLabel("--");
    _p->lblResolution = _makeStatusLabel("--");
    for (auto* label : {_p->lblFPS, _p->lblDecoder, _p->lblCodec, _p->lblResolution})
        label->hide();

    auto toggle = [this,layout](const char* id, const QString& name, int width) {
        auto* b=new QToolButton(this);
        b->setObjectName(QString::fromLatin1(id)); b->setCheckable(true);
        b->setFixedSize(width,35); b->setAccessibleName(name); b->setToolTip(name);
        b->setCursor(Qt::PointingHandCursor); b->setIconSize(QSize(20,20));
        layout->addWidget(b);
        return b;
    };
    _p->focus=toggle("WorkspaceFocus", QStringLiteral("专注模式"),114);
    _p->focus->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    _p->focus->setText(QStringLiteral("专注模式"));
    connect(_p->focus,&QToolButton::toggled,this,[this](bool on){
        _p->focus->setText(on ? QStringLiteral("退出专注") : QStringLiteral("专注模式"));
    });
    layout->addSpacing(14);
    _p->left=toggle("WorkspacePlaylist", QStringLiteral("播放列表"),38);
    layout->addSpacing(8);
    _p->right=toggle("WorkspaceReview", QStringLiteral("审阅面板"),38);
    layout->addSpacing(10);
    _p->btnSettings = _makeWindowBtn(QString(), QStringLiteral("设置"));
    _p->btnSettings->setObjectName(QStringLiteral("TopBarSettings"));
    _p->btnSettings->setAccessibleName(QStringLiteral("设置"));
    _p->btnMenu = _makeWindowBtn(QString(), QStringLiteral("菜单"));
    _p->btnMin = _makeWindowBtn(QString(), QStringLiteral("最小化"));
    _p->btnMax = _makeWindowBtn(QString(), QStringLiteral("最大化"));
    _p->btnClose = _makeWindowBtn(QString(), QStringLiteral("关闭"), true);

    _p->btnSettings->setToolTip(QStringLiteral("设置"));
    _p->btnMenu->setToolTip(QString::fromUtf8("菜单"));
    _p->btnMin->setToolTip(QString::fromUtf8("最小化"));
    _p->btnMax->setToolTip(QString::fromUtf8("最大化 / 还原"));
    _p->btnClose->setToolTip(QString::fromUtf8("关闭"));

    layout->addWidget(_p->btnSettings);
    layout->addSpacing(2);
    layout->addWidget(_p->btnMenu);
    layout->addSpacing(4);
    layout->addWidget(_p->btnMin);
    layout->addWidget(_p->btnMax);
    layout->addWidget(_p->btnClose);

    connect(_p->btnMin, &QPushButton::clicked, this, [this] {
        if (auto* w = window()) {
            w->showMinimized();
        }
    });
    connect(_p->btnMax, &QPushButton::clicked, this, &TopBar::_toggleMaximized);
    connect(_p->btnClose, &QPushButton::clicked, this, [this] {
        if (auto* w = window()) {
            w->close();
        }
    });
}

QToolButton* TopBar::focusButton() const { return _p->focus; }
QToolButton* TopBar::leftButton() const { return _p->left; }
QToolButton* TopBar::rightButton() const { return _p->right; }

void TopBar::setDocumentPaths(const QString& mediaPath, const QString& sessionPath)
{
    // Project identity belongs in the details. It must not compete with or
    // displace the active filename, even when the window is very wide.
    _p->title = mediaPath.isEmpty() ? QFileInfo(sessionPath).completeBaseName()
                                    : QFileInfo(mediaPath).fileName();
    QStringList paths{sessionPath, mediaPath};
    paths.removeAll(QString{});
    const QString details = QDir::toNativeSeparators(paths.join(QLatin1Char('\n')));
    if (details != toolTip() && !toolTip().isEmpty() && QToolTip::text() == toolTip())
        QToolTip::hideText();
    setAccessibleName(_p->title);
    setAccessibleDescription(details);
    setToolTip(details);
    _p->titleRect = {};
    update();
}

bool TopBar::event(QEvent* event)
{
    if (event->type() == QEvent::ToolTip) {
        auto* help = static_cast<QHelpEvent*>(event);
        if (!_p->titleRect.contains(help->pos()) || toolTip().isEmpty()) {
            event->ignore();
            return true;
        }
        QToolTip::showText(help->globalPos(), toolTip(), this, _p->titleRect);
        return true;
    }
    return QWidget::event(event);
}

void TopBar::applyReviewStyle()
{
    _p->logoLabel->setStyleSheet(QStringLiteral("QLabel{background:transparent;color:%1;font:700 21px 'Segoe UI';padding:0;border:0;}").arg(review::text().name()));
    for (auto* b : findChildren<QPushButton*>()) {
        b->setStyleSheet(b->property("cgplay.menuButton").toBool()
            ? QStringLiteral("QPushButton{background:transparent;color:%1;border:0;padding:0 13px;font:500 16px 'Microsoft YaHei UI';}"
                             "QPushButton:hover{background:%2;border-radius:5px;color:%3;}")
                  .arg(review::mix(review::text(),review::panel(),14).name(),review::hover().name(),review::accent().name())
            : QStringLiteral("QPushButton{background:transparent;border:0;padding:0;border-radius:5px;}"
                             "QPushButton:hover{background:%1;}")
                  .arg(b->property("danger").toBool()?QStringLiteral("#bc3c3c"):review::hover().name()));
    }
    for(auto* b : {_p->focus,_p->left,_p->right})b->setStyleSheet(review::flatButtons(14));
    _p->focus->setIcon(review::icon(Glyph::Focus));
    _p->left->setIcon(review::icon(Glyph::Left));
    _p->right->setIcon(review::icon(Glyph::Right));
    update();
}

void TopBar::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    const int w = width();
    for (auto* button : {_p->btnWindow, _p->btnColor, _p->btnAudio})
        button->setVisible(w >= 1030);
    for (auto* button : {_p->btnFile, _p->btnView, _p->btnPlayback, _p->btnHelp})
        button->setVisible(w >= 795);
    _p->focus->setToolButtonStyle(w < 1130 ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextBesideIcon);
    _p->focus->setFixedWidth(w < 1130 ? 38 : 114);
    _p->logoLabel->setVisible(w >= 560);
}

void TopBar::_toggleMaximized()
{
    if (auto* w = window()) {
        w->isMaximized() ? w->showNormal() : w->showMaximized();
    }
}

void TopBar::paintEvent(QPaintEvent* event)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    if (review::studio()) painter.fillRect(rect(), QColor("#17191d"));
    // The menus and window controls are asymmetric. Use the actual gap and
    // move off center only when necessary to keep the active file readable.
    const int left = (!_p->btnHelp->isHidden() ? _p->btnHelp->geometry().right() :
                      !_p->logoLabel->isHidden() ? _p->logoLabel->geometry().right() : 52) + 14;
    const int right = _p->focus->x() - 14;
    const int available = right - left;
    _p->titleRect = {};
    if (!_p->title.isEmpty() && available >= 32) {
        painter.setFont(review::font(15, QFont::DemiBold));
        const QFontMetrics fm(painter.font());
        const int badge = available >= fm.horizontalAdvance(_p->title) + 28 ? 28 : 0;
        const QString title = fm.elidedText(_p->title, Qt::ElideMiddle, available - badge);
        const int total = badge + fm.horizontalAdvance(title);
        const int start = qBound(left, (width() - total) / 2, qMax(left, right - total));
        _p->titleRect = QRect(start, (height() - 32) / 2, total, 32);
        painter.save();
        painter.setClipRect(QRect(left, 0, available, height()));
        if (badge) {
            const QColor color = review::studio() ? review::secondary() :
                review::mix(review::text(), review::bar(), 20);
            review::draw(painter, Glyph::Layers, QRectF(start, (height() - 19) / 2., 19, 19), color);
        }
        painter.setPen(review::text());
        painter.drawText(QRect(start + badge, 0, total - badge + 2, height()),
                         Qt::AlignVCenter | Qt::AlignLeft, title);
        painter.restore();
    }
    painter.setPen(review::border());
    painter.drawLine(_p->left->x()-8,19,_p->left->x()-8,height()-19);

    auto drawWindowGlyph = [&](QPushButton* button, int type, bool danger = false) {
        if (!button) {
            return;
        }

        const QRect r = button->geometry();
        const bool hover = button->underMouse();
        const QColor textColor = review::text();
        const QColor color = danger ? textColor : (hover ? textColor.lighter(115) : textColor);
        QPen pen(color);
        pen.setWidthF(1.35);
        pen.setCapStyle(Qt::RoundCap);
        pen.setJoinStyle(Qt::RoundJoin);
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);

        const QPointF c = r.center();
        switch (type) {
        case 0:
            painter.drawLine(QPointF(c.x() - 5.0, c.y() + 0.5), QPointF(c.x() + 5.0, c.y() + 0.5));
            break;
        case 1:
            painter.drawRect(QRectF(c.x() - 4.8, c.y() - 4.5, 9.6, 9.0));
            break;
        case 2:
            painter.drawLine(QPointF(c.x() - 4.2, c.y() - 4.2), QPointF(c.x() + 4.2, c.y() + 4.2));
            painter.drawLine(QPointF(c.x() + 4.2, c.y() - 4.2), QPointF(c.x() - 4.2, c.y() + 4.2));
            break;
        case 3:
            painter.setBrush(color);
            painter.setPen(Qt::NoPen);
            painter.drawEllipse(QRectF(c.x() - 1.25, c.y() - 5.2, 2.5, 2.5));
            painter.drawEllipse(QRectF(c.x() - 1.25, c.y() - 1.25, 2.5, 2.5));
            painter.drawEllipse(QRectF(c.x() - 1.25, c.y() + 2.7, 2.5, 2.5));
            break;
        case 4: {
            painter.drawEllipse(QRectF(c.x() - 3.1, c.y() - 3.1, 6.2, 6.2));
            for (int i = 0; i < 8; ++i) {
                const double angle = i * 3.14159265358979323846 / 4.0;
                const QPointF inner(c.x() + std::cos(angle) * 5.0, c.y() + std::sin(angle) * 5.0);
                const QPointF outer(c.x() + std::cos(angle) * 7.0, c.y() + std::sin(angle) * 7.0);
                painter.drawLine(inner, outer);
            }
            break;
        }
        default:
            break;
        }
    };

    drawWindowGlyph(_p->btnSettings, 4);
    drawWindowGlyph(_p->btnMenu, 3);
    drawWindowGlyph(_p->btnMin, 0);
    drawWindowGlyph(_p->btnMax, 1);
    drawWindowGlyph(_p->btnClose, 2, true);

    painter.setPen(review::border());
    painter.drawLine(0, height() - 1, width(), height() - 1);
    QWidget::paintEvent(event);
}

void TopBar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        if (auto* w = window()) {
            if (auto* handle = w->windowHandle(); handle && handle->startSystemMove()) {
                _p->dragging = false;
                event->accept();
                return;
            }
        }
        _p->dragging = true;
        _p->dragPos = event->globalPosition().toPoint() - window()->frameGeometry().topLeft();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void TopBar::mouseMoveEvent(QMouseEvent* event)
{
    if (_p->dragging && (event->buttons() & Qt::LeftButton)) {
        if (auto* w = window()) {
            if (w->isMaximized()) {
                w->showNormal();
                _p->dragPos = QPoint(width() / 2, height() / 2);
            }
            w->move(event->globalPosition().toPoint() - _p->dragPos);
        }
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void TopBar::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        _p->dragging = false;
    }
    QWidget::mouseReleaseEvent(event);
}

void TopBar::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        _toggleMaximized();
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

} // namespace cgplay
