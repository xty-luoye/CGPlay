// CGPlay TimelineWidget - Filmstrip Timeline with Marker + Thumbnail + Frame tracks
#include "TimelineWidget.h"
#include "../../common/theme/ReviewStyle.h"
#include <QPointer>
#include <QToolTip>
#include "annotation/ReviewExport.h"
#include "media/ThumbnailService.h"
#include "playback/api/IPlaybackService.h"
#include "playback/api/Timecode.h"
#include "playback/api/PlaybackServiceSignals.h"
#include "common/jobs/JobSystem.h"

#include <QtConcurrent>
#include <QFutureWatcher>
#include <QElapsedTimer>
#include <QApplication>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QEvent>
#include <QHideEvent>
#include <QMouseEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QTimer>
#include <QToolButton>
#include <cmath>
#include <algorithm>
#include <memory>

namespace cgplay {

static const QColor kInPoint(QColor(0x2E, 0xCC, 0x71));
static const QColor kOutPoint(QColor(0xE7, 0x4C, 0x3C));
static constexpr int kTotalH = 132;
static constexpr int kThumbnailStartDelayMs = 500;

struct TimelineThumb {
    int frame = 0;
    QImage image;
};

using SharedTimelineThumb = ThumbnailFrame;

static QVector<TimelineThumb> buildTimelineThumbs(
    const QString& path,
    int totalFrames,
    double fps,
    int count,
    const OcioManager::PreviewTransformSettings& previewSettings,
    JobContext* job)
{
    QVector<TimelineThumb> out;
    const auto sharedThumbs = ThumbnailService::buildTimelineThumbnails(
        path,
        totalFrames,
        fps,
        count,
        previewSettings,
        job);
    out.reserve(sharedThumbs.size());
    for (const auto& thumb : sharedThumbs) {
        out.push_back({thumb.frame, thumb.image});
    }
    return out;
}

class TimelineBar : public QWidget {
public:
    int currentFrame = 0;
    int totalFrames = 1;
    int inPoint = -1;
    int outPoint = -1;
    double fps = 24.0;
    bool displaySeconds = false;
    QVector<review::Mark> markers;
    QString activeId;
    std::function<void(const review::Mark&)> onMarker;
    struct Flag { int first, last; QRect box; };
    mutable QVector<Flag> flags;
    QVector<TimelineThumb> thumbnails;
    QString thumbStatus;
    bool thumbnailsLoading = false;
    std::function<void(int)> onSeek;

    explicit TimelineBar(QWidget* p = nullptr)
        : QWidget(p)
    {
        setObjectName(QStringLiteral("ReviewFilmstrip"));
        setMinimumHeight(52);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setMouseTracking(true);
        setCursor(Qt::PointingHandCursor);
    }

    int frameToX(int f) const
    {
        if (totalFrames <= 1 || width() < 2) return 0;
        // Each sample starts at frame / fps. The rightmost pixel also
        // represents the last sample so both endpoints remain reachable.
        if (f >= totalFrames - 1) return width() - 1;
        return qRound(double(qMax(0,f)) * (width()-1) / totalFrames);
    }
    int xToFrame(int x) const
    {
        if (totalFrames < 2 || width() < 2) return 0;
        const double normalized = double(std::clamp(x,0,width()-1)) / (width()-1);
        return qBound(0,qRound(normalized*totalFrames),totalFrames-1);
    }
    QRect tickLabelRect(int x, const QString& text, const QFontMetrics& metrics) const
    {
        const int labelWidth = std::min(std::max(1, width() - 4), metrics.horizontalAdvance(text) + 8);
        const int left = std::clamp(x - labelWidth / 2, 2, std::max(2, width() - labelWidth - 2));
        return QRect(left, 3, labelWidth, 18);
    }
    void invalidateStaticLayer()
    {
        _staticLayerDirty = true;
    }
    void updateFrameVisual(int frame, int total, double fpsValue)
    {
        const int nextTotal = std::max(1, total);
        const double nextFps = fpsValue > 0.0 ? fpsValue : 24.0;
        if (totalFrames != nextTotal || std::abs(fps - nextFps) > 0.001) {
            totalFrames = nextTotal;
            fps = nextFps;
            currentFrame = frame;
            invalidateStaticLayer();
            update();
            return;
        }
        if (currentFrame != frame) {
            const QRect dirtyRect = _frameDirtyRect(currentFrame, frame);
            currentFrame = frame;
            update(dirtyRect);
        }
    }
    void setInOutPointsState(int inFrame, int outFrame)
    {
        if (inPoint == inFrame && outPoint == outFrame) {
            return;
        }
        inPoint = inFrame;
        outPoint = outFrame;
        invalidateStaticLayer();
        update();
    }
    void clearTransientLabels()
    {
        _pressedFlag = false;
        if (!toolTip().isEmpty()) setToolTip({});
    }
    const Flag* flagAt(const QPoint& point) const
    {
        _ensureStaticLayer();
        for (const auto& flag : flags)
            if (flag.box.adjusted(-1,-2,1,5).contains(point)) return &flag;
        return nullptr;
    }
    int selectedIn(const Flag& flag) const
    {
        const auto first=markers.cbegin()+flag.first;
        const auto end=markers.cbegin()+flag.last+1;
        auto it=std::lower_bound(first,end,currentFrame,[](const review::Mark& mark,int f){return mark.frame<f;});
        if(it==end || it->frame!=currentFrame)return -1;
        const int at=int(it-markers.cbegin());
        if (!activeId.isEmpty()) {
            for (;it!=end && it->frame==currentFrame;++it)
                if(it->id==activeId)return int(it-markers.cbegin());
        }
        return at;
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        _ensureStaticLayer();

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        if (!_staticLayerCache.isNull()) {
            p.drawPixmap(0, 0, _staticLayerCache);
        } else {
            _paintStaticLayer(p);
        }
        _paintDynamicLayer(p);
    }

    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton) {
            if (const auto* flag = flagAt(e->pos())) {
                const int at=selectedIn(*flag);
                const int next = at>=flag->first && at<flag->last ? at+1 : flag->first;
                _pressedFlag=true;
                const auto mark=markers.at(next);
                if(onMarker) onMarker(mark);
                e->accept();
                return;
            }
            _pressedFlag=false;
            _lastSeekFrame = xToFrame(e->pos().x());
            _seekThrottle.restart();
            if (onSeek) onSeek(_lastSeekFrame);
            e->accept();
        }
    }

    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (_pressedFlag) { e->accept(); return; }
        if (!(e->buttons() & Qt::LeftButton)) {
            const auto* flag = flagAt(e->pos());
            QString tip;
            if (flag) {
                const auto& m = markers[flag->first];
                tip = QStringLiteral("批注 %1  ·  %2").arg(review::number(flag->first+1),formatFrameTimecode(m.frame,fps));
                if(flag->last>flag->first)tip+=QStringLiteral("  ·  共 %1 条，单击依次查看").arg(flag->last-flag->first+1);
            }
            if (toolTip()!=tip) setToolTip(tip);
        }
        if (e->buttons() & Qt::LeftButton) {
            const int frame = xToFrame(e->pos().x());
            if (frame != _lastSeekFrame && (!_seekThrottle.isValid() || _seekThrottle.elapsed() >= 12)) {
                _lastSeekFrame = frame;
                _seekThrottle.restart();
                if (onSeek) onSeek(frame);
            }
            e->accept();
        }
    }

    void mouseReleaseEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton) {
            if (_pressedFlag) { _pressedFlag=false; e->accept(); return; }
            const int frame = xToFrame(e->pos().x());
            if (onSeek && _lastSeekFrame != frame) onSeek(frame);
            _lastSeekFrame = frame;
            e->accept();
            return;
        }
        QWidget::mouseReleaseEvent(e);
    }

    void leaveEvent(QEvent* e) override
    {
        setToolTip({});
        QWidget::leaveEvent(e);
    }

    void hideEvent(QHideEvent* e) override
    {
        clearTransientLabels();
        QWidget::hideEvent(e);
    }

private:
    QRect _frameDirtyRect(int oldFrame, int newFrame) const
    {
        if (width() <= 0 || height() <= 0 || totalFrames <= 1) {
            return rect();
        }
        const int clampedOld = std::clamp(oldFrame, 0, totalFrames - 1);
        const int clampedNew = std::clamp(newFrame, 0, totalFrames - 1);
        const int left = std::max(0, std::min(frameToX(clampedOld), frameToX(clampedNew)) - 56);
        const int right = std::min(width() - 1, std::max(frameToX(clampedOld), frameToX(clampedNew)) + 56);
        return QRect(left, 0, std::max(1, right - left + 1), height());
    }

    void _ensureStaticLayer() const
    {
        const qreal dpr=devicePixelRatioF();
        const auto physical=size()*dpr;
        if (!_staticLayerDirty && _staticLayerCache.size()==physical &&
            qFuzzyCompare(_staticLayerCache.devicePixelRatioF(),dpr)) return;
        flags.clear();
        if (size().isEmpty()) { _staticLayerCache=QPixmap(); return; }
        QPixmap cache(physical);
        cache.setDevicePixelRatio(dpr);
        cache.fill(Qt::transparent);
        QPainter p(&cache);
        p.setRenderHint(QPainter::Antialiasing);
        _paintStaticLayer(p);
        p.end();
        _staticLayerCache=cache;
        _staticLayerDirty=false;
    }

    void changeEvent(QEvent* event) override
    {
        if (event->type()==QEvent::PaletteChange || event->type()==QEvent::StyleChange ||
            event->type()==QEvent::FontChange) invalidateStaticLayer();
        QWidget::changeEvent(event);
    }
    int filmTop() const { return height()<86 ? 40 : 48; }
    void paintFlag(QPainter& p, const Flag& f, int at) const
    {
        const bool current=at>=0;
        const int index=current?at:f.first;
        const QColor bg=current?review::accent():(markers[index].resolved?QColor("#87c9b9"):QColor("#e6b184"));
        const int x=frameToX(markers[index].frame);
        const int y=f.box.bottom()+1;
        p.setPen(Qt::NoPen);p.setBrush(bg);
        p.drawRoundedRect(QRectF(f.box),4,4);
        const qreal tip=qBound<qreal>(f.box.left()+4,x,f.box.right()-4);
        p.drawPolygon(QPolygonF{{tip-4,qreal(y-1)},{tip+4,qreal(y-1)},{qreal(x),qreal(filmTop())}});
        p.setPen(bg.lightness()>125?QColor("#211b16"):QColor(Qt::white));
        p.setFont(review::font(12,QFont::DemiBold,true));
        p.drawText(f.box,Qt::AlignCenter,review::number(index+1)+(f.first==f.last ? QString() : QStringLiteral("+")));
    }
    void _paintStaticLayer(QPainter& p) const
    {
        const int w=width(),top=filmTop(),bottom=height()-qMin(13,height()/9);
        if(review::studio()) p.fillRect(rect(),review::track());
        p.setFont(review::font(13,QFont::Medium));
        const QFontMetrics fm(p.font());
        const double rate=std::isfinite(fps) && fps>0.?fps:24.;
        const double seconds=double(qMax(1,totalFrames))/rate;
        const double required=seconds*qMax(60,fm.horizontalAdvance(formatFrameTimecode(totalFrames-1,rate))+10)/qMax(1,w);
        double step=1.;
        for (const double choice : {1.,2.,5.,10.,15.,30.,60.,120.,300.,600.,900.,1800.,3600.}) {
            step=choice;
            if(step>=required)break;
        }
        if (required>step)step=std::ceil(required/3600.)*3600.;
        int lastRight=-1;
        const int numTicks=qMin(1000,int(std::ceil(seconds/step)));
        const auto tickColor=review::mix(review::track(),review::secondary(),43);
        for (int tick=0;tick<numTicks;++tick) {
            const double t=tick*step;
            const int frame=qRound(t*rate);
            if (frame>=totalFrames)break;
            const int x=frameToX(frame);
            QString label;
            if (seconds<60. || displaySeconds)
                label=QString::number(qRound64(t)).rightJustified(2,QLatin1Char('0'))+QStringLiteral("s");
            else label=formatFrameTimecode(frame,rate).section(QLatin1Char(':'),0,2);
            const auto r=tickLabelRect(x,label,fm);
            if(r.left()>lastRight) {
                p.setPen(review::secondary());p.drawText(r,Qt::AlignCenter,label);lastRight=r.right()+5;
            }
            p.setPen(QPen(tickColor,1));
            for(int j=0;j<8;++j){
                const double sample=(t+j*step/8.)*rate;
                if(sample>=totalFrames)break;
                const int tx=frameToX(qRound(sample));
                p.drawLine(tx,top-(j==0?12:j==4?8:5),tx,top);
            }
        }
        const QRect film(0,top,w,qMax(1,bottom-top));
        QPainterPath clip;clip.addRoundedRect(film,5,5);p.save();p.setClipPath(clip);
        p.fillRect(film,review::inset());
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        if(!thumbnails.isEmpty()){
            const int count=qBound(1,qRound(w/qMax(44.,film.height()*1.54)),int(thumbnails.size()));
            for(int i=0;i<count;++i) {
                const int start=qRound(double(i)*w/count);
                const int end=qRound(double(i+1)*w/count)-(i==count-1?0:2);
                const QRectF dest(start,top,qMax(1,end-start),film.height());
                const int which=count>1?qRound(double(i)*(thumbnails.size()-1)/(count-1)):0;
                const auto& image=thumbnails[which].image;
                if(image.isNull())continue;
                const double scale=qMax(dest.width()/image.width(),dest.height()/image.height());
                QRectF src(0,0,dest.width()/scale,dest.height()/scale);
                src.moveCenter(QPointF(image.width()*.5,image.height()*.5));
                p.drawImage(dest,image,src);
            }
            p.fillRect(film,QColor(6,9,12,26));
        }else{
            p.setPen(review::secondary());p.setFont(review::font(13));
            p.drawText(film,Qt::AlignCenter,p.fontMetrics().elidedText(thumbStatus,Qt::ElideMiddle,qMax(1,w-12)));
        }
        p.restore();
        for(const auto& pair:{std::pair<int,QColor>(inPoint,kInPoint),std::pair<int,QColor>(outPoint,kOutPoint)}){
            if(pair.first<0||pair.first>=totalFrames)continue;
            p.fillRect(QRect(frameToX(pair.first)-1,top-10,3,bottom-top+10),pair.second);
        }
        // Nearby/same-frame comments share a flag. Each click advances one
        // member, and card selection still addresses the full annotation ID.
        p.setFont(review::font(12,QFont::DemiBold,true));
        const int flagWidth=qMin(w,qMax(25,p.fontMetrics().horizontalAdvance(review::number(markers.size()))+10));
        for (int i=0;i<markers.size();++i) {
            const int frame=markers[i].frame;
            if (frame<0 || frame>=totalFrames) continue;
            const int left=qBound(0,frameToX(frame)-flagWidth/2,qMax(0,w-flagWidth));
            if (!flags.isEmpty() && left<=flags.back().box.right()+5) {
                auto& flag=flags.last();flag.last=i;
                flag.box.setWidth(qMin(flagWidth+8,w-flag.box.left()));
            } else flags.push_back({i,i,QRect(left,top-23,flagWidth,18)});
        }
        for(const auto& f:flags)paintFlag(p,f,-1);
    }

    void _paintDynamicLayer(QPainter& p) const
    {
        if (currentFrame<0 || (totalFrames<=1 && markers.isEmpty())) return;
        const int x=frameToX(currentFrame);
        const int y=filmTop();
        const auto c=review::accent();
        p.fillRect(QRect(qMax(0,x-1),y-1,2,height()-y-5),c);
        for(const auto& flag : flags) {
            if(markers[flag.first].frame>currentFrame)break;
            if(markers[flag.last].frame<currentFrame)continue;
            const int at=selectedIn(flag);
            if(at>=0) { paintFlag(p,flag,at); return; }
        }
        p.setPen(Qt::NoPen);p.setBrush(c);
        p.drawPolygon(QPolygon{{x-6,y-18},{x+6,y-18},{x+6,y-6},{x,y},{x-6,y-6}});
    }

    mutable QPixmap _staticLayerCache;
    mutable bool _staticLayerDirty = true;
    bool _pressedFlag = false;
    QElapsedTimer _seekThrottle;
    int _lastSeekFrame = -1;
};

struct TimelineWidget::Private {
    std::shared_ptr<IPlaybackService> playback;
    TimelineBar* bar = nullptr;
    QPointer<QToolButton> lblFrame;
    QLabel* lblInOut = nullptr;
    int curFrame = 0;
    int total = 1;
    QString mediaPath;
    QTimer thumbTimer;
    int thumbSerial = 0;
    int thumbTotal = 0;
    QFutureWatcher<QVector<TimelineThumb>>* thumbWatcher = nullptr;
    std::shared_ptr<JobContext> thumbJob;
    OcioManager::PreviewTransformSettings previewSettings;
    OcioManager::PreviewTransformSettings thumbRequestSettings;
    QString thumbMediaPath;
    double thumbFps = 0.0;
    bool displaySeconds = false;
};

TimelineWidget::TimelineWidget(std::shared_ptr<IPlaybackService> pb, QWidget* parent)
    : QWidget(parent)
    , _p(std::make_unique<Private>())
{
    _p->playback = std::move(pb);
    _p->thumbTimer.setSingleShot(true);
    _p->thumbTimer.setInterval(kThumbnailStartDelayMs);
    connect(&_p->thumbTimer, &QTimer::timeout, this, &TimelineWidget::_startThumbnailBuild);
    setFixedHeight(kTotalH);
    setAcceptDrops(true);
    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(
        "TimelineWidget{background:qlineargradient(x1:0,y1:0,x2:0,y2:1,stop:0 rgba(24,31,39,0.80),stop:0.55 rgba(15,20,27,0.76),stop:1 rgba(9,13,18,0.88));"
        "border-top:1px solid rgba(255,255,255,0.075);}");
    _buildUI();
    if (_p->playback) {
        if (auto* playbackSignals = _p->playback->signalProxy()) {
            connect(playbackSignals, &PlaybackServiceSignals::currentFrameChanged, this, &TimelineWidget::_onFrameChanged);
            connect(playbackSignals, &PlaybackServiceSignals::inOutPointsChanged, this,
                    [this](int i, int o) { setInOutPoints(i, o); });
        }
    }
}

TimelineWidget::~TimelineWidget()
{
    if (_p->thumbJob) {
        _p->thumbJob->cancel();
    }
}

void TimelineWidget::_buildUI()
{
    auto* vlay = new QVBoxLayout(this);
    vlay->setContentsMargins(25, 0, 25, 0);
    vlay->setSpacing(0);
    _p->bar = new TimelineBar(this);
    _p->bar->onMarker = [this](const review::Mark& mark) {
        Q_EMIT reviewRequested(mark.id,mark.frame);
    };
    _p->bar->onSeek = [this](int f) { if (_p->playback) _p->playback->seekToFrame(f); };
    _p->bar->totalFrames = 1;
    _p->bar->currentFrame = 0;
    _p->bar->thumbStatus = QString::fromUtf8("打开媒体后显示真实缩略图");
    vlay->addWidget(_p->bar,1);

    auto* lr = new QHBoxLayout();
    lr->setContentsMargins(0, 0, 0, 0);
    lr->setSpacing(10);
    _p->lblInOut = new QLabel(this);
    _p->lblInOut->setObjectName(QStringLiteral("TimelineInOutRange"));
    _p->lblInOut->setStyleSheet("QLabel{font-size:10px;font-weight:600;}");
    _p->lblInOut->setToolTip(QStringLiteral("A 为入点，B 为出点；A 早于 B 时循环播放该区间。"));
    _p->lblInOut->hide();
    lr->addWidget(_p->lblInOut);
    lr->addStretch();
    _p->lblFrame = new QToolButton(this);
    _p->lblFrame->setObjectName(QStringLiteral("TimelineProgressDisplay"));
    _p->lblFrame->setText(QStringLiteral("0 / 0"));
    _p->lblFrame->setFocusPolicy(Qt::NoFocus);
    _p->lblFrame->setCursor(Qt::PointingHandCursor);
    _p->lblFrame->setToolButtonStyle(Qt::ToolButtonTextOnly);
    _p->lblFrame->setMinimumWidth(84);
    _p->lblFrame->setStyleSheet(review::flatButtons(15));
    _p->lblFrame->setFixedHeight(29);
    lr->addWidget(_p->lblFrame);
    vlay->addLayout(lr);
    connect(_p->lblFrame, &QToolButton::clicked, this, [this] {
        setDisplaySeconds(!_p->displaySeconds);
    });
    _refreshProgressDisplay();
}

QToolButton* TimelineWidget::detachProgressButton()
{
    if (_p->lblFrame) layout()->removeWidget(_p->lblFrame);
    return _p->lblFrame;
}

void TimelineWidget::setReviewMarkers(const QVector<review::Mark>& marks)
{
    auto* bar=_p->bar;
    if (bar->markers == marks) return;
    bar->markers=marks;
    bar->invalidateStaticLayer();
    bar->update();
}

void TimelineWidget::setActiveReview(const QString& id)
{
    if (_p->bar->activeId == id) return;
    _p->bar->activeId=id;
    _p->bar->update();
}

int TimelineWidget::reviewPosition(const QString& id) const
{
    for (const auto& m : std::as_const(_p->bar->markers))
        if (m.id==id && m.frame>=0 && m.frame<_p->bar->totalFrames)
            return _p->bar->x()+_p->bar->frameToX(m.frame);
    return -1;
}

void TimelineWidget::stepReview(int direction)
{
    const auto* bar = _p->bar;
    const auto& marks = bar->markers;
    const int count = int(marks.size());
    if (!_p->playback || _p->mediaPath.isEmpty() || !count || !direction) return;
    const auto first = std::lower_bound(marks.cbegin(), marks.cend(), bar->currentFrame,
        [](const review::Mark& m, int frame) { return m.frame < frame; });
    const int step = direction > 0 ? 1 : -1;
    int next = int(first - marks.cbegin());
    if (first != marks.cend() && first->frame == bar->currentFrame) {
        // With no explicit selection the first marker is already highlighted.
        // Start there so "next" does not skip other notes on the same frame.
        for (auto it = first; it != marks.cend() && it->frame == bar->currentFrame; ++it) {
            if (it->id == bar->activeId) {
                next = int(it - marks.cbegin());
                break;
            }
        }
        next += step;
    } else if (step < 0) {
        --next;
    }
    for (int n = 0; n < count; ++n, next += step) {
        if (next >= count) next = 0;
        if (next < 0) next = count - 1;
        const auto& mark = marks.at(next);
        if (mark.frame < 0 || mark.frame >= bar->totalFrames) continue;
        const auto id = mark.id;
        Q_EMIT reviewRequested(id, mark.frame);
        return;
    }
}

void TimelineWidget::_onFrameChanged(int frame, int total)
{
    if (_p->mediaPath.isEmpty()) {
        _p->curFrame = 0;
        _p->total = 1;
        if (_p->bar) {
            _p->bar->updateFrameVisual(0, 1, 24.0);
        }
        _refreshProgressDisplay();
        return;
    }

    _p->curFrame = frame;
    _p->total = std::max(1, total);
    if (_p->bar) {
        _p->bar->updateFrameVisual(frame, _p->total, _p->playback ? _p->playback->fps() : 24.0);
    }
    // Keep one deadline while playback advances. Restarting it on each
    // frame would postpone the first thumbnail build indefinitely.
    if (_p->thumbTotal != _p->total && !_p->thumbTimer.isActive()) {
        _p->thumbTimer.start();
    }
    _refreshProgressDisplay();
}

void TimelineWidget::setDisplaySeconds(bool enabled)
{
    if (_p->displaySeconds == enabled) return;
    _p->displaySeconds = enabled;
    _p->bar->displaySeconds = enabled;
    _p->bar->invalidateStaticLayer();
    _p->bar->update();
    _refreshProgressDisplay();
    Q_EMIT displaySecondsChanged(enabled);
}

bool TimelineWidget::displaySeconds() const
{
    return _p->displaySeconds;
}

void TimelineWidget::_refreshProgressDisplay()
{
    if (!_p->lblFrame) return;
    QString text = QStringLiteral("0 / 0");
    if (!_p->mediaPath.isEmpty()) {
        const int total = std::max(1, _p->total);
        const int frame = std::clamp(_p->curFrame, 0, total - 1);
        const double fps = _p->playback ? _p->playback->fps() : 24.0;
        text = _p->displaySeconds
            ? QStringLiteral("%1 / %2 秒").arg(formatFrameSeconds(frame, fps), formatFrameSeconds(total, fps))
            : QStringLiteral("%1 / %2 帧").arg(frame + 1).arg(total);
    }
    if (_p->lblFrame->text() != text) _p->lblFrame->setText(text);
    _p->lblFrame->setProperty("cgplay.originalText", text);
    _p->lblFrame->setToolTip(_p->displaySeconds
        ? QStringLiteral("当前按秒显示，单击切换为帧数")
        : QStringLiteral("当前按帧显示，单击切换为秒数"));
    _p->lblFrame->setAccessibleName(QStringLiteral("时间轴进度 %1").arg(text));
}

void TimelineWidget::setMediaPath(const QString& path)
{
    _p->thumbTimer.stop();
    ++_p->thumbSerial;
    if (_p->thumbWatcher) {
        if (_p->thumbJob) {
            _p->thumbJob->cancel();
            _p->thumbJob.reset();
        }
        _p->thumbWatcher->disconnect(this);
        _p->thumbWatcher->deleteLater();
        _p->thumbWatcher = nullptr;
    }

    _p->mediaPath = path;
    setReviewMarkers({});
    setActiveReview({});
    _p->thumbMediaPath = path;
    // The timeline displays relative playback frames. Only the thumbnail
    // worker needs the source directory's numbered file list.
    _p->thumbTotal = 0;
    _p->thumbFps = 0.0;
    _p->thumbRequestSettings = {};
    if (_p->bar) {
        _p->bar->clearTransientLabels();
        _p->bar->thumbnails.clear();
        _p->bar->currentFrame = 0;
        _p->bar->totalFrames = 1;
        _p->bar->thumbnailsLoading = !path.isEmpty();
        _p->bar->thumbStatus = path.isEmpty() ? QStringLiteral("打开媒体后显示真实缩略图") : QStringLiteral("正在生成时间轴缩略图...");
        _p->bar->invalidateStaticLayer();
        _p->bar->update();
    }
    _p->curFrame = 0;
    _p->total = 1;
    _refreshProgressDisplay();
    if (!path.isEmpty()) {
        if (_p->playback && _p->playback->isValid() && _p->playback->currentPath()==path)
            _onFrameChanged(_p->playback->currentFrame(),_p->playback->totalFrames());
        _p->thumbTimer.start();
    }
}

void TimelineWidget::setPreviewTransformSettings(const OcioManager::PreviewTransformSettings& settings)
{
    if (_p->previewSettings.enabled == settings.enabled &&
        _p->previewSettings.configPath == settings.configPath &&
        _p->previewSettings.input == settings.input &&
        _p->previewSettings.display == settings.display &&
        _p->previewSettings.view == settings.view) {
        return;
    }
    _p->previewSettings = settings;
    if (!_p->mediaPath.isEmpty() && !_p->thumbTimer.isActive()) {
        _p->thumbTimer.start();
    }
}

bool TimelineWidget::_thumbnailRequestMatchesCurrent(
    const QString& path,
    int total,
    double fps,
    const OcioManager::PreviewTransformSettings& settings) const
{
    return _p->thumbMediaPath == path &&
           _p->thumbTotal == std::max(1, total) &&
           std::abs(_p->thumbFps - (fps > 0.0 ? fps : 24.0)) < 0.001 &&
           _p->thumbRequestSettings.enabled == settings.enabled &&
           _p->thumbRequestSettings.configPath == settings.configPath &&
           _p->thumbRequestSettings.input == settings.input &&
           _p->thumbRequestSettings.display == settings.display &&
           _p->thumbRequestSettings.view == settings.view;
}

void TimelineWidget::_startThumbnailBuild()
{
    if (_p->mediaPath.isEmpty()) return;
    const int total = std::max(1, _p->total);
    const double fps = _p->playback ? _p->playback->fps() : 24.0;
    if (_thumbnailRequestMatchesCurrent(_p->mediaPath, total, fps, _p->previewSettings)) {
        return;
    }
    const int serial = ++_p->thumbSerial;
    _p->thumbTotal = total;
    _p->thumbMediaPath = _p->mediaPath;
    _p->thumbFps = fps > 0.0 ? fps : 24.0;
    _p->thumbRequestSettings = _p->previewSettings;
    if (_p->thumbWatcher) {
        if (_p->thumbJob) {
            _p->thumbJob->cancel();
            _p->thumbJob.reset();
        }
        _p->thumbWatcher->disconnect(this);
        _p->thumbWatcher->deleteLater();
        _p->thumbWatcher = nullptr;
    }
    if (_p->bar) {
        _p->bar->clearTransientLabels();
        _p->bar->thumbnails.clear();
        _p->bar->thumbnailsLoading = true;
        _p->bar->invalidateStaticLayer();
        _p->bar->thumbStatus = QStringLiteral("正在生成时间轴缩略图...");
        _p->bar->update();
    }
    auto* watcher = new QFutureWatcher<QVector<TimelineThumb>>(this);
    auto job = std::make_shared<JobContext>(3 * 60 * 1000);
    _p->thumbWatcher = watcher;
    _p->thumbJob = job;
    connect(watcher, &QFutureWatcher<QVector<TimelineThumb>>::finished, this, [this, watcher, job, serial] {
        const auto thumbs = watcher->result();
        if (serial == _p->thumbSerial && _p->bar) {
            _p->bar->thumbnails = thumbs;
            _p->bar->thumbnailsLoading = false;
            _p->bar->thumbStatus = thumbs.isEmpty()
                ? (ReviewExport::isStillImage(_p->mediaPath)
                    ? QStringLiteral("此图片/序列暂不可生成时间轴缩略图")
                    : QStringLiteral("无法生成时间轴缩略图：未找到 ffmpeg 或媒体不可提取"))
                : QString();
            _p->bar->invalidateStaticLayer();
            _p->bar->update();
        }
        watcher->deleteLater();
        if (_p->thumbWatcher == watcher) _p->thumbWatcher = nullptr;
        if (_p->thumbJob == job) _p->thumbJob.reset();
    });
    const QString mediaPath = _p->mediaPath;
    const auto previewSettings = _p->previewSettings;
    watcher->setFuture(QtConcurrent::run([mediaPath, total, fps, previewSettings, job] {
        return buildTimelineThumbs(mediaPath, total, fps, 22, previewSettings, job.get());
    }));
}

void TimelineWidget::setInOutPoints(int i, int o)
{
    if (_p->bar) {
        _p->bar->setInOutPointsState(i, o);
    }
    // A short range on a long clip can occupy less than one pixel and be
    // covered by the playhead. Keep explicit values outside the scaled track.
    if (_p->lblInOut) {
        const double fps = _p->playback ? _p->playback->fps() : 24.0;
        _p->lblInOut->setText(QStringLiteral("<span style='color:%1'>A %2</span>　<span style='color:%3'>B %4</span>%5")
            .arg(kInPoint.name(), i >= 0 ? formatFrameTimecode(i, fps) : QStringLiteral("--"),
                 kOutPoint.name(), o >= 0 ? formatFrameTimecode(o, fps) : QStringLiteral("--"),
                 i >= 0 && o >= 0 && i >= o ? QStringLiteral(" （A 须早于 B）") : QString()));
        _p->lblInOut->setVisible(i >= 0 || o >= 0);
    }
}

void TimelineWidget::resizeEvent(QResizeEvent* e) { QWidget::resizeEvent(e); }
void TimelineWidget::dragEnterEvent(QDragEnterEvent* e) { if (e->mimeData()->hasUrls()) e->acceptProposedAction(); }
void TimelineWidget::dropEvent(QDropEvent* e)
{
    const auto u = e->mimeData()->urls();
    if (!u.isEmpty()) Q_EMIT droppedFile(u.first().toLocalFile());
}

} // namespace cgplay
