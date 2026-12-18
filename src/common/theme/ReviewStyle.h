#pragma once
// Shared by the player and the loadable annotation widgets. Keep the primitives
// independent of MainWindow and the renderer, including for offscreen probes.
#include <QApplication>
#include <QComboBox>
#include <QIcon>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QVariant>

namespace cgplay::review {
inline bool studio()
{
    const auto mode = qApp ? qApp->property("cgplay.themeMode").toString() : QString();
    return mode.isEmpty() || mode == QStringLiteral("dark");
}
inline QColor token(const char* name, const char* fallback)
{
    const QColor c(qApp ? qApp->property(name).toString() : QString());
    return !studio() && c.isValid() ? c : QColor(fallback);
}
inline QColor panel() { return token("cgplay.panelColor", "#1b1e22"); }
inline QColor bar() { return token("cgplay.toolbarColor", "#191c20"); }
inline QColor track() { return token("cgplay.timelineColor", "#181b1f"); }
inline QColor inset() { return token("cgplay.timelineColor", "#14171b"); }
inline QColor text() { return token("cgplay.textColor", "#edf0f5"); }
inline QColor secondary() { return token("cgplay.textSecondaryColor", "#b5bdc8"); }
inline QColor border() { return token("cgplay.borderColor", "#34383f"); }
inline QColor accent() { return token("cgplay.accentColor", "#ff9849"); }
inline QColor mix(const QColor& a, const QColor& b, int percent)
{
    auto m = [percent](int x, int y) { return (x * (100-percent) + y * percent) / 100; };
    return QColor(m(a.red(),b.red()),m(a.green(),b.green()),m(a.blue(),b.blue()));
}
inline QColor active() { return studio() ? QColor("#322a24") : mix(panel(), accent(), 17); }
inline QColor hover() { return mix(panel(), text(), 7); }
inline QColor onAccent() { return accent().lightness() > 125 ? QColor("#211a15") : QColor(Qt::white); }
inline QFont font(int pixels, QFont::Weight weight=QFont::Normal, bool mono=false)
{
    QFont f = QApplication::font();
    f.setFamilies(mono ? QStringList{"Cascadia Mono","Consolas","Microsoft YaHei UI"}
                       : QStringList{"Segoe UI","Microsoft YaHei UI","Noto Sans SC"});
    f.setPixelSize(pixels); f.setWeight(weight);
    return f;
}
inline QString flatButtons(int size=14)
{
    return QStringLiteral(
        "QToolButton,QPushButton{background:transparent;color:%1;border:none;border-radius:5px;"
        "padding:0px;font-size:%2px;} QToolButton:hover,QPushButton:hover{background:%3;color:%4;}"
        "QToolButton:checked,QPushButton:checked{background:%5;color:%6;}"
        "QToolButton::menu-indicator,QPushButton::menu-indicator{image:none;width:0px;}"
        "QToolButton:disabled,QPushButton:disabled{color:%7;}")
        .arg(secondary().name()).arg(size).arg(hover().name(), text().name(),
             active().name(), accent().name(), mix(panel(),text(),40).name());
}

enum class Glyph {
    Left, Right, Focus, Expand, Close, Add, Folder, Search, More, Filter, Sort, Down,
    Eye, HideEye, Send, Reply, Loop, Monitor, Layers, Speaker, Muted, Play, Pause,
    Prev, Next, SkipBack, SkipNext, Select, Pen, Arrow, Box, Oval, Text, Pin, Edit, Fit,
    Check, Clock, Ring, Exposure, Settings
};

inline void draw(QPainter& p, Glyph g, const QRectF& area, const QColor& color)
{
    p.save(); p.setRenderHint(QPainter::Antialiasing);
    p.translate(area.topLeft()); p.scale(area.width()/24.,area.height()/24.);
    p.setPen(QPen(color,1.72,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    auto line=[&](qreal a,qreal b,qreal c,qreal d){p.drawLine(QPointF(a,b),QPointF(c,d));};
    auto poly=[&](std::initializer_list<QPointF> pts){QPolygonF path;for(auto v:pts)path<<v;p.drawPolyline(path);};
    auto dot=[&](qreal x,qreal y,qreal r){p.setPen(Qt::NoPen);p.setBrush(color);p.drawEllipse(QPointF(x,y),r,r);};
    switch(g) {
    case Glyph::Left: case Glyph::Right: {
        const int x=g==Glyph::Left?9:15;
        p.drawRoundedRect(QRectF(3,4,18,16),1.5,1.5);line(x,4,x,20);
        auto fill=color;fill.setAlpha(130);p.fillRect(QRectF(x==9?4:16,5,4,14),fill);break;
    }
    case Glyph::Focus: case Glyph::Expand: case Glyph::Fit:
        for(int i=0;i<4;++i) {
            poly({{3.5,9},{3.5,3.5},{9,3.5}});p.translate(24,0);p.rotate(90);
        }
        if(g==Glyph::Focus){line(9,12,15,12);line(12,9,12,15);}
        if(g==Glyph::Fit)p.drawRect(QRectF(7,8,10,8));
        break;
    case Glyph::Close:line(5,5,19,19);line(5,19,19,5);break;
    case Glyph::Add:line(4,12,20,12);line(12,4,12,20);break;
    case Glyph::Folder:poly({{3,5},{9,5},{12,8},{21,8},{21,19},{3,19},{3,5}});break;
    case Glyph::Search:p.drawEllipse(QRectF(3,3,14,14));line(15,15,21,21);break;
    case Glyph::More:for(int x:{5,12,19})dot(x,12,1.6);break;
    case Glyph::Filter:line(3,6,21,6);line(6,12,18,12);line(9,18,15,18);break;
    case Glyph::Sort:line(3,6,12,6);line(3,11,10,11);line(3,16,7,16);line(17,4,17,20);poly({{13,16},{17,20},{21,16}});break;
    case Glyph::Down:poly({{5,9},{12,16},{19,9}});break;
    case Glyph::Eye: case Glyph::HideEye: {
        QPainterPath a; a.moveTo(2,12);a.cubicTo(8,2,16,2,22,12);a.cubicTo(16,22,8,22,2,12);
        p.drawPath(a);p.drawEllipse(QRectF(9,9,6,6));if(g==Glyph::HideEye)line(3,3,21,21);break;
    }
    case Glyph::Send:poly({{3,3.5},{21,12},{3,20.5},{6,12},{3,3.5}});line(6,12,21,12);break;
    case Glyph::Reply:{QPainterPath a; a.moveTo(10,5);a.lineTo(3,11);a.lineTo(10,17);a.lineTo(10,13);a.quadTo(18,13,21,19);a.quadTo(20,8,10,8.5);a.closeSubpath();p.drawPath(a);break;}
    case Glyph::Loop:for(int i=0;i<2;++i){QPainterPath a;a.moveTo(3,11);a.quadTo(2.5,6,6,6);a.lineTo(20,6);p.drawPath(a);poly({{17,3},{20,6},{17,9}});p.translate(24,24);p.rotate(180);}break;
    case Glyph::Monitor:p.drawRoundedRect(QRectF(3,4,18,13),1.5,1.5);line(12,17,12,20);line(8,20,16,20);break;
    case Glyph::Layers:poly({{3,7},{12,3},{21,7},{12,11},{3,7}});poly({{3,12},{12,16},{21,12}});poly({{3,17},{12,21},{21,17}});break;
    case Glyph::Speaker: case Glyph::Muted:
        poly({{3,9},{7,9},{12,5},{12,19},{7,15},{3,15},{3,9}});
        if(g==Glyph::Muted){line(16,9,21,15);line(16,15,21,9);}
        else {p.drawArc(QRectF(6,6,12,12),-42*16,84*16);p.drawArc(QRectF(2,2,20,20),-42*16,84*16);}break;
    case Glyph::Play:p.setBrush(color);p.drawPolygon(QPolygonF{{7,5},{19,12},{7,19}});break;
    case Glyph::Pause:p.fillRect(QRectF(6,4,4,16),color);p.fillRect(QRectF(14,4,4,16),color);break;
    case Glyph::Prev: case Glyph::Next: case Glyph::SkipBack: case Glyph::SkipNext:{
        const bool skip=g==Glyph::SkipBack||g==Glyph::SkipNext;
        if(g==Glyph::Prev||g==Glyph::SkipBack){p.translate(24,0);p.scale(-1,1);}
        if(skip){line(19,5,19,19);poly({{5,5},{15,12},{5,19},{5,5}});}
        else poly({{7,5},{17,12},{7,19},{7,5}});break;
    }
    case Glyph::Select:poly({{4,3},{20,13.5},{12,14},{8,21},{4,3}});line(12,14,17,21);break;
    case Glyph::Edit:case Glyph::Pen:poly({{4,16},{17,3},{21,7},{8,20},{3,21},{4,16}});line(14,6,18,10);break;
    case Glyph::Arrow:line(4,20,20,4);poly({{8,4},{20,4},{20,16}});break;
    case Glyph::Box:p.drawRoundedRect(QRectF(4,4.5,16,15),1,1);break;
    case Glyph::Oval:p.drawEllipse(QRectF(3,4,18,16));break;
    case Glyph::Text:poly({{4,7},{4,4},{20,4},{20,7}});line(12,4,12,20);line(8,20,16,20);break;
    case Glyph::Pin:case Glyph::Ring:case Glyph::Check:case Glyph::Clock:case Glyph::Exposure:
        p.drawEllipse(QRectF(3,3,18,18));
        if(g==Glyph::Pin)dot(12,12,3);
        if(g==Glyph::Check)poly({{8,12},{11,15},{16.5,9}});
        if(g==Glyph::Clock)poly({{12,7},{12,12},{16,14}});
        if(g==Glyph::Exposure){p.setBrush(color);p.drawPie(QRectF(3,3,18,18),90*16,180*16);}
        break;
    case Glyph::Settings:p.drawEllipse(QRectF(5,5,14,14));p.drawEllipse(QRectF(9,9,6,6));for(int i=0;i<8;++i){line(12,3,12,5);p.translate(12,12);p.rotate(45);p.translate(-12,-12);}break;
    }
    p.restore();
}

inline QIcon icon(Glyph g, QColor color=QColor(), int pixels=20)
{
    QIcon result;
    for(auto state:{QIcon::Off,QIcon::On}) {
        QPixmap pix(pixels*2,pixels*2);pix.setDevicePixelRatio(2.);pix.fill(Qt::transparent);
        QPainter p(&pix);draw(p,g,QRectF(0,0,pixels,pixels),color.isValid()?color:(state==QIcon::On?accent():secondary()));p.end();
        result.addPixmap(pix,QIcon::Normal,state);
    }
    return result;
}
// The flat theme removes the platform bevel and its arrow. Paint a matching
// indicator, retaining QComboBox popup, keyboard and accessibility behavior.
class ComboBox final : public QComboBox
{
public:
    using QComboBox::QComboBox;
protected:
    void paintEvent(QPaintEvent* event) override
    {
        QComboBox::paintEvent(event);
        QPainter p(this);
        draw(p, Glyph::Down, QRectF(width()-18, (height()-14)*.5, 14, 14),
             underMouse() ? text() : secondary());
    }
};
} // namespace cgplay::review
