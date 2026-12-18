#include "AnnotationToolbar.h"

#include "../../common/theme/ReviewStyle.h"
#include <QColorDialog>
#include <QMenu>
#include <QResizeEvent>
#include <QToolButton>

namespace cgplay {
using review::Glyph;
namespace {
QIcon swatch(const QColor& color)
{
    QPixmap image(44,44);
    image.setDevicePixelRatio(2);
    image.fill(Qt::transparent);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(review::border(),1));
    p.setBrush(color);
    p.drawEllipse(QRectF(1,1,20,20));
    p.end();
    return QIcon(image);
}
}

const QVector<QColor> AnnotationToolbar::kColorPresets = {
    QColor(255, 152, 73),
    QColor(255, 86, 86),
    QColor(245, 196, 66),
    QColor(64, 205, 104),
    QColor(57, 160, 255),
    QColor(95, 107, 255),
    QColor(174, 88, 255),
    QColor(255, 255, 255)
};

AnnotationToolbar::AnnotationToolbar(QWidget* parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    setFixedHeight(66);
    const QStringList tips = {QStringLiteral("选择"),QStringLiteral("箭头"),QStringLiteral("矩形"),
        QStringLiteral("圆形"),QStringLiteral("文字"),QStringLiteral("自由绘制"),QStringLiteral("点标记")};
    for (int i=0; i<=Point; ++i) {
        auto* button=new QPushButton(this);
        button->setObjectName(QStringLiteral("ReviewTool%1").arg(i));
        button->setToolTip(tips[i]);
        button->setAccessibleName(tips[i]);
        button->setCursor(Qt::PointingHandCursor);
        button->setIconSize(QSize(21,21));
        button->setCheckable(true);
        button->setProperty("cgplay.annotationTool",i);
        connect(button,&QPushButton::clicked,this,[this,i]{_onToolClicked(i);});
        _buttons.append(button);
    }
    _buttons[0]->setChecked(true);
    _palette = new QToolButton(this);
    _palette->setObjectName(QStringLiteral("ReviewPalette"));
    _palette->setAccessibleName(QStringLiteral("批注颜色"));
    _palette->setCursor(Qt::PointingHandCursor);
    _palette->setIconSize(QSize(21,21));
    _palette->setPopupMode(QToolButton::InstantPopup);
    auto* menu = new QMenu(_palette);
    _palette->setMenu(menu);
    const QStringList names = {QStringLiteral("橙色"),QStringLiteral("红色"),QStringLiteral("黄色"),
        QStringLiteral("绿色"),QStringLiteral("蓝色"),QStringLiteral("靛蓝"),QStringLiteral("紫色"),QStringLiteral("白色")};
    for (int i=0;i<kColorPresets.size();++i) {
        const auto color=kColorPresets[i];
        auto* action=menu->addAction(swatch(color),names[i]);
        action->setProperty("cgplay.annotationSwatch",color);
        action->setCheckable(true);
        connect(action,&QAction::triggered,this,[this,color]{setColor(color);});
    }
    menu->addSeparator();
    auto* custom=menu->addAction(QStringLiteral("自定义颜色…"),this,&AnnotationToolbar::_pickColor);
    custom->setObjectName(QStringLiteral("ReviewCustomColor"));
    applyReviewStyle();
    if (qApp) connect(qApp,&QApplication::paletteChanged,this,[this]{applyReviewStyle();});
}

void AnnotationToolbar::applyReviewStyle()
{
    const Glyph glyphs[]={Glyph::Select,Glyph::Arrow,Glyph::Box,Glyph::Oval,Glyph::Text,Glyph::Pen,Glyph::Pin};
    for (int i=0;i<_buttons.size();++i) {
        _buttons[i]->setIcon(review::icon(glyphs[i]));
        _buttons[i]->setStyleSheet(review::flatButtons());
    }
    _palette->setStyleSheet(review::flatButtons());
    _updateColorIndicator();
}

void AnnotationToolbar::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    const int columns=width()>=216?8:4;
    const int rows=8/columns, edge=width()<290?4:10;
    const int side=qBound(16,(width()-edge*2)/columns-2,37);
    const int h=rows==1?(width()<296?50:66):2*side+16;
    if (height()!=h) setFixedHeight(h);
    QWidget* cells[]={_buttons[Select],_buttons[FreeDraw],_buttons[Arrow],_buttons[Rectangle],
                     _buttons[Circle],_buttons[Text],_buttons[Point],_palette};
    for (int i=0;i<8;++i) {
        const int x=edge+qRound((i%columns+.5)*(width()-2*edge)/columns)-side/2;
        const int y=(h-rows*side-(rows-1)*4)/2+i/columns*(side+4);
        cells[i]->setGeometry(x,y,side,side);
    }
}

void AnnotationToolbar::setTool(Tool tool)
{
    if (tool >= Select && tool <= Point) {
        _onToolClicked(static_cast<int>(tool));
    }
}

void AnnotationToolbar::_onToolClicked(int tool)
{
    for (int i = 0; i < _buttons.size(); ++i) {
        _buttons[i]->setChecked(i == tool);
    }
    _currentTool = static_cast<Tool>(tool);
    Q_EMIT toolChanged(tool, _currentColor);
}

void AnnotationToolbar::setColor(const QColor& color)
{
    if (!color.isValid()) return;
    _currentColor = color;
    _updateColorIndicator();
    Q_EMIT colorChanged(color);
}

void AnnotationToolbar::_pickColor()
{
    const QColor color = QColorDialog::getColor(_currentColor, this, QStringLiteral("选择批注颜色"));
    if (color.isValid()) {
        setColor(color);
    }
}

void AnnotationToolbar::_updateColorIndicator()
{
    _palette->setIcon(swatch(_currentColor));
    _palette->setToolTip(QStringLiteral("批注颜色  %1").arg(_currentColor.name()));
    for (auto* action:_palette->menu()->actions())
        if (action->isCheckable())
            action->setChecked(action->property("cgplay.annotationSwatch").value<QColor>()==_currentColor);
}

} // namespace cgplay
