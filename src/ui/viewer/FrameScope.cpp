#include "FrameScope.h"
#include "TlViewport.h"
#include "ViewerWidget.h"
#include "playback/api/IPlaybackService.h"
#include "playback/api/Timecode.h"

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSlider>
#include <QVBoxLayout>
#include <algorithm>
#include <array>
#include <vector>
#include <QFileInfo>
#include <cmath>

namespace cgplay {

QImage captureVisiblePicture(ViewerWidget* view)
{
    auto* viewport = view ? view->viewport() : nullptr;
    if (!viewport || !viewport->isValid() || viewport->size().isEmpty() ||
        !view->playbackService() || !view->playbackService()->isValid() ||
        !viewport->hasDrawnSourceFrame() || view->playbackService()->hasCompare()) return {};
    QImage image = viewport->grabFramebuffer();
    const auto visible = view->visibleVideoRect().normalized().intersected(QRectF(viewport->rect()));
    if (image.isNull() || visible.isEmpty()) return {};
    const double sx = double(image.width()) / viewport->width(), sy = double(image.height()) / viewport->height();
    const auto crop = QRectF(visible.x() * sx, visible.y() * sy, visible.width() * sx, visible.height() * sy)
        .toAlignedRect().intersected(image.rect());
    if (crop.isEmpty()) return {};
    image.setDevicePixelRatio(1);
    return image.copy(crop).convertToFormat(QImage::Format_RGB32);
}

QString displayedFrameLabel(ViewerWidget* view)
{
    auto* service = view ? view->playbackService() : nullptr;
    if (!service || !service->isValid()) return {};
    return QStringLiteral("%1    ·    第 %2 帧").arg(formatFrameTimecode(service->currentFrame(), service->fps()))
        .arg(service->currentFrame() + 1);
}

namespace {

constexpr int waveWidth = 512;
constexpr int waveHeight = 128;
struct Reading
{
    QImage warning;
    QImage waveform;
    double low = 0., high = 0.;
    int median = 0;
};

Reading inspect(const QImage& frame)
{
    Reading out;
    out.warning = frame.copy();
    std::array<int, 256> levels{};
    std::vector<int> wave(waveWidth * waveHeight, 0);
    for (int y = 0; y < frame.height(); ++y) {
        auto* row = reinterpret_cast<QRgb*>(out.warning.scanLine(y));
        for (int x = 0; x < frame.width(); ++x) {
            const QRgb color = row[x];
            // Rec.709 coefficients, applied to display code values (Y prime).
            const int luma = (2126 * qRed(color) + 7152 * qGreen(color) + 722 * qBlue(color) + 5000) / 10000;
            ++levels[luma];
            ++wave[(127 - luma / 2) * waveWidth + x * waveWidth / frame.width()];
            if (luma <= 4) { ++out.low; row[x] = qRgb(51, 133, 255); }
            else if (luma >= 250) { ++out.high; row[x] = qRgb(255, 95, 54); }
        }
    }
    const int samples = frame.width() * frame.height();
    out.low *= 100. / samples;
    out.high *= 100. / samples;
    int cumulative = 0;
    for (int i = 0; i < int(levels.size()); ++i) {
        cumulative += levels[i];
        if (cumulative * 2 >= samples) { out.median = i; break; }
    }
    out.waveform = QImage(waveWidth, waveHeight, QImage::Format_RGB32);
    for (int y = 0; y < waveHeight; ++y) {
        auto* row = reinterpret_cast<QRgb*>(out.waveform.scanLine(y));
        for (int x = 0; x < waveWidth; ++x) {
            const int density = wave[y * waveWidth + x];
            const int v = qMin(220, qRound(52 * std::log1p(density)));
            row[x] = density ? qRgb(23 + v / 2, 32 + v, 40 + v * 4 / 5) :
                y % 32 == 0 || y == 127 || x % 128 == 0 ? qRgb(53, 66, 74) : qRgb(16, 20, 24);
        }
    }
    return out;
}

QImage difference(const QImage& first, const QImage& second)
{
    QImage result(first.size(), QImage::Format_RGB32);
    for (int y = 0; y < first.height(); ++y) {
        const auto* a = reinterpret_cast<const QRgb*>(first.constScanLine(y));
        const auto* b = reinterpret_cast<const QRgb*>(second.constScanLine(y));
        auto* row = reinterpret_cast<QRgb*>(result.scanLine(y));
        for (int x = 0; x < first.width(); ++x) {
            const int delta = std::max({std::abs(qRed(a[x]) - qRed(b[x])),
                std::abs(qGreen(a[x]) - qGreen(b[x])), std::abs(qBlue(a[x]) - qBlue(b[x]))});
            row[x] = qRgb(qMin(255, delta * 5), qBound(0, delta * 3 - 50, 255), qMin(120, delta));
        }
    }
    return result;
}

QImage scopePicture(ViewerWidget* view)
{
    QImage picture = captureVisiblePicture(view);
    if (picture.width() > 1920 || picture.height() > 1080)
        return picture.scaled(1920, 1080, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return picture;
}

QString scopeTitle(ViewerWidget* view)
{
    return QFileInfo(view->playbackService()->currentPath()).fileName() +
        QStringLiteral("   ·   ") + displayedFrameLabel(view);
}

class FrameCanvas final : public QWidget
{
public:
    FrameCanvas(QImage picture, QLabel* text, QSlider* wipe, QWidget* parent)
        : QWidget(parent), frame(std::move(picture)), reading(inspect(frame)), sample(text), position(wipe)
    {
        setMinimumSize(280, 154);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setCursor(Qt::CrossCursor);
        setMouseTracking(true);
        setObjectName(QStringLiteral("FrameInspectionCanvas"));
        setAccessibleName(QStringLiteral("显示画面，移动鼠标取色，拖动比较参考帧"));
    }
    void setReference(const QImage& image)
    {
        ref = image.isNull() ? QImage{} : image.scaled(frame.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        diff = {};
        update();
    }
    void setMode(int index)
    {
        mode = index;
        if (mode == 3 && diff.isNull() && !ref.isNull()) diff = difference(frame, ref);
        position->setVisible(mode == 2);
        update();
    }
    QImage frame;
    Reading reading;
    QString title, displayLabel;
private:
    QRect area() const
    {
        auto box = QRect(QPoint(), frame.size().scaled(size(), Qt::KeepAspectRatio));
        box.moveCenter(rect().center());
        return box;
    }
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(), QColor("#0B0E10"));
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        auto target = area();
        p.drawImage(target, mode == 1 ? reading.warning : mode == 3 && !diff.isNull() ? diff : frame);
        if (mode != 2 || ref.isNull()) return;
        int split = target.width() * position->value() / 1000;
        p.setClipRect(QRect(target.topLeft(), QSize(split, target.height())));
        p.drawImage(target, ref);
        p.setClipping(false);
        p.setPen(QPen(QColor("#FF9B4B"), 2));
        p.drawLine(target.left() + split, target.top(), target.left() + split, target.bottom());
    }
    void mousePressEvent(QMouseEvent* event) override { mouseMoveEvent(event); }
    void mouseMoveEvent(QMouseEvent* event) override
    {
        auto point = event->position().toPoint();
        const QRect box = area();
        if (!box.contains(point)) return;
        const int x = (point.x() - box.x()) * frame.width() / box.width();
        const int y = (point.y() - box.y()) * frame.height() / box.height();
        if (mode == 2 && event->buttons().testFlag(Qt::LeftButton))
            position->setValue((point.x() - box.x()) * 1000 / box.width());
        const bool left = mode == 2 && !ref.isNull() && x * 1000 < frame.width() * position->value();
        const QColor c = (left ? ref : frame).pixelColor(x, y);
        sample->setText(QStringLiteral("%1    (%2, %3)     R %4    G %5    B %6     %7")
            .arg(left ? QStringLiteral("参考") : QStringLiteral("当前")).arg(x).arg(y)
            .arg(c.red()).arg(c.green()).arg(c.blue()).arg(c.name().toUpper()));
    }
    QImage ref, diff;
    QLabel* sample;
    QSlider* position;
    int mode = 0;
};

} // namespace

FrameScope::FrameScope(ViewerWidget* view) : QObject(view), _view(view) {}
void FrameScope::close() { if (_dialog) _dialog->close(); _dialog.clear(); }

void FrameScope::open()
{
    close();
    auto* service = _view->playbackService();
    if (!service || !service->isValid()) return;
    service->pause();
    QImage frame = scopePicture(_view);
    auto* dialog = new QDialog(_view);
    _dialog = dialog;
    dialog->setObjectName(QStringLiteral("FrameScope"));
    dialog->setWindowTitle(QStringLiteral("画面体检与参考帧"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    if (qApp->property("cgplay.automationBackground").toBool()) {
        dialog->setAttribute(Qt::WA_DontShowOnScreen);
        dialog->setAttribute(Qt::WA_ShowWithoutActivating);
    }
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(16,16,16,16);
    layout->setSpacing(10);
    if (frame.isNull()) {
        layout->addWidget(new QLabel(QStringLiteral("请先在单画面模式下显示一帧，再打开画面体检。"),dialog));
        dialog->show();
        return;
    }
    dialog->resize(960,760);
    auto* row = new QHBoxLayout();
    auto* modes = new QComboBox(dialog);
    modes->setObjectName(QStringLiteral("ScopeMode"));
    modes->setAccessibleName(QStringLiteral("画面分析方式"));
    modes->setMinimumHeight(34);
    row->addWidget(modes);
    row->addStretch();
    auto* freeze = new QPushButton(QStringLiteral("固定为参考帧"),dialog);
    auto* forget = new QPushButton(QStringLiteral("清除参考"),dialog);
    auto* refresh = new QPushButton(QStringLiteral("重新取帧"),dialog);
    freeze->setObjectName(QStringLiteral("ScopePin"));
    forget->setObjectName(QStringLiteral("ScopeClear"));
    refresh->setObjectName(QStringLiteral("ScopeRefresh"));
    for (auto* b : {freeze,forget,refresh}) { b->setAutoDefault(false); b->setMinimumHeight(34); row->addWidget(b); }
    layout->addLayout(row);
    auto* header = new QLabel(dialog);
    header->setObjectName(QStringLiteral("ScopeHeader"));
    header->setTextFormat(Qt::PlainText);
    header->setWordWrap(true);
    layout->addWidget(header);
    auto* sample = new QLabel(dialog);
    sample->setObjectName(QStringLiteral("ScopeRGB"));
    auto* split = new QSlider(Qt::Horizontal,dialog);
    split->setAccessibleName(QStringLiteral("参考帧划像位置"));
    split->setRange(0,1000); split->setValue(500);
    auto* canvas = new FrameCanvas(std::move(frame),sample,split,dialog);
    canvas->title = scopeTitle(_view);
    canvas->displayLabel = _view->inspectionLabel();
    layout->addWidget(canvas,1);
    layout->addWidget(split);
    layout->addWidget(sample);
    auto* strip = new QHBoxLayout();
    auto* wave = new QLabel(dialog);
    wave->setObjectName(QStringLiteral("ScopeWaveform"));
    wave->setScaledContents(true);
    wave->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    wave->setFixedHeight(waveHeight);
    wave->setAccessibleName(QStringLiteral("亮度波形，纵轴由下至上为 0 到 255"));
    strip->addWidget(wave,1);
    auto* stats = new QLabel(dialog);
    stats->setObjectName(QStringLiteral("ScopeStats"));
    const auto showStats = [canvas, wave, stats, sample] {
        const auto& r = canvas->reading;
        wave->setPixmap(QPixmap::fromImage(r.waveform));
        stats->setText(QStringLiteral("亮度波形    Y′ 0 – 255\n中位亮度     %1\n蓝色   ≤ 4      %2%\n橙色   ≥ 250   %3%")
            .arg(r.median).arg(r.low,0,'f',2).arg(r.high,0,'f',2));
        sample->setText(QStringLiteral("移到画面上取色    ·    显示 RGB 8 位"));
    };
    showStats();
    stats->setMinimumWidth(195);
    strip->addWidget(stats);
    layout->addLayout(strip);
    auto* caption = new QLabel(dialog);
    caption->setWordWrap(true);
    caption->setTextFormat(Qt::PlainText);
    layout->addWidget(caption);
    const auto describe = [caption,canvas](int index) {
        QString text;
        if (index == 2) text = QStringLiteral("左侧为参考帧，右侧为当前画面。拖动画面或滑块比较。");
        if (index == 3) text = QStringLiteral("差异越大颜色越亮。不同机位、缩放或显示变换也会产生差异。");
        caption->setText(QStringLiteral("%1    显示采样 %2 × %3    ·    %4")
            .arg(text).arg(canvas->frame.width()).arg(canvas->frame.height()).arg(canvas->displayLabel));
    };
    connect(split,&QSlider::valueChanged,canvas,[canvas] { canvas->update(); });
    connect(modes,&QComboBox::currentIndexChanged,dialog,[canvas,describe](int index) {
        canvas->setMode(index); describe(index);
    });
    const auto populate = [this,canvas,modes,header,forget,describe](int desired) {
        const auto& frame = canvas->frame;
        const auto& title = canvas->title;
        const bool pinned = !_reference.isNull();
        const bool match = pinned && std::abs(double(_reference.width()) * frame.height() /
            (double(_reference.height()) * frame.width()) - 1.) < .01;
        canvas->setReference(match ? _reference : QImage{});
        const QSignalBlocker blocked(modes);
        modes->clear();
        modes->addItems({QStringLiteral("当前画面"), QStringLiteral("明暗警示")});
        if (match) modes->addItems({QStringLiteral("参考帧划像"),QStringLiteral("差异热图")});
        modes->setCurrentIndex(desired >= 0 && desired < modes->count() ? desired : 0);
        canvas->setMode(modes->currentIndex());
        describe(modes->currentIndex());
        forget->setEnabled(pinned);
        const auto width = qMax(230,header->parentWidget()->width()-62);
        const QString both = pinned ? title + QStringLiteral("    /    参考   ") + _referenceName : title;
        header->setToolTip(both.toHtmlEscaped());
        header->setText(header->fontMetrics().elidedText(both,Qt::ElideMiddle,width) +
            (pinned && !match ? QStringLiteral("\n参考帧与当前画幅不同。请先适应画面，或重新固定参考帧。") : QString()));
    };
    connect(freeze,&QPushButton::clicked,dialog,[this,canvas,populate] {
        _reference = canvas->frame;
        _referenceName = canvas->title;
        populate(2);
    });
    connect(forget,&QPushButton::clicked,dialog,[this,populate] { _reference={}; _referenceName.clear(); populate(0); });
    connect(refresh,&QPushButton::clicked,dialog,[this,canvas,populate,modes,showStats,sample] {
        auto* current = _view->playbackService();
        if (current && current->isValid()) current->pause();
        QImage next = scopePicture(_view);
        if (next.isNull()) {
            sample->setText(QStringLiteral("未取得新画面，保留上次取帧。请切换到单画面后重试。"));
            return;
        }
        canvas->frame = std::move(next);
        canvas->reading = inspect(canvas->frame);
        canvas->title = scopeTitle(_view);
        canvas->displayLabel = _view->inspectionLabel();
        showStats();
        populate(modes->currentIndex());
    });
    populate(2);
    dialog->show();
}

} // namespace cgplay
