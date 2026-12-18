// CGPlay playlist. The delegate draws only visible rows and never owns media.
#include "../../common/theme/ReviewStyle.h"
#include <QTimer>
#include <QMouseEvent>
#include <QScrollBar>
#include "PlaylistPanel.h"
#include "PlaylistModel.h"
#include "playback/api/IPlaybackService.h"
#include "annotation/ReviewExport.h"
#include "media/MediaProbe.h"
#include "otio/OtioImporter.h"
#include "otio/OtioExporter.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QListView>
#include <QLineEdit>
#include <QToolButton>
#include <QLabel>
#include <QSortFilterProxyModel>
#include <QFileDialog>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QKeyEvent>
#include <QMenu>
#include <QStyledItemDelegate>
#include <QPainter>
#include <QPainterPath>
#include <QMessageBox>
#include <QMainWindow>
#include <QStatusBar>
#include <QComboBox>
#include <QApplication>
#include <QPalette>
#include <QPaintEvent>
#include <QPixmap>
#include <QResizeEvent>
#include <algorithm>
#include <cmath>

namespace cgplay {

// ─── Colors ────────────────────────────────────────────────────────────────────
using review::Glyph;
static const QColor kSec      = QColor(0x9A,0xA4,0xB2);
static const QColor kApproved = QColor(0x2E,0xCC,0x71);
static const QColor kReview   = QColor(0xF1,0xC4,0x0F);
static const QColor kNeedsFix = QColor(0xE7,0x4C,0x3C);
static const QColor kWIP      = QColor(0x34,0x98,0xDB);

static QString statusName(const QColor& color)
{
    if (color == kApproved) return QStringLiteral("已通过");
    if (color == kWIP) return QStringLiteral("修改中");
    if (color == kNeedsFix) return QStringLiteral("需修改");
    if (color == kReview) return QStringLiteral("待审阅");
    return QStringLiteral("未标记");
}

static QColor statusInk(const QColor& color)
{
    if (color == kApproved) return QColor("#7dc6b6");
    if (color == kWIP) return QColor("#94b3e3");
    if (color == kNeedsFix) return QColor("#ec8378");
    if (color == kReview) return review::accent();
    return review::secondary();
}

static QString shotDuration(const QModelIndex& idx)
{
    const int count = idx.data(PlaylistModel::FrameCountRole).toInt();
    const double fps = idx.data(PlaylistModel::FpsRole).toDouble();
    if (count <= 1 || !std::isfinite(fps) || fps < .5) return {};
    const int rate = qMax(1,qRound(fps));
    const int seconds = count / rate;
    const auto two = [](int n) { return QString::number(n).rightJustified(2,QLatin1Char('0')); };
    if (seconds >= 3600) return two(seconds/3600) + ":" + two(seconds/60%60) + ":" + two(seconds%60);
    if (seconds >= 60) return two(seconds/60) + ":" + two(seconds%60) + ":" + two(count%rate);
    return two(seconds) + ":" + two(count%rate);
}

// A vertical scrollbar changes the viewport width, but it must never change
// the row height that decides whether that very scrollbar is needed. Use the
// outer list width and reserve the seven-pixel scrollbar at each breakpoint.
static int shotRowHeight(int listWidth)
{
    if (listWidth < 175) return 162;
    if (listWidth < 212) return 65;
    if (listWidth < 257) return 74;
    return 103;
}

class ShotCardDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& idx) const override
    {
        p->save();
        p->setClipRect(opt.rect);
        p->translate(opt.rect.topLeft());
        p->setRenderHint(QPainter::Antialiasing);
        const int w = opt.rect.width(), h = opt.rect.height();
        // Use a stacked card only when the panel is explicitly narrowed.
        // Laptop-width workspaces still have room for a two-line landscape row.
        const bool compact = h == 162;
        const bool small = h != 103;
        const bool playing = idx.data(Qt::BackgroundRole).isValid();
        const bool picked = opt.state & QStyle::State_Selected;
        const bool hover = opt.state & QStyle::State_MouseOver;
        const int margin = w < 270 ? 10 : 18;
        const int tw = compact ? qBound(1,w-2*margin,154) : qBound(62,qRound(w*(small?.38:.41)),145);
        const int th = qMin(84,qRound(tw*9./16));
        const QRect thumb(compact ? (w-tw)/2 : margin, compact ? 10 : (h-th)/2,tw,th);
        const bool highlight = playing || picked;
        if (highlight || hover)
            p->fillRect(0,0,w,h,highlight ? review::active() : review::hover());
        if (playing) p->fillRect(0,0,3,h,review::accent());
        QPainterPath shape;
        shape.addRoundedRect(QRectF(thumb),5,5);
        p->save();
        p->setClipPath(shape,Qt::IntersectClip);
        p->fillRect(thumb,review::inset());
        const auto icon=idx.data(Qt::DecorationRole).value<QIcon>();
        const QString duration = shotDuration(idx);
        if (!icon.isNull()) {
            const QPixmap px = icon.pixmap(thumb.size(),p->device()->devicePixelRatioF());
            if (!px.isNull()) {
                auto size = QSizeF(px.size());
                size.scale(thumb.size(),Qt::KeepAspectRatio);
                QRectF dest(QPointF(),size);
                dest.moveCenter(QRectF(thumb).center());
                p->setRenderHint(QPainter::SmoothPixmapTransform);
                p->drawPixmap(dest,px,QRectF(px.rect()));
            }
        } else {
            // Reserve the time badge even before the thumbnail arrives.
            // Otherwise it covers the format at narrow splitter widths.
            const QRect area = thumb.adjusted(3, 1, -3, duration.isEmpty() ? -1 : -22);
            p->setFont(review::font(area.height() < 22 ? 11 : 13, QFont::DemiBold));
            p->setPen(review::secondary());
            if (area.height() >= p->fontMetrics().height()) {
                const auto label = idx.data(PlaylistModel::FormatRole).toString();
                p->drawText(area, Qt::AlignCenter, p->fontMetrics().elidedText(label, Qt::ElideRight, area.width()));
            }
        }
        if (!duration.isEmpty()) {
            auto font = review::font(small ? 11 : 12, QFont::Bold, true);
            const int available = qMax(1, tw - 8);
            while (font.pixelSize() > 9 && QFontMetrics(font).horizontalAdvance(duration) + 8 > available)
                font.setPixelSize(font.pixelSize() - 1);
            p->setFont(font);
            const int dw = qMin(available, p->fontMetrics().horizontalAdvance(duration)+8);
            const QRect badge(thumb.right()-dw-3,thumb.bottom()-20,dw,17);
            p->setPen(Qt::NoPen);p->setBrush(QColor(6,9,12,209));
            p->drawRoundedRect(badge,3,3);
            p->setPen(Qt::white);p->drawText(badge,Qt::AlignCenter,duration);
        }
        p->restore();
        p->setBrush(Qt::NoBrush);
        p->setPen(QPen(highlight ? review::accent() : review::border(),highlight?1.8:1.));
        p->drawPath(shape);
        const int x = compact ? margin : thumb.right()+(w<280?11:16);
        const int y = compact ? thumb.bottom()+7 : h/2-(small?24:28);
        const int room = qMax(1,w-x-((playing || hover) && w>=290 ? 39 : 7));
        p->setFont(review::font(w<205?13:w<290?14:16,QFont::DemiBold));
        p->setPen(playing ? review::accent().lighter(108) : review::text());
        const QString name=idx.data(PlaylistModel::NameRole).toString();
        p->drawText(QRect(x,y,room,24),Qt::AlignLeft|Qt::AlignVCenter,
                    p->fontMetrics().elidedText(name,Qt::ElideMiddle,room));
        const QColor color = idx.data(PlaylistModel::StatusColorRole).value<QColor>();
        review::draw(*p,color==kApproved?Glyph::Check:color==kWIP?Glyph::Clock:Glyph::Ring,
                     QRectF(x,y+(small?30:35),15,15),statusInk(color));
        p->setFont(review::font(small?13:14));
        p->setPen(playing ? review::text() : review::secondary());
        p->drawText(QRect(x+22,y+(small?25:30),qMax(1,room-22),24),Qt::AlignVCenter|Qt::AlignLeft,
                    p->fontMetrics().elidedText(statusName(color),Qt::ElideRight,qMax(1,room-22)));
        if ((playing || hover) && w>=290)
            review::draw(*p,Glyph::More,QRectF(w-35,h/2-9,18,18),review::secondary());
        p->restore();
    }
    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override
    {
        const auto* list=qobject_cast<const QListView*>(parent());
        return QSize(1, shotRowHeight(list ? list->width() : 320));
    }
};

class PlaylistListView final : public QListView
{
public:
    using QListView::QListView;

    void revealShot(const QModelIndex& index)
    {
        _pendingShot = index;
        if (isVisible()) revealPendingShot();
    }

protected:
    void showEvent(QShowEvent* event) override
    {
        QListView::showEvent(event);
        if (_pendingShot.isValid())
            QTimer::singleShot(0, this, &PlaylistListView::revealPendingShot);
    }

    void resizeEvent(QResizeEvent* event) override
    {
        QListView::resizeEvent(event);
        const int height = shotRowHeight(width());
        if (height == _rowHeight) return;
        _rowHeight = height;
        // QListView caches uniform sizes. Coalesce changes after Qt has
        // finished sizing its viewport instead of entering layout recursively.
        scheduleDelayedItemsLayout();
    }
    int _rowHeight = -1;
    void keyPressEvent(QKeyEvent* event) override
    {
        QListView::keyPressEvent(event);
        // QListView emits activated on Return but may still propagate the
        // key to the panel, whose own keyboard navigation would open it again.
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)
            event->accept();
    }

private:
    void revealPendingShot()
    {
        if (!isVisible() || !_pendingShot.isValid()) return;
        const QModelIndex index = _pendingShot;
        _pendingShot = QPersistentModelIndex();
        scrollTo(index, EnsureVisible);
    }
    QPersistentModelIndex _pendingShot;
};

class ShotSearch final : public QLineEdit
{
public:
    using QLineEdit::QLineEdit;
protected:
    void paintEvent(QPaintEvent* e) override
    {
        QLineEdit::paintEvent(e);
        if (hasFocus() || !text().isEmpty() || width()<170) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRect key(width()-32, (height()-20)/2, 19, 20);
        p.setPen(review::border());
        p.drawRoundedRect(key,3,3);
        p.setPen(review::secondary());
        p.setFont(review::font(13,QFont::DemiBold,true));
        p.drawText(key,Qt::AlignCenter,QStringLiteral("/"));
    }
};

class PlaylistHeader final : public QWidget
{
public:
    using QWidget::QWidget;
    QBoxLayout* titleRow = nullptr;
    QBoxLayout* filters = nullptr;
    QBoxLayout* searchRow = nullptr;
    QToolButton* sort = nullptr;
    QLabel* count = nullptr;
    QLabel* title = nullptr;
protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QWidget::resizeEvent(event);
        const int w=width();
        const int margin=w<250?8:17;
        titleRow->setContentsMargins(margin,0,margin,0);
        filters->setContentsMargins(margin,0,margin,0);
        searchRow->setContentsMargins(margin,0,margin,0);
        count->setVisible(w>=205);
        title->setText(w<167?QStringLiteral("列表"):QStringLiteral("播放列表"));
        sort->setToolButtonStyle(w<250 ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextBesideIcon);
        sort->setFixedWidth(w<250?30:110);
    }
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(0,51,width(),1,review::border());
    }
};

class PlaylistSummary final : public QWidget
{
public:
    explicit PlaylistSummary(PlaylistModel* source,QWidget* parent)
        : QWidget(parent), model(source)
    {
        setFixedHeight(42);
        setObjectName(QStringLiteral("PlaylistSummary"));
        timer.setSingleShot(true);
        connect(&timer,&QTimer::timeout,this,[this] {
            pending=0;
            const int count=model->shotCount();
            stripes.clear();
            for(int i=0;i<count;++i) {
                const auto c=model->statusColorAt(i);
                if(c==kReview) ++pending;
                if(i<6) stripes.append(statusInk(c));
            }
            update();
        });
        connect(model,&QAbstractItemModel::dataChanged,this,
                [this](const QModelIndex&, const QModelIndex&,const QList<int>& roles) {
            if(roles.isEmpty() || roles.contains(PlaylistModel::StatusColorRole)) schedule();
        });
        connect(model,&QAbstractItemModel::layoutChanged,this,[this]{schedule();});
        connect(model,&QAbstractItemModel::rowsMoved,this,[this]{schedule();});
    }
    void schedule() { if(!timer.isActive()) timer.start(0); }
protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(0,0,width(),1,review::border());
        p.setFont(review::font(width()<242?12:14));
        p.setPen(review::secondary());
        const int margin=width()<242?8:18;
        const QString total=QStringLiteral("%1 个镜头").arg(model->shotCount());
        const auto text=total+QStringLiteral("   ·   %1 个待审阅").arg(pending);
        const int room=width()-margin*2;
        const int needed=p.fontMetrics().horizontalAdvance(text);
        p.drawText(rect().adjusted(margin,0,-margin,0),Qt::AlignVCenter|Qt::AlignLeft,
                   room>=needed?text:total);
        if (room>needed+int(stripes.size())*15+10)
            for (int i=0; i<stripes.size();++i)
                p.fillRect(width()-margin-int(stripes.size()-i)*15,height()/2-2,12,4,stripes[i]);
    }
private:
    PlaylistModel* model;
    QTimer timer;
    QVector<QColor> stripes;
    int pending=0;
};

class PlaylistFilterProxyModel : public QSortFilterProxyModel
{
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

    void setStatusFilter(const QColor& color)
    {
        _statusColor = color;
        invalidateFilter();
    }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const override
    {
        // setFilterFixedString already escaped the user's literal text.
        if (!QSortFilterProxyModel::filterAcceptsRow(sourceRow, sourceParent)) return false;
        if (_statusColor.isValid()) {
            const QModelIndex idx = sourceModel()->index(sourceRow, 0, sourceParent);
            return idx.data(PlaylistModel::StatusColorRole).value<QColor>() == _statusColor;
        }
        return true;
    }

private:
    QColor _statusColor;
};

// ─── Private ────────────────────────────────────────────────────────────────────
struct PlaylistPanel::Private
{
    std::shared_ptr<IPlaybackService> playback;
    PlaylistModel*          model       = nullptr;
    PlaylistFilterProxyModel* proxyModel = nullptr;
    PlaylistListView*      listView    = nullptr;
    QLineEdit*              searchEdit  = nullptr;
    QComboBox*              filterCombo = nullptr;
    int shotA = -1, shotB = -1;
};

// ─── Constructor ────────────────────────────────────────────────────────────────
PlaylistPanel::PlaylistPanel(std::shared_ptr<IPlaybackService> playback, QWidget* parent)
    : QWidget(parent), _p(std::make_unique<Private>())
{
    _p->playback = std::move(playback);
    setAcceptDrops(true);
    setMinimumWidth(0);
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_StyledBackground, false);

    auto* vlay = new QVBoxLayout(this);
    vlay->setContentsMargins(0,0,0,0);
    vlay->setSpacing(0);

    auto* header = new PlaylistHeader(this);
    auto* hl = new QVBoxLayout(header);
    hl->setContentsMargins(0,0,0,10);
    hl->setSpacing(0);
    auto* titleRow = header->titleRow = new QHBoxLayout;
    titleRow->setSpacing(6);
    auto* title = header->title = new QLabel(QStringLiteral("播放列表"),header);
    title->setObjectName(QStringLiteral("PlaylistTitle"));
    title->setFixedHeight(52);
    titleRow->addWidget(title);
    auto* count = header->count = new QLabel(QStringLiteral("0"),header);
    count->setObjectName(QStringLiteral("PlaylistCount"));
    count->setAlignment(Qt::AlignCenter);
    count->setMinimumWidth(24);
    count->setFixedHeight(22);
    titleRow->addWidget(count);
    titleRow->addStretch();
    auto tool = [header](const char* name, Glyph glyph, const QString& tip) {
        auto* b = new QToolButton(header);
        b->setObjectName(QString::fromLatin1(name));
        b->setProperty("review.glyph",int(glyph));
        b->setAccessibleName(tip);
        b->setToolTip(tip);
        b->setIconSize(QSize(21,21));
        b->setFixedSize(32,34);
        b->setCursor(Qt::PointingHandCursor);
        return b;
    };
    auto* folder = tool("PlaylistActions",Glyph::Folder,QStringLiteral("文件与镜头操作"));
    auto* btnAdd = tool("PlaylistAdd",Glyph::Add,QStringLiteral("添加文件"));
    auto* actions = new QMenu(folder);
    actions->addAction(QStringLiteral("添加文件"),this,&PlaylistPanel::_onAddFiles);
    actions->addAction(QStringLiteral("导入 OTIO"),this,&PlaylistPanel::_onImportOtio);
    actions->addAction(QStringLiteral("导出 OTIO"),this,&PlaylistPanel::_onExportOtio);
    actions->addSeparator();
    actions->addAction(QStringLiteral("设为对比 A"),this,&PlaylistPanel::_onSetShotA);
    actions->addAction(QStringLiteral("设为对比 B"),this,&PlaylistPanel::_onSetShotB);
    actions->addAction(QStringLiteral("切换状态"),this,&PlaylistPanel::_onCycleStatus);
    actions->addSeparator();
    actions->addAction(QStringLiteral("移除选中镜头"),this,&PlaylistPanel::_onRemove);
    actions->addAction(QStringLiteral("清空列表"),this,&PlaylistPanel::_onClear);
    folder->setMenu(actions);
    folder->setPopupMode(QToolButton::InstantPopup);
    titleRow->addWidget(folder);
    titleRow->addWidget(btnAdd);
    hl->addLayout(titleRow);
    hl->addSpacing(17);
    auto* searchRow = header->searchRow = new QHBoxLayout;
    _p->searchEdit = new ShotSearch(header);
    _p->searchEdit->setToolTip(QStringLiteral("搜索镜头  /"));
    _p->searchEdit->setPlaceholderText(QStringLiteral("搜索镜头"));
    _p->searchEdit->setAccessibleName(QStringLiteral("搜索镜头"));
    _p->searchEdit->setFixedHeight(42);
    _p->searchEdit->setMinimumWidth(0);
    _p->searchEdit->setObjectName(QStringLiteral("PlaylistSearch"));
    _p->searchEdit->setClearButtonEnabled(true);
    _p->searchEdit->addAction(review::icon(Glyph::Search),QLineEdit::LeadingPosition);
    searchRow->addWidget(_p->searchEdit);
    hl->addLayout(searchRow);
    hl->addSpacing(8);
    auto* filters = header->filters = new QHBoxLayout;
    filters->setSpacing(2);
    _p->filterCombo = new review::ComboBox(header);
    _p->filterCombo->addItems({QStringLiteral("全部状态"),QStringLiteral("已通过"),QStringLiteral("待审阅"),
                               QStringLiteral("需修改"),QStringLiteral("修改中")});
    _p->filterCombo->setFixedHeight(40);
    _p->filterCombo->setMinimumWidth(80);
    _p->filterCombo->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    _p->filterCombo->setObjectName(QStringLiteral("PlaylistFilter"));
    _p->filterCombo->setAccessibleName(QStringLiteral("按镜头状态筛选"));
    filters->addWidget(_p->filterCombo,1);
    auto* sort = header->sort = tool("PlaylistSort",Glyph::Sort,QStringLiteral("按镜头排序"));
    sort->setText(QStringLiteral("按镜头排序"));
    auto* sorting = new QMenu(sort);
    sorting->addAction(QStringLiteral("名称升序"),this,&PlaylistPanel::_onSortAsc);
    sorting->addAction(QStringLiteral("名称降序"),this,&PlaylistPanel::_onSortDesc);
    sort->setMenu(sorting);
    sort->setPopupMode(QToolButton::InstantPopup);
    filters->addWidget(sort);
    hl->addLayout(filters);
    vlay->addWidget(header);

    // ── List view ───────────────────────────────────────────────────────────
    _p->model = new PlaylistModel(this);
    _p->proxyModel = new PlaylistFilterProxyModel(this);
    _p->proxyModel->setSourceModel(_p->model);
    _p->proxyModel->setFilterRole(PlaylistModel::NameRole);
    _p->proxyModel->setFilterCaseSensitivity(Qt::CaseInsensitive);

    _p->listView = new PlaylistListView(this);
    _p->listView->setModel(_p->proxyModel);
    auto* delegate = new ShotCardDelegate(_p->listView);
    delegate->setParent(_p->listView);
    _p->listView->setItemDelegate(delegate);
    _p->listView->setUniformItemSizes(true);
    _p->listView->setResizeMode(QListView::Adjust);
    _p->listView->setDragDropMode(QAbstractItemView::DragDrop);
    _p->listView->setDefaultDropAction(Qt::CopyAction);
    _p->listView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    _p->listView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    _p->listView->setSpacing(0);
    _p->listView->setMouseTracking(true);
    _p->listView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    _p->listView->setObjectName(QStringLiteral("PlaylistShots"));
    _p->listView->viewport()->setAutoFillBackground(false);
    _p->listView->setContextMenuPolicy(Qt::CustomContextMenu);
    vlay->addWidget(_p->listView, 1);
    auto* summary=new PlaylistSummary(_p->model,this);
    vlay->addWidget(summary);
    auto counts = [this,count,summary] {
        count->setText(QString::number(_p->model->shotCount()));
        summary->schedule();
    };
    connect(_p->model,&QAbstractItemModel::modelReset,this,counts);
    connect(_p->model,&QAbstractItemModel::rowsInserted,this,counts);
    connect(_p->model,&QAbstractItemModel::rowsRemoved,this,counts);
    const auto revealPlayingShot = [this] {
        const auto source = _p->model->index(_p->model->currentIndex());
        _p->listView->revealShot(_p->proxyModel->mapFromSource(source));
    };
    connect(_p->model, &PlaylistModel::currentChanged, this, revealPlayingShot);
    // fromJson restores the playing row as part of the reset, without emitting
    // currentChanged. Wait for the proxy and viewport to settle, then read the
    // latest row without disturbing the user's independent editing selection.
    connect(_p->model, &QAbstractItemModel::modelReset, this, revealPlayingShot, Qt::QueuedConnection);
    applyReviewStyle();

    // ── Connections ─────────────────────────────────────────────────────────
    connect(btnAdd, &QToolButton::clicked, this, &PlaylistPanel::_onAddFiles);
    connect(_p->searchEdit, &QLineEdit::textChanged, this, &PlaylistPanel::_onSearch);
    connect(_p->filterCombo, &QComboBox::currentTextChanged, this, [this](const QString& sel){
        QColor color;
        if (sel == QString::fromUtf8("已通过")) color = kApproved;
        else if (sel == QString::fromUtf8("待审阅")) color = kReview;
        else if (sel == QString::fromUtf8("需修改")) color = kNeedsFix;
        else if (sel == QStringLiteral("修改中")) color = kWIP;
        _p->proxyModel->setStatusFilter(color);
    });
    connect(_p->listView, &QListView::activated, this, &PlaylistPanel::_onItemActivated);
    connect(_p->listView,&QListView::clicked,this,[this](const QModelIndex& index) {
        const auto row = _p->listView->visualRect(index);
        const auto pos = _p->listView->viewport()->mapFromGlobal(QCursor::pos());
        if (row.width() >= 290 && QRect(row.right()-40,row.center().y()-16,36,32).contains(pos))
            Q_EMIT _p->listView->customContextMenuRequested(pos);
    });
    connect(_p->listView, &QListView::customContextMenuRequested, this, [this](const QPoint& pos){
        QMenu m(this);
        m.setObjectName(QStringLiteral("PlaylistContextMenu"));
        m.addAction(QString::fromUtf8("设为 Shot A"), this, &PlaylistPanel::_onSetShotA);
        m.addAction(QString::fromUtf8("设为 Shot B"), this, &PlaylistPanel::_onSetShotB);
        m.addSeparator();
        m.addAction(QString::fromUtf8("切换状态"), this, &PlaylistPanel::_onCycleStatus);
        m.addSeparator();
        m.addAction(QString::fromUtf8("移除"), this, &PlaylistPanel::_onRemove);
        m.addAction(QString::fromUtf8("清空"), this, &PlaylistPanel::_onClear);
        m.exec(_p->listView->viewport()->mapToGlobal(pos));
    });
}

PlaylistPanel::~PlaylistPanel() = default;
PlaylistModel* PlaylistPanel::model() const { return _p->model; }

void PlaylistPanel::applyReviewStyle()
{
    const auto ink=review::text().name();
    const auto sub=review::secondary().name();
    const auto bg=review::panel().name();
    setStyleSheet(QStringLiteral(
        "QLabel#PlaylistTitle{font:700 16px 'Microsoft YaHei UI';background:transparent;color:%1;border:none;}"
        "QLabel#PlaylistCount{font:600 13px 'Segoe UI';background:%4;border-radius:5px;padding:0 4px;color:%2;}"
        "QLineEdit#PlaylistSearch{background:%3;color:%1;border:1px solid %5;border-radius:7px;padding:0 7px;font-size:15px;}"
        "QLineEdit#PlaylistSearch:focus{border-color:%6;}"
        "QComboBox#PlaylistFilter{color:%2;background:transparent;border:none;padding:0 2px;font-size:14px;}"
        "QComboBox#PlaylistFilter::drop-down{width:16px;border:none;}QComboBox#PlaylistFilter::down-arrow{image:none;}"
        "QListView#PlaylistShots{background:%7;border:none;outline:none;padding:0;}"
        "QScrollBar:vertical{width:7px;background:%7;margin:0;}QScrollBar::handle:vertical{background:%5;border-radius:3px;min-height:30px;}"
        "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;}")
        .arg(ink,sub,review::inset().name(),review::mix(review::panel(),review::text(),10).name(),
             review::border().name(),review::accent().name(),bg));
    for (auto* b:findChildren<QToolButton*>()) {
        const auto glyph=b->property("review.glyph");
        if (!glyph.isValid()) continue;
        b->setStyleSheet(review::flatButtons(14));
        b->setIcon(review::icon(Glyph(glyph.toInt())));
    }
    _p->listView->viewport()->update();
    update();
}

void PlaylistPanel::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.fillRect(rect(),review::panel());
}

int PlaylistPanel::currentShotIndex() const
{
    auto* selection = _p->listView->selectionModel();
    const auto current = selection->currentIndex();
    if (current.isValid() && selection->isSelected(current))
        return _p->proxyModel->mapToSource(current).row();
    const auto sel = selection->selectedIndexes();
    if (sel.isEmpty()) return -1;
    return _p->proxyModel->mapToSource(sel.first()).row();
}

static void importPlaylistPaths(PlaylistPanel& panel, const QStringList& paths)
{
    QStringList clips;
    for (const auto& p : paths) {
        const QString suffix = QFileInfo(p).suffix().toLower();
        if ((suffix == "exr" || suffix == "dpx") && ReviewExport::isStillImage(p)) {
            // Keep the order seen by synchronous sequence import handlers.
            panel.model()->addPaths(clips);
            clips.clear();
            Q_EMIT panel.sequenceImportRequested(p);
        } else {
            clips.append(p);
        }
    }
    panel.model()->addPaths(clips);
}

void PlaylistPanel::_onAddFiles()
{
    importPlaylistPaths(*this, QFileDialog::getOpenFileNames(this, QString::fromUtf8("添加文件"), {},
        MediaProbe::mediaFileDialogFilter()));
}
void PlaylistPanel::_onRemove()
{
    auto sel = _p->listView->selectionModel()->selectedIndexes();
    if (sel.isEmpty()) {
        return;
    }
    QList<int> rows;
    QStringList removedPaths;
    for (auto& i : sel) {
        const int row = _p->proxyModel->mapToSource(i).row();
        if (row >= 0 && row < _p->model->shotCount()) {
            rows.push_back(row);
            removedPaths << _p->model->shotAt(row).path;
        }
    }
    _p->model->removeShots(std::move(rows));
    if (!removedPaths.isEmpty()) {
        Q_EMIT shotsRemoved(removedPaths);
    }
}
void PlaylistPanel::_onClear()
{
    QStringList removedPaths;
    for (int i = 0; i < _p->model->shotCount(); ++i) {
        removedPaths << _p->model->shotAt(i).path;
    }
    _p->model->clear();
    _p->shotA = _p->shotB = -1;
    if (!removedPaths.isEmpty()) {
        Q_EMIT playlistCleared(removedPaths);
    }
}
void PlaylistPanel::_onSearch(const QString& t) { _p->proxyModel->setFilterFixedString(t); }
void PlaylistPanel::_onItemActivated(const QModelIndex& i)
{
    QModelIndex src = _p->proxyModel->mapToSource(i);
    if (!src.isValid()) return;
    auto* selection = _p->listView->selectionModel();
    selection->setCurrentIndex(i, selection->isSelected(i)
        ? QItemSelectionModel::NoUpdate : QItemSelectionModel::ClearAndSelect);
    // The active playback row changes only after the open succeeds.
    const QString path = _p->model->shotAt(src.row()).path;
    Q_EMIT shotActivated(path);
}
void PlaylistPanel::_onSetShotA() { int i=currentShotIndex(); if(i>=0){_p->shotA=i; const auto& s=_p->model->shotAt(i); Q_EMIT shotASelected(s.path);} }
void PlaylistPanel::_onSetShotB() { int i=currentShotIndex(); if(i>=0){_p->shotB=i; const auto& s=_p->model->shotAt(i); Q_EMIT shotBSelected(s.path);} }
void PlaylistPanel::_onCycleStatus()
{
    auto sel = _p->listView->selectionModel()->selectedIndexes();
    if (sel.isEmpty()) return;
    static const QColor colors[] = {kSec, kApproved, kReview, kNeedsFix, kWIP};
    // Changing a status can immediately remove that row from the filter.
    // Resolve the entire selection while all proxy indexes are still valid.
    QList<int> rows;
    for (const auto& i : std::as_const(sel)) {
        const auto source = _p->proxyModel->mapToSource(i);
        if (source.isValid()) rows.append(source.row());
    }
    for (const int r : std::as_const(rows)) {
        QColor cur = _p->model->statusColorAt(r);
        int ci=0; for (int j=1;j<5;j++) if(cur==colors[j]){ci=j;break;}
        QColor next = colors[(ci+1)%5];
        _p->model->setStatusColor(r, next);
        Q_EMIT statusChanged(r, next);
    }
}

void PlaylistPanel::_onSortAsc() { _p->model->sort(true); }
void PlaylistPanel::_onSortDesc() { _p->model->sort(false); }

void PlaylistPanel::keyPressEvent(QKeyEvent* e)
{
    switch(e->key()) {
    case Qt::Key_Up: case Qt::Key_Down: {
        auto sel = _p->listView->selectionModel()->selectedIndexes();
        int row = sel.isEmpty() ? 0 : sel.first().row() + (e->key()==Qt::Key_Up?-1:1);
        if (row<0) row=_p->proxyModel->rowCount()-1;
        if (row>=_p->proxyModel->rowCount()) row=0;
        QModelIndex n = _p->proxyModel->index(row,0);
        if (n.isValid()) { _p->listView->selectionModel()->select(n, QItemSelectionModel::ClearAndSelect); _p->listView->scrollTo(n); _onItemActivated(n); }
        return;
    }
    case Qt::Key_Enter: case Qt::Key_Return: {
        auto sel = _p->listView->selectionModel()->selectedIndexes();
        if (!sel.isEmpty()) _onItemActivated(sel.first());
        return;
    }
    case Qt::Key_Delete:
    case Qt::Key_Backspace:
        _onRemove();
        return;
    }
    QWidget::keyPressEvent(e);
}

void PlaylistPanel::dragEnterEvent(QDragEnterEvent* e) {
    for (const auto& url : e->mimeData()->urls()) {
        if (url.isLocalFile()) { e->acceptProposedAction(); return; }
    }
}
void PlaylistPanel::dropEvent(QDropEvent* e) {
    if (e->dropAction() == Qt::IgnoreAction) return;
    QStringList paths;
    for (const auto& u : e->mimeData()->urls()) {
        if (u.isLocalFile() && !u.toLocalFile().isEmpty()) paths.append(u.toLocalFile());
    }
    if (paths.isEmpty()) return;
    importPlaylistPaths(*this, paths);
    e->acceptProposedAction();
}

void PlaylistPanel::_onImportOtio()
{
    QString path = QFileDialog::getOpenFileName(this, QString::fromUtf8("导入 OTIO"), {}, "OTIO (*.otio);;JSON (*.json)");
    if (path.isEmpty()) return;
    OtioImporter::importAsync(path, _p->model, [this](bool ok) {
        auto* mw = qobject_cast<QMainWindow*>(window());
        if (mw && mw->statusBar()) mw->statusBar()->showMessage(ok
            ? QStringLiteral("OTIO 已导入")
            : QStringLiteral("未替换播放列表。请检查媒体引用、剪辑范围、间隙或导入期间的列表变更。"), 8000);
    });
}
void PlaylistPanel::_onExportOtio()
{
    if (_p->model->rowCount()==0) return;
    QString path = QFileDialog::getSaveFileName(this, QString::fromUtf8("导出 OTIO"), "timeline.otio", "OTIO (*.otio)");
    if (path.isEmpty()) return;
    OtioExporter::exportAsync(path, _p->model, [this](const QString& error) {
        if (!error.isEmpty()) QMessageBox::warning(this, QStringLiteral("OTIO 导出失败"), error);
        else if (auto* mw = qobject_cast<QMainWindow*>(window()))
            mw->statusBar()->showMessage(QStringLiteral("OTIO 已导出"), 3000);
    });
}

} // namespace cgplay
