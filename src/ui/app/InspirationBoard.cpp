#include "InspirationBoard.h"
#include "../viewer/FrameScope.h"
#include "../viewer/ViewerWidget.h"
#include "playback/api/IPlaybackService.h"
#include "common/MediaOutputGuard.h"

#include <QApplication>
#include <QBuffer>
#include <QDialog>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMimeData>
#include <QPainter>
#include <QPushButton>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <algorithm>
#include <array>

namespace cgplay {
namespace {

constexpr int maxCards = 36;
constexpr int maxSide = 1080;
constexpr int maxFile = 120*1024*1024;

struct Card
{
    QImage image;
    QString title,caption,path;
    QList<QColor> colors;
};

QList<QColor> paletteOf(const QImage& image)
{
    // Cluster a small display-referred sample, then skip nearly identical neighbors.
    struct Bin { int n=0,r=0,g=0,b=0; };
    std::array<Bin,4096> bins{};
    auto sample=image.scaled(180,180,Qt::KeepAspectRatio,Qt::SmoothTransformation).convertToFormat(QImage::Format_RGB32);
    for (int y=0;y<sample.height();++y) {
        const auto* row=reinterpret_cast<const QRgb*>(sample.constScanLine(y));
        for (int x=0;x<sample.width();++x) {
            const int r=qRed(row[x]),g=qGreen(row[x]),b=qBlue(row[x]);
            auto& bin=bins[(r/16)*256+(g/16)*16+b/16];
            ++bin.n;bin.r+=r;bin.g+=g;bin.b+=b;
        }
    }
    std::stable_sort(bins.begin(),bins.end(),[](auto a,auto b){return a.n>b.n;});
    QList<QColor> colors;
    // Include the strongest substantial chromatic accent, even on a mostly
    // neutral plate. A one-pixel saturated outlier is not representative.
    if (bins[0].n) {
        const auto& main=bins[0];
        colors.append(QColor(main.r/main.n,main.g/main.n,main.b/main.n));
        int best=0;
        QColor accent;
        for (const auto& bin:bins) {
            if (bin.n<std::max(3,sample.width()*sample.height()/500)) break;
            const QColor c(bin.r/bin.n,bin.g/bin.n,bin.b/bin.n);
            const int chroma=qMax(c.red(),qMax(c.green(),c.blue()))-qMin(c.red(),qMin(c.green(),c.blue()));
            const int diff=qAbs(c.red()-colors[0].red())+qAbs(c.green()-colors[0].green())+qAbs(c.blue()-colors[0].blue());
            const int score=chroma*qMin(bin.n,120);
            if (chroma>60 && diff>90 && score>best) { best=score;accent=c; }
        }
        if (accent.isValid()) colors.append(accent);
    }
    for (int threshold:{52,22,1}) for (const auto& bin:bins) {
        if (!bin.n || colors.size()==5) break;
        const QColor color(bin.r/bin.n,bin.g/bin.n,bin.b/bin.n);
        const bool close=std::any_of(colors.begin(),colors.end(),[&](const QColor& c) {
            int r=color.red()-c.red(),g=color.green()-c.green(),b=color.blue()-c.blue();
            return r*r+g*g+b*b < threshold*threshold;
        });
        if (!close) colors.append(color);
    }
    return colors;
}

QImage normalized(const QImage& source)
{
    if (source.isNull()) return {};
    auto image=source;
    image.setDevicePixelRatio(1);
    if (qMax(image.width(),image.height())>maxSide)
        image=image.scaled(maxSide,maxSide,Qt::KeepAspectRatio,Qt::SmoothTransformation);
    // Flatten alpha on a known background and strip incidental image metadata.
    QImage out(image.size(),QImage::Format_RGB32);
    out.fill(QColor("#191E25"));
    QPainter painter(&out);
    painter.drawImage(0,0,image);
    return out;
}

QImage decode(QImageReader& reader)
{
    reader.setAutoTransform(true);
    const auto format=reader.format().toLower();
    if (!QList<QByteArray>{"png","jpeg","jpg","webp","bmp","tif","tiff"}.contains(format)) return {};
    const auto size=reader.size();
    if (size.isEmpty() || qint64(size.width())*size.height()>64000000) return {};
    if (qMax(size.width(),size.height())>maxSide)
        reader.setScaledSize(size.scaled(maxSide,maxSide,Qt::KeepAspectRatio));
    return normalized(reader.read());
}

using Cards = QVector<Card>;
Cards readCards(const QStringList& input,int limit)
{
    Cards cards;
    for (const auto& name:input) {
        if (cards.size()>=limit) break;
        QFileInfo file(name);
        if (!file.isFile() || file.size()>maxFile) continue;
        if (!name.endsWith(".cgboard",Qt::CaseInsensitive)) {
            QImageReader reader(name);
            auto image=decode(reader);
            if (!image.isNull()) cards.append({image,file.fileName(),{},name,paletteOf(image)});
            continue;
        }
        QFile in(name);
        if (!in.open(QIODevice::ReadOnly)) continue;
        const auto doc=QJsonDocument::fromJson(in.read(maxFile)).object();
        if (doc.value("format").toString()!="CGPlayBoard/1") continue;
        const auto content=doc.value("cards").toArray();
        if (content.isEmpty() || content.size()>limit-cards.size()) continue;
        Cards batch;
        for (const auto& item:content) {
            const auto row=item.toObject();
            const auto data=row.value("image").toString();
            if (data.size()>8*1024*1024) break;
            QByteArray bytes=QByteArray::fromBase64(data.toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
            QBuffer buffer(&bytes);
            if (!buffer.open(QIODevice::ReadOnly)) break;
            QImageReader reader(&buffer,"PNG");
            auto image=decode(reader);
            if (image.isNull()) break;
            const auto title=QFileInfo(row.value("title").toString()).fileName().left(350);
            batch.append({image,title,row.value("note").toString().simplified().left(240),{},paletteOf(image)});
        }
        if (batch.size()==content.size()) cards+=batch;
    }
    return cards;
}

void drawContained(QPainter& painter,const QRect& target,const QImage& image)
{
    QRect dest(QPoint(),image.size().scaled(target.size(),Qt::KeepAspectRatio));
    dest.moveCenter(target.center());
    painter.drawImage(dest,image);
}

class Preview final : public QWidget
{
public:
    QImage image;
    using QWidget::QWidget;
protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(),QColor("#0B0F14"));
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        if (image.isNull()) {
            p.setPen(QColor("#BECAD6"));
            p.drawText(rect(),Qt::AlignCenter,QStringLiteral("拖入本地图片，或从播放器收集一帧"));
        } else drawContained(p,rect().adjusted(10,10,-10,-10),image);
    }
};

bool saveSheet(const Cards& cards,QIODevice* device)
{
    const int cols=qMin(3,int(cards.size())),rows=(int(cards.size())+cols-1)/cols;
    QImage image(cols*560+32,rows*434+98,QImage::Format_RGB32);
    if (image.isNull()) return false;
    image.fill(QColor("#10141A"));
    QPainter p(&image);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    auto font=p.font();font.setPixelSize(26);font.setBold(true);p.setFont(font);
    p.setPen(QColor("#EDF3F8"));
    p.drawText(34,51,QStringLiteral("灵感板    /    %1").arg(cards.size(),2,10,QChar('0')));
    p.setPen(QColor("#F19042"));
    p.drawText(image.width()-161,51,QStringLiteral("CGPlay"));
    for (int i=0;i<cards.size();++i) {
        const auto& card=cards[i];
        const auto x=32+i%cols*560,y=80+i/cols*434;
        QRect picture(x,y,528,295);
        p.fillRect(picture,QColor("#090B10"));
        drawContained(p,picture,card.image);
        for (int k=0;k<card.colors.size();++k) {
            int l=x+528*k/card.colors.size(),r=x+528*(k+1)/card.colors.size();
            p.fillRect(QRect(l,y+295,r-l,16),card.colors[k]);
        }
        font.setPixelSize(17);font.setBold(true);p.setFont(font);
        p.setPen(QColor("#E0E8EF"));
        p.drawText(x,y+344,p.fontMetrics().elidedText(QStringLiteral("%1   %2")
            .arg(i+1,2,10,QChar('0')).arg(card.title),Qt::ElideMiddle,528));
        font.setBold(false);p.setFont(font);
        p.setPen(QColor("#B6C1CF"));
        auto first=p.fontMetrics().elidedText(card.caption,Qt::ElideRight,528);
        if (first!=card.caption && !first.isEmpty()) {
            first.chop(1);
            p.drawText(x,y+375,first);
            p.drawText(x,y+400,p.fontMetrics().elidedText(card.caption.mid(first.size()),Qt::ElideRight,528));
        } else p.drawText(x,y+375,first);
    }
    p.end();
    return image.save(device,"PNG");
}

bool writeBoard(const Cards& cards,const QString& file,const QString& suffix)
{
    QSaveFile out(file);
    if (cards.isEmpty() || !file.endsWith('.'+suffix,Qt::CaseInsensitive) || !out.open(QIODevice::WriteOnly)) return false;
    if (suffix=="png") return saveSheet(cards,&out) && out.commit();
    const auto put=[&](const QByteArray& data){return out.write(data)==data.size();};
    const bool html=suffix=="html";
    if (html) {
        if (!put(R"(<!doctype html><html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src data:; style-src 'unsafe-inline'">
<title>灵感板 · CGPlay</title><style>
*{box-sizing:border-box}body{margin:auto;max-width:1760px;padding:4vw;background:#10141a;color:#ebf2f8;font:16px/1.6 system-ui,sans-serif}
header{display:flex;justify-content:space-between;align-items:center;border-bottom:1px solid #333c46;margin-bottom:26px}
header strong{color:#fc944c}main{display:grid;gap:32px;grid-template-columns:repeat(auto-fit,minmax(min(100%,360px),1fr))}
figure{margin:0;break-inside:avoid;overflow-wrap:anywhere}img{width:100%;height:auto;aspect-ratio:16/9;object-fit:contain;display:block;background:#090b10}
section{display:flex;margin-bottom:12px}span{flex:1;font:12px/28px monospace;text-align:center;color:#b7c4d3}
figcaption{white-space:pre-wrap;color:#c4ceda;margin-top:5px}@media print{body,figcaption,span{color:black;background:white}span{print-color-adjust:exact}}
</style><header><h1>灵感板</h1><strong>CGPlay</strong></header><main>)")) return false;
    } else if (!put(R"({"format":"CGPlayBoard/1","cards":[)")) return false;
    int number=0;
    for (const auto& card:cards) {
        QBuffer buffer;
        if (!buffer.open(QIODevice::WriteOnly) || !card.image.save(&buffer,html ? "JPEG" : "PNG",html ? 94 : -1)) return false;
        const auto encoded=buffer.data().toBase64();
        ++number;
        if (html) {
            QByteArray row="<figure><img alt=\""+card.title.toHtmlEscaped().toUtf8()+"\" src=\"data:image/jpeg;base64,"+encoded+"\"><section>";
            for (const auto& c:card.colors) {
                const auto hex=c.name().toUpper().toLatin1();
                row+="<span style=\"border-top:16px solid "+hex+"\">"+hex+"</span>";
            }
            row+="</section><b>"+QByteArray::number(number)+". "+card.title.toHtmlEscaped().toUtf8()+"</b><figcaption>"+
                card.caption.toHtmlEscaped().toUtf8()+"</figcaption></figure>";
            if (!put(row)) return false;
        } else {
            const QJsonObject data{{"title",card.title},{"note",card.caption},{"image",QString::fromLatin1(encoded)}};
            if ((number>1 && !put(",")) || !put(QJsonDocument(data).toJson(QJsonDocument::Compact)) || out.pos()+2>maxFile)
                return false;
        }
    }
    return put(html ? "</main></html>" : "]}") && out.commit();
}

class Board final : public QDialog
{
public:
    Board(QWidget* owner,std::function<ViewerWidget*()> source) : QDialog(owner),view(std::move(source))
    {
        setObjectName(QStringLiteral("InspirationBoard"));
        setProperty("cgplay.surfaceRole",QStringLiteral("dialog"));
        setWindowTitle(QStringLiteral("灵感板  ·  CGPlay"));
        setAcceptDrops(true);
        resize(1050,680);
        auto* layout=new QVBoxLayout(this);
        layout->setContentsMargins(16,16,16,16);layout->setSpacing(12);
        auto button=[this](QHBoxLayout* row,const char* name,const QString& text) {
            auto* b=new QPushButton(text,this);b->setMinimumHeight(34);
            b->setObjectName(QString::fromLatin1(name));b->setAutoDefault(false);
            row->addWidget(b);return b;
        };
        auto* head=new QHBoxLayout();
        layout->addLayout(head);
        grabFrame=button(head,"BoardCapture",QStringLiteral("收集当前帧"));
        grabFrame->setToolTip(QStringLiteral("采集当前显示区域和颜色。请先退出 A/B 对比。"));
        browse=button(head,"BoardImport",QStringLiteral("添加图片或灵感板…"));
        head->addStretch();
        counter=new QLabel(this);
        counter->setObjectName(QStringLiteral("BoardCount"));
        head->addWidget(counter);
        auto* body=new QHBoxLayout();
        body->setSpacing(14);layout->addLayout(body,1);
        auto* left=new QVBoxLayout();body->addLayout(left);
        list=new QListWidget(this);
        list->setObjectName(QStringLiteral("BoardCards"));
        list->setAccessibleName(QStringLiteral("素材顺序"));
        list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        list->setIconSize(QSize(92,58));
        list->setTextElideMode(Qt::ElideMiddle);
        list->setFixedWidth(272);
        list->setStyleSheet("QListWidget::item{padding:7px 6px;} QListWidget::item:selected{color:white;background:#81461F;}");
        left->addWidget(list,1);
        auto* sort=new QHBoxLayout();left->addLayout(sort);
        up=button(sort,"BoardUp",QStringLiteral("上移"));
        down=button(sort,"BoardDown",QStringLiteral("下移"));
        remove=button(sort,"BoardDelete",QStringLiteral("移除"));
        undo=button(sort,"BoardRestore",QStringLiteral("撤回"));
        undo->setToolTip(QStringLiteral("恢复上一次移除的图片"));
        auto* right=new QVBoxLayout();
        body->addLayout(right,1);
        title=new QLabel(this);
        title->setObjectName(QStringLiteral("BoardTitle"));
        title->setTextFormat(Qt::PlainText);
        title->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        title->setMinimumHeight(26);
        auto f=title->font();f.setBold(true);title->setFont(f);
        right->addWidget(title);
        preview=new Preview(this);
        preview->setObjectName(QStringLiteral("BoardPreview"));
        preview->setMinimumSize(330,190);
        right->addWidget(preview,1);
        auto* strip=new QHBoxLayout();
        right->addLayout(strip);
        for (int i=0;i<5;++i) {
            auto* cell=new QLineEdit(this);
            cell->setObjectName(QStringLiteral("BoardColor%1").arg(i));
            cell->setAccessibleName(QStringLiteral("画面代表色 %1").arg(i+1));
            cell->setToolTip(QStringLiteral("选择并复制色值"));
            cell->setReadOnly(true);cell->setAlignment(Qt::AlignCenter);
            cell->setMinimumHeight(45);
            cell->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
            strip->addWidget(cell,1);
            swatches.append(cell);
        }
        note=new QLineEdit(this);
        note->setObjectName(QStringLiteral("BoardCaption"));
        note->setMinimumHeight(34);note->setMaxLength(240);
        note->setPlaceholderText(QStringLiteral("记录构图、用色或想法…"));
        note->setAccessibleName(QStringLiteral("素材说明"));
        right->addWidget(note);
        auto* footer=new QHBoxLayout();
        layout->addLayout(footer);
        message=new QLabel(this);message->setTextFormat(Qt::PlainText);
        message->setObjectName(QStringLiteral("BoardStatus"));
        message->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        footer->addWidget(message,1);
        auto* save=button(footer,"BoardSave",QStringLiteral("保存灵感板…"));
        auto* png=button(footer,"BoardPng",QStringLiteral("导出拼图…"));
        auto* html=button(footer,"BoardHtml",QStringLiteral("离线网页…"));
        exports={save,png,html};
        save->setToolTip(QStringLiteral("保存为可重新打开的 .cgboard 文件，包含图片和说明"));
        png->setToolTip(QStringLiteral("将卡片排版为 PNG。过长的说明会省略。"));
        html->setToolTip(QStringLiteral("导出带完整说明、图片及色值的独立 HTML，不引用本机路径"));
        connect(save,&QPushButton::clicked,this,[this]{ write("cgboard"); });
        connect(png,&QPushButton::clicked,this,[this]{ write("png"); });
        connect(html,&QPushButton::clicked,this,[this]{ write("html"); });
        connect(browse,&QPushButton::clicked,this,[this]{
            const auto paths=background() ? property("automationImages").toStringList() :
                QFileDialog::getOpenFileNames(this,QStringLiteral("添加图片或已保存的灵感板"),{},
                    QStringLiteral("灵感素材 (*.cgboard *.jpg *.jpeg *.png *.webp *.tif *.tiff *.bmp)"));
            if (!paths.isEmpty()) appendFiles(paths);
        });
        connect(grabFrame,&QPushButton::clicked,this,[this]{
            if (busy || cards.size()>=maxCards) return;
            auto* viewer=view();
            auto image=normalized(captureVisiblePicture(viewer));
            if (image.isNull()) { status(QStringLiteral("请先打开画面，等待显示完成并退出 A/B 对比"));return; }
            const auto path=viewer->playbackService()->currentPath();
            const auto caption=QFileInfo(path).fileName()+QStringLiteral("    ·    ")+displayedFrameLabel(viewer);
            cards.append({image,caption,{},path,paletteOf(image)});
            rebuild(int(cards.size())-1);
            edited();
        });
        connect(note,&QLineEdit::textChanged,this,[this](const QString& text){
            const int i=list->currentRow();
            if (i>=0 && i<cards.size() && cards[i].caption!=text) { cards[i].caption=text;edited(); }
        });
        connect(list,&QListWidget::currentRowChanged,this,[this]{ select(); });
        connect(up,&QPushButton::clicked,this,[this]{ reorder(-1); });
        connect(down,&QPushButton::clicked,this,[this]{ reorder(1); });
        connect(remove,&QPushButton::clicked,this,[this]{
            const int i=list->currentRow();
            if (i<0 || i>=cards.size()) return;
            last=i;removed=cards.takeAt(i);
            rebuild(qMin(i,int(cards.size())-1));edited();
        });
        connect(undo,&QPushButton::clicked,this,[this]{
            if (last<0 || cards.size()>=maxCards) return;
            const auto i=qMin(last,int(cards.size()));
            cards.insert(i,removed);last=-1;removed=Card{};
            rebuild(i);edited();
        });
        status(QStringLiteral("无需打开视频。添加图片即可开始，退出前请保存。"));
        select();
    }

protected:
    void dragEnterEvent(QDragEnterEvent* event) override
    {
        if (event->mimeData()->hasUrls() && !busy) event->acceptProposedAction();
    }
    void dropEvent(QDropEvent* event) override
    {
        QStringList files;
        for (const auto& url:event->mimeData()->urls()) if (url.isLocalFile()) files.append(url.toLocalFile());
        if (!files.isEmpty() && !busy) { appendFiles(files);event->acceptProposedAction(); }
    }

private:
    static bool background() { return qApp->property("cgplay.automationBackground").toBool(); }
    void edited() { status(QStringLiteral("更改保留在本次运行中，退出前请保存灵感板。")); }
    void status(const QString& text) { message->setText(text);message->setToolTip(text.toHtmlEscaped()); }
    void reorder(int d)
    {
        const int row=list->currentRow();
        if (row<0 || row+d<0 || row+d>=cards.size()) return;
        cards.swapItemsAt(row,row+d);
        rebuild(row+d);edited();
    }
    void rebuild(int row)
    {
        {
            const QSignalBlocker blocked(list);
            list->clear();
            for (int i=0;i<cards.size();++i) {
                const auto& card=cards[i];
                const auto thumb=card.image.scaled(92,58,Qt::KeepAspectRatio,Qt::SmoothTransformation);
                auto* item=new QListWidgetItem(QIcon(QPixmap::fromImage(thumb)),
                    QStringLiteral("%1   %2").arg(i+1,2,10,QChar('0')).arg(card.title),list);
                item->setToolTip(card.title.toHtmlEscaped());
            }
            list->setCurrentRow(row);
        }
        select();
    }
    void select()
    {
        const int i=list->currentRow();
        const bool selected=i>=0 && i<cards.size();
        const Card card=selected ? cards[i] : Card{};
        title->setText(selected ? card.title : QStringLiteral("灵感板"));
        title->setToolTip(card.title.toHtmlEscaped());
        preview->image=card.image;preview->update();
        counter->setText(QStringLiteral("%1 / %2 张").arg(cards.size()).arg(maxCards));
        up->setEnabled(!busy && selected && i>0);
        down->setEnabled(!busy && selected && i<cards.size()-1);
        remove->setEnabled(!busy && selected);
        undo->setEnabled(!busy && last>=0 && cards.size()<maxCards);
        browse->setEnabled(!busy && cards.size()<maxCards);
        grabFrame->setEnabled(browse->isEnabled());
        for (auto* b:exports) b->setEnabled(!busy && !cards.isEmpty());
        for (int k=0;k<swatches.size();++k) {
            auto* cell=swatches[k];
            const auto color=card.colors.value(k);
            cell->setVisible(color.isValid());
            if (!color.isValid()) continue;
            cell->setStyleSheet(QStringLiteral("QLineEdit {border:none;border-top:16px solid %1;padding:3px;}").arg(color.name()));
            cell->setText(color.name().toUpper());
        }
        const QSignalBlocker block(note);
        if (note->text()!=card.caption) note->setText(card.caption);
        note->setEnabled(selected && !busy);
    }
    void appendFiles(const QStringList& files)
    {
        if (busy || files.isEmpty() || cards.size()>=maxCards) return;
        const int limit=maxCards-int(cards.size());
        busy=true;select();
        status(QStringLiteral("正在读取图片与配色…"));
        auto* watcher=new QFutureWatcher<Cards>(this);
        connect(watcher,&QFutureWatcher<Cards>::finished,this,[this,watcher]{
            watcher->deleteLater();
            busy=false;
            const auto rows=watcher->result();
            const auto first=cards.size();
            cards+=rows;
            if (!rows.isEmpty()) {
                rebuild(int(first));status(QStringLiteral("已添加 %1 张。退出前请保存灵感板。").arg(rows.size()));
            } else {
                select();
                status(QStringLiteral("未载入，请检查文件格式、大小及剩余卡位。"));
            }
        });
        watcher->setFuture(QtConcurrent::run([files=files.mid(0,maxCards),limit]{ return readCards(files,limit); }));
    }
    void write(const QString& format)
    {
        if (busy || cards.isEmpty()) return;
        auto path=background() ? property("automationOutput").toString() :
            QFileDialog::getSaveFileName(this,QStringLiteral("保存灵感板"),QStringLiteral("灵感板.")+format,
                QStringLiteral("%1 (*.%2)").arg(format.toUpper(),format));
        if (path.isEmpty()) return;
        MediaOutputGuard guard(path);
        auto* viewer=view();
        if ((viewer && viewer->playbackService() && guard.matches(viewer->playbackService()->currentPath())) ||
            std::any_of(cards.begin(),cards.end(),[&](const auto& card){return guard.matches(card.path);})) {
            status(QStringLiteral("请另选保存位置，以免覆盖原素材"));return;
        }
        busy=true;select();
        status(QStringLiteral("正在导出…"));
        auto* watcher=new QFutureWatcher<bool>(this);
        connect(watcher,&QFutureWatcher<bool>::finished,this,[this,watcher,path] {
            watcher->deleteLater();busy=false;select();
            status(watcher->result() ? QStringLiteral("已保存    ·    ")+QFileInfo(path).fileName()
                : QStringLiteral("未保存，请检查后缀、大小和写入权限"));
        });
        watcher->setFuture(QtConcurrent::run([snapshot=cards,path,format]{return writeBoard(snapshot,path,format);}));
    }
    std::function<ViewerWidget*()> view;
    Cards cards;
    Card removed;
    int last=-1;
    bool busy=false;
    QListWidget* list;
    Preview* preview;
    QLabel *title,*counter,*message;
    QLineEdit* note;
    QList<QLineEdit*> swatches;
    QList<QPushButton*> exports;
    QPushButton *grabFrame,*browse,*up,*down,*remove,*undo;
};

} // namespace

void openInspirationBoard(QWidget* owner,std::function<ViewerWidget*()> currentView)
{
    auto* dlg=dynamic_cast<Board*>(owner->findChild<QDialog*>(QStringLiteral("InspirationBoard")));
    if (!dlg) dlg=new Board(owner,std::move(currentView));
    const bool hidden=qApp->property("cgplay.automationBackground").toBool();
    if (hidden) {
        dlg->setAttribute(Qt::WA_DontShowOnScreen);
        dlg->setAttribute(Qt::WA_ShowWithoutActivating);
    }
    dlg->show();
    if (!hidden) { dlg->raise();dlg->activateWindow(); }
}

} // namespace cgplay
