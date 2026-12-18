#include "ReviewPanel.h"
#include "ReviewIndex.h"
#include "../../common/theme/ReviewStyle.h"
#include <QMenu>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QTabBar>
#include <QTimer>
#include <QSignalBlocker>

#include "AnnotationItem.h"
#include "AnnotationManager.h"
#include "core/playback/api/Timecode.h"

#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QApplication>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QTextLayout>
#include <QVBoxLayout>

#include <algorithm>

namespace cgplay {

using review::Glyph;
static const char* kSec = "#aab4c0";

namespace {

// QLabel's word wrapping can still truncate a single long shot name. Use
// the same line layout for sizing and painting, without changing the note.
class NoteLabel final : public QLabel
{
public:
    NoteLabel(const QString& text, QWidget* parent) : QLabel(text, parent)
    {
        setTextFormat(Qt::PlainText);
        setWordWrap(true);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }

    int heightForWidth(int width) const override { return layoutText(width, nullptr); }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setPen(palette().color(foregroundRole()));
        layoutText(width(), &painter);
    }

private:
    int layoutText(int width, QPainter* painter) const
    {
        QTextLayout layout(text().replace('\n', QChar::LineSeparator), font());
        QTextOption options;
        options.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        layout.setTextOption(options);
        qreal height = 0;
        layout.beginLayout();
        for (;;) {
            auto line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(qMax(1, width));
            line.setPosition(QPointF(0, height));
            height += line.height();
        }
        layout.endLayout();
        if (painter) layout.draw(painter, QPointF());
        return qCeil(height);
    }
};

QColor statusColor(ReviewStatus status)
{
    if (status==ReviewStatus::Resolved) return QColor("#87c9b9");
    if (status==ReviewStatus::InProgress) return QColor("#99b7e8");
    return review::accent();
}

QString stateName(ReviewStatus status)
{
    if (status==ReviewStatus::Resolved) return QStringLiteral("已确认");
    if (status==ReviewStatus::InProgress) return QStringLiteral("处理中");
    return QStringLiteral("待处理");
}

class AuthorLabel final : public QLabel
{
public:
    using QLabel::QLabel;
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setPen(palette().color(foregroundRole()));
        p.drawText(rect(),Qt::AlignVCenter|Qt::AlignLeft,
                   fontMetrics().elidedText(text(),Qt::ElideRight,width()));
    }
};

} // namespace

ReviewPanel::ReviewPanel(AnnotationManager* mgr, QWidget* parent)
    : QWidget(parent)
    , _mgr(mgr)
{
    setMinimumWidth(0);
    setMinimumHeight(160);
    setAttribute(Qt::WA_StyledBackground, false);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    _tabWidget = new QTabWidget(this);
    _tabWidget->setDocumentMode(true);
    _tabWidget->setElideMode(Qt::ElideRight);
    _tabWidget->setUsesScrollButtons(true);
    _tabWidget->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Expanding);
    auto* close = new QToolButton(_tabWidget);
    close->setObjectName(QStringLiteral("ReviewClosePanel"));
    close->setToolTip(QStringLiteral("收起审阅面板"));
    close->setAccessibleName(close->toolTip());
    close->setFixedSize(38,48);
    close->setCursor(Qt::PointingHandCursor);
    close->setIcon(review::icon(Glyph::Close));
    close->setStyleSheet(review::flatButtons());
    // Reposition after QTabWidget has laid out its document-mode tab bar.
    close->setParent(this);
    close->raise();
    auto* reviewTab = new QWidget(this);
    auto* metadataTab = new QWidget(this);
    auto* infoTab = new QWidget(this);

    _setupReviewTab(reviewTab);
    _setupMetadataTab(metadataTab);
    _setupInfoTab(infoTab);

    _tabWidget->addTab(reviewTab, QStringLiteral("审阅"));
    _tabWidget->addTab(metadataTab, QStringLiteral("元数据"));
    _tabWidget->addTab(infoTab, QStringLiteral("信息"));

    layout->addWidget(_tabWidget, 1);
    applyReviewStyle();
}

void ReviewPanel::_setupReviewTab(QWidget* tab)
{
    _reviewTab = tab;
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    _toolsHost = new QWidget(tab);
    _toolsHost->setObjectName(QStringLiteral("ReviewToolsHost"));
    _toolsHost->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    _toolsLayout = new QVBoxLayout(_toolsHost);
    _toolsLayout->setContentsMargins(0,0,0,1);
    _toolsLayout->setSpacing(0);
    layout->addWidget(_toolsHost);
    auto* notesRow = new QHBoxLayout;
    notesRow->setSpacing(4);
    notesRow->setContentsMargins(12,6,10,6);
    _listTitle = new QLabel(QStringLiteral("批注记录"),tab);
    _listTitle->setObjectName(QStringLiteral("ReviewHistoryTitle"));
    _listTitle->setFixedHeight(39);
    notesRow->addWidget(_listTitle);
    notesRow->addStretch();
    _filterToggle = new QToolButton(tab);
    _filterToggle->setObjectName(QStringLiteral("ReviewFilters"));
    _filterToggle->setToolTip(QStringLiteral("搜索和筛选批注"));
    _filterToggle->setAccessibleName(_filterToggle->toolTip());
    _filterToggle->setCheckable(true);
    _filterToggle->setFixedSize(30,30);
    _filterToggle->setIcon(review::icon(Glyph::Search));
    _filterToggle->setStyleSheet(review::flatButtons());
    notesRow->addWidget(_filterToggle);
    _sortCombo = new review::ComboBox(tab);
    _sortCombo->setObjectName(QStringLiteral("ReviewSort"));
    _sortCombo->setAccessibleName(QStringLiteral("批注排序"));
    _sortCombo->addItems({QStringLiteral("按时间"),QStringLiteral("按创建"),QStringLiteral("按状态")});
    _sortCombo->setFixedHeight(32);
    _sortCombo->setMinimumContentsLength(3);
    connect(_sortCombo,&QComboBox::currentIndexChanged,this,&ReviewPanel::_filter);
    notesRow->addWidget(_sortCombo);
    layout->addLayout(notesRow);
    _filters = new QWidget(tab);
    _filterRow = new QBoxLayout(QBoxLayout::LeftToRight,_filters);
    _filterRow->setContentsMargins(9,2,9,8);
    _filterRow->setSpacing(6);
    _search = new QLineEdit(_filters);
    _search->setObjectName(QStringLiteral("ReviewSearch"));
    _search->setAccessibleName(QStringLiteral("搜索作者、批注或回复"));
    _search->setPlaceholderText(QStringLiteral("搜索作者、批注或回复"));
    _search->setClearButtonEnabled(true);
    _search->setFixedHeight(32);
    _search->setMinimumWidth(0);
    _search->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    connect(_search,&QLineEdit::textChanged,this,&ReviewPanel::_filter);
    _filterRow->addWidget(_search,1);
    _statusFilter = new review::ComboBox(_filters);
    _statusFilter->setObjectName(QStringLiteral("ReviewStatusFilter"));
    _statusFilter->addItems({QStringLiteral("全部"),QStringLiteral("待处理"),QStringLiteral("处理中"),QStringLiteral("已确认")});
    _statusFilter->setFixedHeight(32);
    connect(_statusFilter,&QComboBox::currentIndexChanged,this,&ReviewPanel::_filter);
    _filterRow->addWidget(_statusFilter);
    auto* remove=new QPushButton(QStringLiteral("删除"),_filters);
    _remove=remove;
    remove->setEnabled(false);
    remove->setObjectName(QStringLiteral("annotationDeleteSelected"));
    remove->setAccessibleName(QStringLiteral("删除选中批注"));
    remove->setFixedSize(43,28);
    remove->setStyleSheet(review::flatButtons(13));
    connect(remove,&QPushButton::clicked,this,&ReviewPanel::_deleteSelected);
    _filterRow->addWidget(remove);
    layout->addWidget(_filters);
    _filters->hide();
    connect(_filterToggle,&QToolButton::toggled,this,[this](bool visible) {
        _filters->setVisible(visible);
        if (visible) _search->setFocus();
        else {
            const QSignalBlocker block(_statusFilter);
            _statusFilter->setCurrentIndex(0);
            const QSignalBlocker blockSearch(_search);
            _search->clear();
            _filter();
        }
    });
    _scrollArea = new QScrollArea(tab);
    _scrollArea->setWidgetResizable(true);
    _scrollArea->setFrameShape(QFrame::NoFrame);
    _scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    _scrollArea->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Expanding);
    _cardContainer = new QWidget;
    _cardContainer->setObjectName(QStringLiteral("ReviewCards"));
    _cardContainer->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    _cardLayout = new QVBoxLayout(_cardContainer);
    _cardLayout->setContentsMargins(0,0,0,0);
    _cardLayout->setSpacing(0);
    _scrollArea->setWidget(_cardContainer);
    _scrollArea->viewport()->installEventFilter(this);
    connect(_scrollArea->verticalScrollBar(), &QScrollBar::rangeChanged,
            this, &ReviewPanel::_revealSelectedCard);
    layout->addWidget(_scrollArea,1);
    auto* dock = new QWidget(tab);
    dock->setObjectName(QStringLiteral("ReviewComposeDock"));
    dock->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    auto* bottom = new QHBoxLayout(dock);
    bottom->setContentsMargins(0,0,0,0);
    bottom->setSpacing(0);
    _composer = new QLineEdit(dock);
    _composer->setObjectName(QStringLiteral("ReviewComposer"));
    _composer->setAccessibleName(QStringLiteral("在当前帧添加批注"));
    _composer->setPlaceholderText(QStringLiteral("在当前帧添加批注…"));
    _composer->setFixedHeight(54);
    _composer->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    _composer->setTextMargins(0,0,44,0);
    _composer->installEventFilter(this);
    _send = new QPushButton(_composer);
    _send->setObjectName(QStringLiteral("ReviewSend"));
    _send->setToolTip(QStringLiteral("发送批注  Enter"));
    _send->setAccessibleName(QStringLiteral("发送批注"));
    _send->setIconSize(QSize(21,21));
    _send->setFixedSize(35,35);
    _send->setCursor(Qt::PointingHandCursor);
    connect(_send,&QPushButton::clicked,this,&ReviewPanel::_submit);
    connect(_composer,&QLineEdit::returnPressed,this,&ReviewPanel::_submit);
    bottom->addWidget(_composer);
    auto* composerBox=new QHBoxLayout;
    composerBox->setObjectName(QStringLiteral("ReviewComposerMargins"));
    composerBox->setContentsMargins(17,9,17,17);
    composerBox->addWidget(dock);
    layout->addLayout(composerBox);
}

void ReviewPanel::resetComposer()
{
    _replyId.clear();
    _composer->clear();
    _composer->setPlaceholderText(_compactReview?QStringLiteral("添加批注…"):QStringLiteral("在当前帧添加批注…"));
    _composer->setToolTip({});
    for(auto* action:_composer->actions()) {
        if (action->objectName()!=QStringLiteral("ReviewCancelReply")) continue;
        _composer->removeAction(action);
        action->deleteLater();
    }
}

void ReviewPanel::_beginReply(const QString& id,const QString& author)
{
    if (_replyId.isEmpty()) {
        auto* cancel=_composer->addAction(review::icon(Glyph::Close),QLineEdit::LeadingPosition);
        cancel->setObjectName(QStringLiteral("ReviewCancelReply"));
        cancel->setToolTip(QStringLiteral("取消回复"));
        connect(cancel,&QAction::triggered,this,&ReviewPanel::resetComposer);
    }
    _replyId=id;
    _composer->setPlaceholderText(QStringLiteral("回复 %1…").arg(author));
    _composer->setToolTip(QStringLiteral("正在回复 %1，Esc 取消").arg(author));
    _composer->setFocus();
}

void ReviewPanel::_submit()
{
    const QString text=_composer->text().trimmed();
    if (text.isEmpty()) { _composer->setFocus();return; }
    const auto id=_replyId;
    resetComposer();
    if (id.isEmpty()) Q_EMIT createNoteRequested(text);
    else if (_numbers.contains(id)) Q_EMIT replyRequested(id,text);
}

void ReviewPanel::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    if (auto* close=findChild<QToolButton*>(QStringLiteral("ReviewClosePanel"))) {
        close->move(qMax(0,width()-44),2);
        close->raise();
    }
    auto* tabs=_tabWidget->tabBar();
    const int padding=width()<244 ? 5 : width()<290 ? 9 : 15;
    if (tabs->property("reviewTabPadding").toInt()!=padding) {
        tabs->setProperty("reviewTabPadding",padding);
        tabs->setStyleSheet(QStringLiteral("QTabBar::tab{padding:0 %1px;}").arg(padding));
    }
    tabs->setMaximumWidth(qMax(60,width()-46));
    const bool compact=width()<296;
    const bool tiny=width()<218;
    _listTitle->setVisible(!tiny);
    _listTitle->setText(width()<218?QStringLiteral("批注"):QStringLiteral("批注记录"));
    if (_replyId.isEmpty())
        _composer->setPlaceholderText(compact?QStringLiteral("添加批注…"):QStringLiteral("在当前帧添加批注…"));
    const bool shortPanel = height() < 480;
    _listTitle->setFixedHeight(shortPanel ? 30 : 39);
    _composer->setFixedHeight(shortPanel ? 44 : 54);
    _filterRow->setDirection(tiny?QBoxLayout::TopToBottom:QBoxLayout::LeftToRight);
    if (auto* box=findChild<QHBoxLayout*>(QStringLiteral("ReviewComposerMargins")))
        box->setContentsMargins(tiny?5:17,shortPanel?4:9,tiny?5:17,shortPanel?7:17);
    if (compact!=_compactReview || tiny!=_tiny) {
        _compactReview=compact;
        _tiny=tiny;
        _filter();
    }
}

void ReviewPanel::_populateCards(const QVector<AnnotationItem>& anns)
{
    const bool keepSelection = _selectedCard && !_activeId.isEmpty() &&
        _selectedCard->property("annId").toString() == _activeId;
    _byId.clear();
    _selectedCard=nullptr;
    while (auto* item=_cardLayout->takeAt(0)) {
        if (auto* w=item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    if (anns.isEmpty()) {
        auto* empty=new QLabel(_annotations.isEmpty()?QStringLiteral("暂无批注"):QStringLiteral("没有匹配的批注"),_cardContainer);
        empty->setObjectName(QStringLiteral("ReviewEmpty"));
        empty->setAlignment(Qt::AlignCenter);
        empty->setFixedHeight(82);
        empty->setStyleSheet(QStringLiteral("color:%1;background:transparent;font-size:14px;").arg(review::secondary().name()));
        _cardLayout->addWidget(empty);
    }
    for (const auto& ann:anns) {
        auto* card=new QFrame(_cardContainer);
        card->setObjectName(QStringLiteral("ReviewCard"));
        card->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        card->setFrameShape(QFrame::NoFrame);
        card->setCursor(Qt::PointingHandCursor);
        const QString id=ann.id;
        _byId.insert(id,card);
        const auto sc=statusColor(ann.status);
        const int number=_numbers.value(id);
        card->setProperty("annId",id);
        card->setProperty("frame",ann.frame);
        card->setProperty("ordinal",number);
        card->setProperty("statusColor",sc);
        card->setProperty("selected",false);
        card->setMinimumHeight(_compactReview?114:144);
        auto* content=new QVBoxLayout(card);
        const int margin=_tiny?7:_compactReview?11:19;
        const int vertical = _compactReview ? 10 : 18;
        content->setContentsMargins(margin,vertical,margin,vertical);
        content->setSpacing(_compactReview ? 6 : 9);
        auto* header=new QBoxLayout(_compactReview?QBoxLayout::TopToBottom:QBoxLayout::LeftToRight);
        header->setSpacing(_compactReview?3:9);
        auto* who=new QHBoxLayout;
        who->setSpacing(_compactReview?7:12);
        const auto author=ann.author.isEmpty()?QStringLiteral("用户"):ann.author;
        auto* avatar=new QLabel(author.left(1),card);
        avatar->setTextFormat(Qt::PlainText);
        const int diameter=_compactReview?26:35;
        avatar->setFixedSize(diameter,diameter);
        avatar->setAlignment(Qt::AlignCenter);
        const char* shades[]={"#405762","#70523b","#514c6b","#395e54","#614657"};
        avatar->setStyleSheet(QStringLiteral("QLabel{font:600 14px 'Microsoft YaHei UI';border:none;background:%1;"
            "border-radius:%2px;color:#edf0f5;}").arg(shades[qMax(0,number-1)%5]).arg(diameter/2));
        who->addWidget(avatar);
        auto* name=new AuthorLabel(author,card);
        name->setObjectName(QStringLiteral("ReviewAuthor"));
        name->setTextFormat(Qt::PlainText);
        name->setToolTip(author.toHtmlEscaped());
        name->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        name->setMinimumHeight(22);
        who->addWidget(name,1);
        header->addLayout(who,1);
        const auto tcText=_mediaFps>0?formatFrameTimecode(ann.frame,_mediaFps)
            :QStringLiteral("帧 %1（帧率未就绪）").arg(ann.frame);
        auto* tc=new QLabel(tcText,card);
        tc->setObjectName(QStringLiteral("annotationTimecode"));
        tc->setWordWrap(_mediaFps<=0);
        tc->setAlignment(_compactReview?Qt::AlignLeft:Qt::AlignRight|Qt::AlignVCenter);
        tc->installEventFilter(this);
        header->addWidget(tc,0,Qt::AlignVCenter);
        content->addLayout(header);
        const int indent=_compactReview?0:47;
        auto body=[&](const QString& text, bool reply) {
            auto* row=new QHBoxLayout;
            row->setContentsMargins(indent,0,0,0);
            auto* label=new NoteLabel(text,card);
            label->setObjectName(reply?QStringLiteral("ReviewReplyBody"):QStringLiteral("ReviewBody"));
            label->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
            label->installEventFilter(this);
            row->addWidget(label,1);
            content->addLayout(row);
        };
        body(ann.comment.isEmpty()?QStringLiteral("暂无备注"):ann.comment,false);
        for (const auto& reply:ann.comments) {
            if (reply.text==ann.comment && reply.author==ann.author && ann.comments.size()==1) continue;
            body(QStringLiteral("%1  ·  %2").arg(reply.author,reply.text),true);
        }
        auto* foot=new QHBoxLayout;
        foot->setContentsMargins(indent,0,0,0);
        foot->setSpacing(_tiny?3:7);
        auto* edit=new QPushButton(card);
        edit->setObjectName(QStringLiteral("ReviewEdit"));
        edit->setToolTip(QStringLiteral("编辑批注"));
        edit->setAccessibleName(edit->toolTip());
        edit->setFixedSize(_tiny?19:24,25);
        edit->setIcon(review::icon(Glyph::Edit));
        edit->setStyleSheet(review::flatButtons());
        connect(edit,&QPushButton::clicked,this,[this,id]{_requestCommentEdit(id);});
        auto* serial=new QLabel(review::number(number),card);
        serial->setObjectName(QStringLiteral("ReviewOrdinal"));
        serial->setAlignment(Qt::AlignCenter);
        serial->setMinimumSize(25,20);
        foot->addWidget(serial,0,Qt::AlignVCenter);
        auto* state=new QToolButton(card);
        state->setObjectName(QStringLiteral("ReviewStatus"));
        state->setToolTip(stateName(ann.status)+QStringLiteral("，单击切换状态"));
        state->setAccessibleName(state->toolTip());
        state->setIcon(review::icon(ann.status==ReviewStatus::Resolved?Glyph::Check:
            ann.status==ReviewStatus::InProgress?Glyph::Clock:Glyph::Ring,sc));
        state->setIconSize(QSize(16,16));
        state->setText(stateName(ann.status));
        state->setToolButtonStyle(_tiny?Qt::ToolButtonIconOnly:Qt::ToolButtonTextBesideIcon);
        state->setFixedSize(_tiny?22:72,25);
        state->setStyleSheet(review::flatButtons(13)+(ann.status==ReviewStatus::Resolved
            ? QStringLiteral("QToolButton{color:%1;}").arg(sc.name()) : QString()));
        connect(state,&QToolButton::clicked,this,[this,id,s=ann.status] {
            Q_EMIT statusRequested(id,(int(s)+1)%3);
        });
        foot->addWidget(state);
        foot->addStretch();
        foot->addWidget(edit);
        auto* reply=new QToolButton(card);
        reply->setObjectName(QStringLiteral("ReviewReply"));
        reply->setAccessibleName(QStringLiteral("回复批注"));
        reply->setToolTip(QStringLiteral("回复批注"));
        reply->setText(QStringLiteral("回复"));
        reply->setIcon(review::icon(Glyph::Reply));
        reply->setToolButtonStyle(_compactReview?Qt::ToolButtonIconOnly:Qt::ToolButtonTextBesideIcon);
        reply->setFixedSize(_compactReview?22:54,25);
        reply->setStyleSheet(review::flatButtons(13));
        connect(reply,&QToolButton::clicked,this,[this,id,author]{_beginReply(id,author);});
        foot->addWidget(reply);
        content->addLayout(foot);
        card->installEventFilter(this);
        _cardLayout->addWidget(card);
        _applyCardStyle(card,sc,false);
    }
    _cardLayout->addStretch();
    _cardLayout->invalidate();
    _cardContainer->updateGeometry();
    _syncHighlight(keepSelection);
    if (!_selectedCard) _updateMetadata();
}

void ReviewPanel::_setupMetadataTab(QWidget* tab)
{
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(12, 12, 12, 12);
    auto* scroll = new QScrollArea(tab);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* host=new QWidget;
    auto* rows=new QVBoxLayout(host);
    _media = new NoteLabel(QStringLiteral("未打开媒体"),host);
    _media->setObjectName(QStringLiteral("ReviewMediaDetails"));
    _metadata = new NoteLabel(QStringLiteral("选择批注查看详情"),host);
    _metadata->setObjectName(QStringLiteral("ReviewAnnotationDetails"));
    for (auto* label:{_media,_metadata}) {
        label->setStyleSheet(QStringLiteral("font-size:14px;background:transparent;border:none;"));
        rows->addWidget(label);
        rows->addSpacing(16);
    }
    scroll->setWidget(host);
    rows->addStretch();
    layout->addWidget(scroll);
}

void ReviewPanel::setMediaDetails(const QString& details)
{
    _media->setText(details.isEmpty()?QStringLiteral("未打开媒体"):details);
    _media->updateGeometry();
}

void ReviewPanel::_updateMetadata()
{
    const auto row = _selectedCard
        ? _sourceRows.value(_selectedCard->property("annId").toString(), -1) : -1;
    if (row >= 0 && row < _annotations.size()) {
        const auto& a = _annotations.at(row);
        _metadata->setText(QStringLiteral("批注 %1   ·   %2\n\n作者   %3\n帧号   %4\n时间码   %5\n创建时间   %6\n\n%7")
            .arg(review::number(_numbers.value(a.id)),stateName(a.status),a.author)
            .arg(a.frame+1).arg(_mediaFps>0?formatFrameTimecode(a.frame,_mediaFps):QStringLiteral("—"),
                 a.createdTime,a.comment));
        _metadata->updateGeometry();
        return;
    }
    _metadata->setText(QStringLiteral("选择批注查看详情"));
    _metadata->updateGeometry();
}

void ReviewPanel::_setupInfoTab(QWidget* tab)
{
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(12, 12, 12, 12);
    auto* label = new QLabel(
        QStringLiteral(
            "CGPlay %1\n\n"
            "快捷键\n"
            "Space  播放 / 暂停\n"
            "J / K / L  倒放 / 停止 / 正放\n"
            "Left / Right  按设置的步长后退或前进\n"
            "F  适应窗口\n"
            "F11  全屏\n"
            "Alt + 工具键  批注工具").arg(QCoreApplication::applicationVersion()),
        tab);
    label->setWordWrap(true);
    label->setStyleSheet(QString("color:%1;font-size:12px;background:transparent;").arg(kSec));
    layout->addWidget(label);
    layout->addStretch();
}

void ReviewPanel::_setupSettingsTab(QWidget* tab)
{
    _settingsTabHost = tab;
    auto* layout = new QVBoxLayout(tab);
    _settingsLayout = layout;
    layout->setContentsMargins(12, 12, 12, 12);
    auto* label = new QLabel(
        QStringLiteral(
            "面板设置\n\n"
            "OCIO 相关控制请使用“颜色”菜单。\n"
            "OTIO 导入 / 导出请使用“文件”菜单。"),
        tab);
    label->setWordWrap(true);
    label->setStyleSheet(QString("color:%1;font-size:12px;background:transparent;").arg(kSec));
    _settingsPlaceholder = label;
    layout->addWidget(label);
    layout->addStretch();
}

void ReviewPanel::refresh(const QVector<AnnotationItem>& all, int currentFrame, double mediaFps)
{
    _mediaFps = std::isfinite(mediaFps) && mediaFps > 0.0 && mediaFps <= 1000000.0 ? mediaFps : 0.0;
    // A rate change must refresh cards even if annotation content is unchanged.
    QString signature = QString::number(_mediaFps, 'g', 17) + QLatin1Char('|');
    signature.reserve(all.size() * 32);
    const auto appendField = [&signature](const QString& value) {
        signature += QString::number(value.size()) + QLatin1Char(':') + value;
    };
    for (const auto& ann : all) {
        appendField(ann.id);
        appendField(QString::number(ann.frame));
        appendField(QString::number(static_cast<int>(ann.status)));
        appendField(ann.comment);
        appendField(ann.author);
        appendField(ann.createdTime);
        appendField(ann.assignee);
        appendField(QString::number(ann.comments.size()));
        for (const auto& reply:ann.comments) {
            appendField(reply.author);
            appendField(reply.text);
            appendField(reply.time);
        }
    }

    if (signature == _lastSignature) {
        setPlaybackFrame(currentFrame);
        return;
    }

    _currentFrame = currentFrame;
    _lastSignature = signature;
    _annotations = all;
    _numbers=review::ordinals(all);
    _firstAtFrame.clear();
    _sourceRows.clear();
    for (int i = 0; i < all.size(); ++i) {
        const auto& a = all.at(i);
        _sourceRows.insert(a.id, i);
        if (!_firstAtFrame.contains(a.frame)) _firstAtFrame.insert(a.frame, a.id);
    }
    if (!_numbers.contains(_activeId)) _activeId.clear();
    if (!_replyId.isEmpty() && !_numbers.contains(_replyId)) resetComposer();
    _tabWidget->setTabText(0,QStringLiteral("审阅  %1").arg(all.size()));
    _filter();
}

void ReviewPanel::setToolsWidget(QWidget* widget)
{
    if (!widget || !_toolsLayout) {
        return;
    }

    while (QLayoutItem* item = _toolsLayout->takeAt(0)) {
        if (auto* existingWidget = item->widget()) {
            if (existingWidget != widget) {
                existingWidget->hide();
                existingWidget->setParent(nullptr);
            }
        }
        delete item;
    }

    widget->setParent(_toolsHost);
    widget->setVisible(true);
    widget->show();
    _toolsLayout->addWidget(widget);
}

void ReviewPanel::setSettingsWidget(QWidget* widget)
{
    if (!widget || !_settingsLayout || !_settingsTabHost) {
        return;
    }
    if (_settingsWidget == widget) {
        return;
    }

    if (_settingsWidget) {
        _settingsLayout->removeWidget(_settingsWidget);
        _settingsWidget->hide();
        _settingsWidget->deleteLater();
        _settingsWidget = nullptr;
    }
    if (_settingsPlaceholder) {
        _settingsPlaceholder->hide();
    }

    widget->setParent(_settingsTabHost);
    widget->show();
    _settingsLayout->insertWidget(std::max(0, _settingsLayout->count() - 1), widget);
    _settingsWidget = widget;
}

void ReviewPanel::setCurrentTab(int index)
{
    if (_tabWidget && index >= 0 && index < _tabWidget->count()) {
        _tabWidget->setCurrentIndex(index);
    }
}

void ReviewPanel::selectById(const QString& id)
{
    _activeId = id;
    _syncHighlight(!id.isEmpty());
    if (!id.isEmpty()) _revealSelectedCard();
}

void ReviewPanel::_syncHighlight(bool preferSelection)
{
    // The playhead can reach a frame before its annotations are restored.
    // Highlight the same ID as the timeline without selecting it for editing.
    // Lookup uses original order; sorting/filtering must not transfer selection.
    const int row = _sourceRows.value(_activeId, -1);
    const bool useSelection = row >= 0 &&
        (preferSelection || _annotations.at(row).frame == _currentFrame);
    const auto id = useSelection ? _activeId : _firstAtFrame.value(_currentFrame);
    _setSelectedCard(_byId.value(id), false);
}

void ReviewPanel::_filter()
{
    const QString text = _search ? _search->text().trimmed().toLower() : QString();
    const int statusIndex = _statusFilter ? _statusFilter->currentIndex() : 0;
    const int sortIndex = _sortCombo ? _sortCombo->currentIndex() : 0;

    QVector<AnnotationItem> filtered;
    for (const auto& ann : _annotations) {
        if (!text.isEmpty() &&
            !ann.comment.toLower().contains(text) &&
            !ann.author.toLower().contains(text) &&
            std::none_of(ann.comments.cbegin(),ann.comments.cend(),[&](const Comment& c) {
                return c.author.contains(text,Qt::CaseInsensitive) || c.text.contains(text,Qt::CaseInsensitive);
            })) {
            continue;
        }
        if (statusIndex > 0 && static_cast<int>(ann.status) != statusIndex - 1) {
            continue;
        }
        filtered.append(ann);
    }

    if (sortIndex == 1) {
        std::stable_sort(filtered.begin(), filtered.end(), [](const AnnotationItem& a, const AnnotationItem& b) {
            return a.createdTime > b.createdTime;
        });
    } else if (sortIndex == 2) {
        std::stable_sort(filtered.begin(), filtered.end(), [](const AnnotationItem& a, const AnnotationItem& b) {
            return static_cast<int>(a.status) < static_cast<int>(b.status);
        });
    } else {
        std::stable_sort(filtered.begin(), filtered.end(), [](const AnnotationItem& a, const AnnotationItem& b) {
            return a.frame < b.frame;
        });
    }

    _populateCards(filtered);
}

void ReviewPanel::setPlaybackFrame(int frame)
{
    if (_currentFrame==frame) return;
    _currentFrame=frame;
    if (!_firstAtFrame.isEmpty() && (_selectedCard || _firstAtFrame.contains(frame)))
        _syncHighlight();
}

void ReviewPanel::applyReviewStyle()
{
    _tabWidget->setStyleSheet(QStringLiteral(
        "QTabWidget::pane{background:%1;border:0;border-top:1px solid %2;}"
        "QTabBar{background:transparent;border:0;}QTabBar::tab{background:transparent;color:%3;"
        "border:0;border-bottom:2px solid transparent;padding:0 15px;height:50px;font:600 15px 'Microsoft YaHei UI';}"
        "QTabBar::tab:selected{color:%4;border-bottom-color:%5;}QTabBar::tab:hover{color:%4;}"
        "QWidget#ReviewToolsHost{background:transparent;border-bottom:1px solid %2;}"
        "QLabel#ReviewHistoryTitle{color:%3;font:600 14px 'Microsoft YaHei UI';background:transparent;}"
        "QComboBox{font-size:14px;background:transparent;color:%3;border:0;padding:0 4px;}"
        "QComboBox::drop-down{border:none;width:17px;}QComboBox::down-arrow{image:none;}"
        "QScrollArea,QWidget#ReviewCards{background:%1;border:none;}"
        "QScrollBar:vertical{width:7px;background:%1;margin:0;}QScrollBar::handle:vertical{background:%2;border-radius:3px;min-height:30px;}"
        "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;}"
        "QLineEdit{background:%6;border:1px solid %2;border-radius:6px;font-size:14px;color:%4;padding:0 7px;}"
        "QLineEdit#ReviewComposer{padding:0 12px;font-size:15px;}QLineEdit:focus{border-color:%5;}")
        .arg(review::panel().name(),review::border().name(),review::secondary().name(),
             review::text().name(),review::accent().name(),review::inset().name()));
    _send->setStyleSheet(QStringLiteral("QPushButton{border:none;background:%1;border-radius:6px;padding:0;}"
        "QPushButton:hover{background:%2;}").arg(review::accent().name(),review::accent().lighter(112).name()));
    _send->setIcon(review::icon(Glyph::Send,review::onAccent()));
    _filter();
    update();
}

void ReviewPanel::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.fillRect(rect(),review::panel());
}

void ReviewPanel::_onDoubleClick(QTreeWidgetItem*, int) {}

void ReviewPanel::_onClick(QTreeWidgetItem*, int) {}

void ReviewPanel::_deleteSelected()
{
    if (_selectedCard && !_activeId.isEmpty() &&
        _selectedCard->property("annId").toString() == _activeId) {
        const QString id = _activeId;
        Q_EMIT annotationDeleted(id);
    }
}

void ReviewPanel::_requestCommentEdit(const QString& annId)
{
    if (!_mgr || annId.isEmpty()) {
        return;
    }

    const auto* ann = _mgr->get(annId);
    if (!ann) {
        return;
    }

    bool ok = false;
    const QString text = QInputDialog::getMultiLineText(
        this,
        QStringLiteral("编辑备注"),
        QStringLiteral("备注内容"),
        ann->comment,
        &ok);
    if (!ok) {
        return;
    }

    Q_EMIT annotationCommentEdited(annId, text.trimmed());
}

void ReviewPanel::_setSelectedCard(QFrame* card, bool emitSignal)
{
    const auto id = card ? card->property("annId").toString() : QString{};
    if (emitSignal && !id.isEmpty()) _activeId = id;
    _remove->setEnabled(!id.isEmpty() && id == _activeId);
    if (_selectedCard != card) {
        if (_selectedCard) {
            _selectedCard->setProperty("selected", false);
            _applyCardStyle(_selectedCard, _selectedCard->property("statusColor").value<QColor>(), false);
        }
        _selectedCard = card;
        if (card) {
            card->setProperty("selected", true);
            _applyCardStyle(card, card->property("statusColor").value<QColor>(), true);
            _revealSelectedCard();
        }
        _updateMetadata();
    }
    if (emitSignal && !id.isEmpty()) Q_EMIT annotationSelected(id);
}

void ReviewPanel::_revealSelectedCard()
{
    // Selection can precede a rebuild or a scroll range change. Coalesce both
    // notifications and use the surviving card's final content coordinates.
    if (_revealPending || !_selectedCard) return;
    _revealPending = true;
    QTimer::singleShot(0, this, [this] {
        _revealPending = false;
        if (!_selectedCard || !_selectedCard->isVisibleTo(this)) return;
        auto* scroll = _scrollArea->verticalScrollBar();
        const int height = _scrollArea->viewport()->height();
        const int y = _selectedCard->mapTo(_cardContainer, QPoint()).y();
        const int bottom = y + _selectedCard->height();
        if (y < scroll->value() || bottom > scroll->value() + height) {
            // With a long discussion keep the author and the timecode in view.
            scroll->setValue(y - qMax(0, (height - _selectedCard->height()) / 2));
        }
    });
}

void ReviewPanel::_applyCardStyle(QFrame* card, const QColor& statusColor, bool selected)
{
    if (!card) {
        return;
    }

    const auto fill = selected ? review::active() : review::panel();
    const auto ink = selected ? review::accent() : review::secondary();
    const auto ordinal = selected ? review::accent() : review::mix(fill,review::text(),18);
    card->setStyleSheet(QStringLiteral(
        "QFrame#ReviewCard{background:%1;border:none;border-left:3px solid %2;border-radius:0;}"
        "QFrame#ReviewCard:hover{background:%3;}"
        "QLabel{background:transparent;border:0;color:%4;font-size:%5px;}"
        "QLabel#annotationTimecode{color:%6;font:600 14px 'Consolas';}"
        "QLabel#ReviewAuthor{font:600 %5px 'Microsoft YaHei UI';}"
        "QLabel#ReviewReplyBody{font-size:13px;color:%7;}"
        "QLabel#ReviewOrdinal{color:%6;border:1px solid %8;border-radius:4px;padding:0 3px;"
        "background:%9;font:600 12px 'Consolas';}")
        .arg(fill.name(),selected?review::accent().name():fill.name(),
             selected?fill.name():review::hover().name(),review::text().name())
        .arg(_compactReview?14:16).arg(ink.name(),review::secondary().name(),ordinal.name(),
             review::mix(fill,selected?review::accent():review::text(),9).name()));
    Q_UNUSED(statusColor)
}

bool ReviewPanel::eventFilter(QObject* obj, QEvent* event)
{
    if (_scrollArea && obj == _scrollArea->viewport()) {
        if (event->type() == QEvent::Resize || event->type() == QEvent::Show)
            _revealSelectedCard();
    } else if (obj==_composer) {
        if (event->type()==QEvent::Resize)
            _send->move(_composer->width()-45,(_composer->height()-_send->height())/2);
        if (event->type()==QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key()==Qt::Key_Escape) {
            if (!_replyId.isEmpty()) resetComposer();
            else _composer->clearFocus();
            return true;
        }
    } else if (event->type()==QEvent::MouseButtonPress) {
        auto* w=qobject_cast<QWidget*>(obj);
        auto* card=w && w->objectName()==QStringLiteral("ReviewCard") ? qobject_cast<QFrame*>(w)
            : w ? qobject_cast<QFrame*>(w->parentWidget()) : nullptr;
        if (!card || !card->property("annId").isValid()) return false;
        auto* mouse=static_cast<QMouseEvent*>(event);
        const auto id=card->property("annId").toString();
        const int frame=card->property("frame").toInt();
        if (mouse->button()==Qt::RightButton) {
            auto* menu=new QMenu(this);
            menu->setAttribute(Qt::WA_DeleteOnClose);
            menu->addAction(QStringLiteral("编辑批注"),this,[this,id]{_requestCommentEdit(id);});
            menu->addAction(QStringLiteral("删除批注"),this,[this,id]{Q_EMIT annotationDeleted(id);});
            menu->popup(mouse->globalPosition().toPoint());
            return true;
        }
        if (mouse->button()==Qt::LeftButton) {
            _setSelectedCard(card,true);
            Q_EMIT jumpToFrame(frame);
            return true;
        }
    }
    return QWidget::eventFilter(obj,event);
}

} // namespace cgplay
