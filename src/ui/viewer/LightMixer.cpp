#include "LightMixer.h"
#include "ReviewInspector.h"
#include "ocio/ColorTransformSnapshot.h"

#include <tlRender/Timeline/Player.h>
#include <tlRender/Timeline/Timeline.h>
#include <ftk/Core/Image.h>
#ifdef CGPLAY_OCIO_ENABLED
#include <OpenColorIO/OpenColorIO.h>
#endif

#include <QApplication>
#include <QCheckBox>
#include <QFileDialog>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSlider>
#include <QSet>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <qfloat16.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <stdexcept>

namespace cgplay {
namespace {

struct Plane
{
    QSize size;
    std::vector<float> rgb;
};
struct Preview
{
    QImage image;
    QString error;
    int count = 0;
    double peak = 0.;
};

struct MixSource
{
    std::shared_ptr<tl::Timeline> timeline;
    OTIO_NS::RationalTime time;
    ColorTransformSnapshot transform;
    std::atomic_bool stopped{false};
    // One job at a time owns the following cache. Full-resolution source
    // planes are released as soon as the bounded float proxy is ready.
    std::map<int,Plane> planes;
    qint64 bytes = 0;
    QSize nativeSize;
    float pixelAspect = 1.f;
#ifdef CGPLAY_OCIO_ENABLED
    OCIO_NAMESPACE::ConstCPUProcessorRcPtr processor;
#endif

    const Plane& read(int index)
    {
        auto found = planes.find(index);
        if (found != planes.end()) return found->second;
        auto request = timeline->getVideo(time, {{"Layer",std::to_string(index)}});
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (request.future.wait_for(std::chrono::milliseconds(35)) == std::future_status::timeout) {
            if (stopped || std::chrono::steady_clock::now() > limit) {
                timeline->cancelRequests({request.id});
                throw std::runtime_error("读取图层超时，请减少勾选的灯光层");
            }
        }
        const auto frame = request.future.get();
        if (frame.layers.size() != 1 || !frame.layers[0].image || frame.layers[0].imageB)
            throw std::runtime_error("当前帧未提供独立图层，请选择可用的 EXR 帧");
        const auto& image = frame.layers[0].image;
        const auto& info = image->getInfo();
        const int w = info.size.w, h = info.size.h;
        const int channels = ftk::getChannelCount(info.type);
        const bool half = info.type == ftk::ImageType::RGB_F16 ||
            info.type == ftk::ImageType::RGBA_F16 || info.type == ftk::ImageType::RGB_F16_P;
        const bool planar = info.type == ftk::ImageType::RGB_F16_P;
        if ((!half && info.type != ftk::ImageType::RGB_F32 && info.type != ftk::ImageType::RGBA_F32) ||
            !image->getData() || w < 1 || h < 1 || channels < 3 ||
            image->getByteCount() != size_t(w)*size_t(h)*channels*(half ? 2 : 4))
            throw std::runtime_error("仅可混合有效的浮点 RGB 或 RGBA 图层");
        if (nativeSize.isEmpty()) { nativeSize = QSize(w,h); pixelAspect = info.pixelAspectRatio; }
        if (nativeSize != QSize(w,h) || std::abs(info.pixelAspectRatio - pixelAspect) > .0001f)
            throw std::runtime_error("勾选的图层尺寸或像素比例不一致");
        Plane plane;
        plane.size = w > 960 || h > 600 ? nativeSize.scaled(960,600,Qt::KeepAspectRatio) : nativeSize;
        if (plane.size.isEmpty()) throw std::runtime_error("图层尺寸无效");
        const int width = plane.size.width(), height = plane.size.height();
        const qint64 required = qint64(width)*height*3*sizeof(float);
        // Do not grow retained proxies with every layer in a large light rig.
        while (bytes + required > 96*1024*1024 && !planes.empty()) {
            bytes -= qint64(planes.begin()->second.rgb.size())*sizeof(float);
            planes.erase(planes.begin());
        }
        plane.rgb.resize(size_t(width)*height*3);
        auto* dest = plane.rgb.data();
        for (int y = 0; y < height; ++y) {
            if (stopped) throw std::runtime_error("已取消");
            const int sourceY = int((qint64(2*y+1)*h)/(2*height));
            const int sy = info.layout.mirror.y ? sourceY : h-1-sourceY;
            for (int x = 0; x < width; ++x) {
                const int sourceX = int((qint64(2*x+1)*w)/(2*width));
                const size_t pixel = size_t(sy)*w + (info.layout.mirror.x ? w-1-sourceX : sourceX);
                for (int c = 0; c < 3; ++c) {
                    const auto i = planar ? size_t(c)*w*h + pixel : pixel*channels + c;
                    float value;
                    if (half) {
                        qfloat16 v;
                        std::memcpy(&v, image->getData()+i*2, 2);
                        value = float(v);
                    } else std::memcpy(&value, image->getData()+i*4, 4);
                    *dest++ = std::isfinite(value) ? value : 0.f;
                }
            }
        }
        bytes += required;
        return planes.emplace(index,std::move(plane)).first->second;
    }

    Preview render(const QVector<QPair<int,float>>& gains)
    {
        Preview out;
        try {
            Plane sum;
            for (const auto& [index, gain] : gains) {
                if (stopped) return {};
                const auto& plane = read(index);
                if (sum.rgb.empty()) { sum.size=plane.size;sum.rgb.resize(plane.rgb.size(),0.f); }
                for (size_t i=0;i<plane.rgb.size();++i) sum.rgb[i] += plane.rgb[i] * gain;
                ++out.count;
            }
            if (!out.count) { out.error=QStringLiteral("勾选至少一层灯光，或点独显查看单层");return out; }
            out.peak = *std::max_element(sum.rgb.begin(),sum.rgb.end());
            const auto exposure = std::exp2(transform.exposure);
            for (float& v : sum.rgb) {
                v *= exposure;
                if (transform.gamma != 1.f) v = std::pow(std::max(0.f,v),1.f/transform.gamma);
            }
#ifdef CGPLAY_OCIO_ENABLED
            if (transform.enabled) {
                namespace OCIO = OCIO_NAMESPACE;
                if (!processor) {
                    auto cfg = OCIO::Config::CreateFromFile(transform.configPath.toStdString().c_str());
                    processor = cfg->getProcessor(transform.input.toStdString().c_str(),transform.display.toStdString().c_str(),
                        transform.view.toStdString().c_str(),OCIO::TRANSFORM_DIR_FORWARD)->getDefaultCPUProcessor();
                }
                OCIO::PackedImageDesc desc(sum.rgb.data(),sum.size.width(),sum.size.height(),3);
                processor->apply(desc);
            }
#endif
            out.image = QImage(sum.size,QImage::Format_RGB32);
            auto toByte = [](float v){ return std::isfinite(v) ? qRound(255.f*std::clamp(v,0.f,1.f)) : 0; };
            const auto* input = sum.rgb.data();
            for (int y=0;y<sum.size.height();++y) {
                auto* row = reinterpret_cast<QRgb*>(out.image.scanLine(y));
                for (int x=0;x<sum.size.width();++x, input+=3)
                    row[x]=qRgb(toByte(input[0]),toByte(input[1]),toByte(input[2]));
            }
            if (std::isfinite(pixelAspect) && pixelAspect > 0.f && pixelAspect != 1.f) {
                const float aspect = sum.size.width()*pixelAspect/sum.size.height();
                const auto shape = QSize(qBound(1,qRound(1000*std::min(aspect,100.f)),100000),1000)
                    .scaled(sum.size,Qt::KeepAspectRatio);
                out.image=out.image.scaled(shape,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
            }
        } catch (const std::exception& e) {
            out.error=QStringLiteral("无法预览    ·    ") + QString::fromUtf8(e.what()).left(240);
        } catch (...) { out.error=QStringLiteral("无法预览所选图层"); }
        return out;
    }
};

class MixCanvas final : public QWidget
{
public:
    using QWidget::QWidget;
    QImage picture, reference;
    int split = 50;
    bool compare = false;
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(),QColor("#0C0F12"));
        if (picture.isNull()) return;
        QRect fit(QPoint(),picture.size().scaled(size(),Qt::KeepAspectRatio));
        fit.moveCenter(rect().center());
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawImage(fit,picture);
        if (!compare || reference.isNull() || reference.size()!=picture.size()) return;
        const int x = fit.x()+fit.width()*split/100;
        p.setClipRect(QRect(fit.topLeft(),QSize(x-fit.x(),fit.height())));
        p.drawImage(fit,reference);
        p.setClipping(false);
        p.setPen(QPen(QColor("#FF9540"),2));
        p.drawLine(x,fit.top(),x,fit.bottom());
        auto badge=[&](int left,const QString& text) {
            QRect box(left,fit.top()+10,82,24);
            p.fillRect(box,QColor(9,13,16,215));
            p.setPen(QColor("#EFF4F9"));
            p.drawText(box,Qt::AlignCenter,text);
        };
        if (x-fit.x()>100) badge(fit.x()+10,QStringLiteral("A  已固定"));
        if (fit.right()-x>100) badge(fit.right()-92,QStringLiteral("B  当前"));
    }
};

class Mixer final : public QDialog
{
public:
    Mixer(QWidget* parent, const std::shared_ptr<tl::Player>& player,
        const QVector<ReviewLayer>& layers, const ColorTransformSnapshot& transform, int frame)
        : QDialog(parent), source(std::make_shared<MixSource>())
    {
        source->timeline=player->getTimeline();
        source->time=player->getCurrentTime();
        source->transform=transform;
        setObjectName(QStringLiteral("LightMixer"));
        setWindowTitle(QStringLiteral("灯光混合台    ·    第 %1 帧").arg(frame));
        resize(1024,600);
        auto* layout=new QVBoxLayout(this);
        layout->setContentsMargins(16,16,16,16);layout->setSpacing(12);
        auto* heading = new QLabel(this);
        heading->setTextFormat(Qt::PlainText);
        heading->setWordWrap(true);
        heading->setText(QStringLiteral("线性相加    /    第 %1 帧    /    %2").arg(frame)
            .arg(transform.enabled ? transform.input + QStringLiteral("  →  ") + transform.display + QStringLiteral("  ·  ") + transform.view
                                   : QStringLiteral("原始显示")));
        layout->addWidget(heading);
        auto* body = new QHBoxLayout();
        layout->addLayout(body,1);
        image = new MixCanvas(this);
        image->setMinimumSize(260,160);
        image->setObjectName(QStringLiteral("LightPreview"));
        image->setAccessibleName(QStringLiteral("灯光混合结果"));
        body->addWidget(image,1);
        auto* controls=new QVBoxLayout();
        body->addLayout(controls);
        auto* scroll = new QScrollArea(this);
        scroll->setWidgetResizable(true);scroll->setFixedWidth(338);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        auto* host = new QWidget(scroll);
        auto* list = new QVBoxLayout(host);
        list->setContentsMargins(8,10,8,10);
        scroll->setWidget(host);
        controls->addWidget(scroll,1);
        const bool lights=std::any_of(layers.cbegin(),layers.cend(),[](const ReviewLayer& l){return l.mixable && l.light;});
        for (const auto& l : layers) if (l.mixable) {
            auto* row=new QHBoxLayout();
            auto* check = new QCheckBox(host);
            check->setObjectName(QStringLiteral("MixLayer%1").arg(l.index));
            check->setText(check->fontMetrics().elidedText(l.name,Qt::ElideMiddle,108).replace('&',"&&"));
            check->setToolTip(l.name.toHtmlEscaped());
            check->setAccessibleName(l.name);
            const bool initial = lights ? l.light : items.empty();
            check->setChecked(initial);
            row->addWidget(check,1);
            auto* ev = new QDoubleSpinBox(host);
            ev->setObjectName(QStringLiteral("MixEV%1").arg(l.index));
            ev->setAccessibleName(l.name + QStringLiteral(" 曝光补偿"));
            ev->setRange(-12.,12.);ev->setSingleStep(.25);ev->setDecimals(2);
            ev->setSuffix(QStringLiteral(" EV"));ev->setKeyboardTracking(false);
            ev->setFixedWidth(104);ev->setMinimumHeight(32);
            row->addWidget(ev);
            auto* solo=new QPushButton(QStringLiteral("独显"),host);
            solo->setObjectName(QStringLiteral("MixSolo%1").arg(l.index));
            solo->setAccessibleName(l.name + QStringLiteral(" 独显"));
            solo->setCheckable(true);solo->setAutoDefault(false);solo->setFixedSize(65,32);
            solo->setStyleSheet(QStringLiteral("QPushButton:checked{background:#81461f;color:#fff;border:1px solid #cd773d;}"));
            connect(solo,&QPushButton::toggled,solo,[solo](bool selected){
                solo->setText(selected ? QStringLiteral("独显中") : QStringLiteral("独显"));
            });
            row->addWidget(solo);
            items.push_back({l.index,initial,check,ev,solo});
            list->addLayout(row);
            connect(check,&QCheckBox::toggled,this,[this]{ schedule(); });
            connect(ev,&QDoubleSpinBox::valueChanged,this,[this]{ schedule(); });
            connect(solo,&QPushButton::clicked,this,[this,solo]{
                for (auto& item : items) if (item.solo != solo) item.solo->setChecked(false);
                schedule();
            });
        }
        list->addStretch();
        auto* reset = new QPushButton(QStringLiteral("恢复默认灯光组合"),this);
        reset->setObjectName(QStringLiteral("MixReset"));reset->setMinimumHeight(34);reset->setAutoDefault(false);
        controls->addWidget(reset);
        connect(reset,&QPushButton::clicked,this,[this] {
            for (auto& item : items) {
                item.check->setChecked(item.initial);item.ev->setValue(0); item.solo->setChecked(false);
            }
            schedule();
        });
        auto group = [&](const char* id, const QString& label, QHBoxLayout* row) {
            auto* button = new QPushButton(label,this);
            button->setObjectName(QString::fromLatin1(id));
            button->setMinimumHeight(32);
            button->setAutoDefault(false);
            row->addWidget(button);
            return button;
        };
        auto* compare = new QHBoxLayout();
        controls->addLayout(compare);
        pin = group("MixPin",QStringLiteral("固定为 A"),compare);
        toggle = group("MixCompare",QStringLiteral("划像对比"),compare);
        toggle->setCheckable(true);
        toggle->setStyleSheet(QStringLiteral("QPushButton:checked{background:#81461f;color:#fff;border:1px solid #cd773d;}"));
        toggle->setEnabled(false);
        position = new QSlider(Qt::Horizontal,this);
        position->setObjectName(QStringLiteral("MixWipe"));
        position->setAccessibleName(QStringLiteral("灯光对比的划像位置"));
        position->setRange(0,100);
        position->setValue(50);
        position->setEnabled(false);
        compare->addWidget(position,1);
        connect(pin,&QPushButton::clicked,this,[this] {
            image->reference=image->picture;
            toggle->setEnabled(true);
            position->setValue(50);
            toggle->setChecked(true);
            image->update();
        });
        connect(toggle,&QPushButton::toggled,this,[this](bool checked){
            image->compare=checked;
            toggle->setText(checked ? QStringLiteral("结束对比") : QStringLiteral("划像对比"));
            position->setEnabled(checked);
            image->update();
        });
        connect(position,&QSlider::valueChanged,this,[this](int value){ image->split=value;image->update(); });
        auto* actions = new QHBoxLayout();
        controls->addLayout(actions);
        auto* read=group("MixLoad",QStringLiteral("载入配方…"),actions);
        auto* save=group("MixSave",QStringLiteral("保存配方…"),actions);
        exportPng=group("MixExport",QStringLiteral("导出预览…"),actions);
        exportPng->setToolTip(QStringLiteral("保存当前 B 画面的显示预览 PNG，不包含划像和标识"));
        read->setToolTip(QStringLiteral("按图层名匹配曝光、开关与独显。图层不一致时保留当前调整。"));
        connect(read,&QPushButton::clicked,this,[this] { fileAction(Load); });
        connect(save,&QPushButton::clicked,this,[this] { fileAction(Save); });
        connect(exportPng,&QPushButton::clicked,this,[this] { fileAction(Export); });
        status=new QLabel(this);
        status->setObjectName(QStringLiteral("MixStatus"));
        status->setTextFormat(Qt::PlainText);status->setWordWrap(true);
        layout->addWidget(status);
        auto* tip = new QLabel(QStringLiteral("仅预览当前帧。请选互不重叠的场景线性灯光层，避免把总光照与分项重复相加。"),this);
        tip->setWordWrap(true);layout->addWidget(tip);
        delay.setSingleShot(true);
        connect(&delay,&QTimer::timeout,this,[this] { start(); });
        connect(this,&QDialog::finished,this,[this] { delay.stop();source->stopped=true; });
        schedule();
    }
    ~Mixer() override { source->stopped=true; }
private:
    struct Item { int index; bool initial; QCheckBox* check; QDoubleSpinBox* ev; QPushButton* solo; };
    QVector<Item> items;
    std::shared_ptr<MixSource> source;
    MixCanvas* image;
    QLabel* status;
    QPushButton *pin, *toggle, *exportPng;
    QSlider* position;
    QTimer delay;
    int revision = 0;
    bool running = false;
    enum Task { Save, Load, Export };

    // Apply a recipe as a single transaction. Never fall back to layer index
    // because renderers may reorder AOVs between shots.
    bool applyRecipe(const QString& file)
    {
        QFile sourceFile(file);
        if (!sourceFile.open(QIODevice::ReadOnly) || sourceFile.size()>1024*1024) return false;
        const auto object = QJsonDocument::fromJson(sourceFile.read(1024*1024+1)).object();
        const auto layers = object.value("layers").toArray();
        if (object.value("format")!="CGPlayLights/1" || layers.size()!=items.size()) return false;
        QHash<QString,QJsonObject> lookup;
        int solos = 0;
        for (const auto& entry : layers) {
            const auto row = entry.toObject();
            const auto name = row.value("name").toString();
            const double ev = row.value("ev").toDouble(13.);
            if (name.isEmpty() || lookup.contains(name) || !row.value("on").isBool() ||
                !row.value("solo").isBool() || !(ev>=-12. && ev<=12.)) return false;
            if (row.value("solo").toBool() && ++solos>1) return false;
            lookup.insert(name,row);
        }
        QSet<QString> used;
        for (const auto& item : items) {
            const auto name=item.check->accessibleName();
            if (!lookup.contains(name) || used.contains(name)) return false;
            used.insert(name);
        }
        for (auto& item : items) {
            const auto row = lookup.value(item.check->accessibleName());
            const QSignalBlocker a(item.check), b(item.ev);
            item.check->setChecked(row.value("on").toBool());
            item.ev->setValue(row.value("ev").toDouble());
            item.solo->setChecked(row.value("solo").toBool());
        }
        schedule();
        return true;
    }

    void fileAction(Task action)
    {
        const auto type = QStringLiteral("CGPlay 灯光配方 (*.cglight)");
        QString file;
        if (qApp->property("cgplay.automationBackground").toBool())
            file = property("automationMixFile").toString();
        else if (action==Load) file=QFileDialog::getOpenFileName(this,QStringLiteral("载入灯光配方"),{},type);
        else if (action==Save) file=QFileDialog::getSaveFileName(this,QStringLiteral("保存灯光配方"),"lights.cglight",type);
        else file=QFileDialog::getSaveFileName(this,QStringLiteral("导出当前混合预览"),"lighting.png",QStringLiteral("PNG (*.png)"));
        if (file.isEmpty()) return;
        const bool recipe=file.endsWith(".cglight",Qt::CaseInsensitive);
        if (action==Load) {
            if (!recipe || !applyRecipe(file)) status->setText(QStringLiteral("配方格式或层名不匹配，保留当前灯光。"));
            return;
        }
        QSaveFile output(file);
        bool ok=false;
        if (action==Save && recipe) {
            QJsonArray rows;
            QSet<QString> names;
            for (const auto& item : items) {
                const auto name = item.check->accessibleName();
                if (names.contains(name)) {
                    status->setText(QStringLiteral("存在同名图层，无法准确匹配灯光配方。"));return;
                }
                names.insert(name);
                rows.append(QJsonObject{{"name",name},{"ev",item.ev->value()},
                    {"on",item.check->isChecked()},{"solo",item.solo->isChecked()}});
            }
            const auto bytes=QJsonDocument(QJsonObject{{"format","CGPlayLights/1"},{"layers",rows}}).toJson();
            ok=bytes.size()<=1024*1024 && output.open(QIODevice::WriteOnly) && output.write(bytes)==bytes.size();
        } else if (action==Export && file.endsWith(".png",Qt::CaseInsensitive) &&
                   !image->picture.isNull() && !running && !delay.isActive()) {
            ok=output.open(QIODevice::WriteOnly) && image->picture.save(&output,"PNG");
        }
        status->setText(ok && output.commit() ?
            QStringLiteral("已保存    ·    ")+QFileInfo(file).fileName() : QStringLiteral("保存失败，请检查文件类型及目录权限"));
    }

    void schedule()
    {
        pin->setEnabled(false);
        exportPng->setEnabled(false);
        ++revision;
        status->setText(QStringLiteral("正在计算混合预览…"));
        delay.start(40);
    }
    void start()
    {
        if (running || source->stopped) return;
        const int version = revision;
        const bool solo = std::any_of(items.cbegin(),items.cend(),[](const Item& item){return item.solo->isChecked();});
        QVector<QPair<int,float>> gains;
        for (const auto& item : items) {
            if (solo ? item.solo->isChecked() : item.check->isChecked())
                gains.append({item.index,float(std::exp2(item.ev->value()))});
        }
        running=true;
        auto* worker=new QFutureWatcher<Preview>(this);
        connect(worker,&QFutureWatcher<Preview>::finished,this,[this,worker,version] {
            worker->deleteLater();
            running=false;
            if (source->stopped) return;
            if (version != revision) { if (!delay.isActive()) start(); return; }
            const auto result=worker->result();
            image->picture=result.image;
            pin->setEnabled(!result.image.isNull());
            exportPng->setEnabled(!result.image.isNull());
            image->update();
            status->setText(result.error.isEmpty() ?
                QStringLiteral("%1 层参与混合    ·    线性峰值 %2    ·    预览 %3 × %4")
                    .arg(result.count).arg(result.peak,0,'f',4).arg(result.image.width()).arg(result.image.height())
                : result.error);
        });
        worker->setFuture(QtConcurrent::run([state=source,gains] { return state->render(gains); }));
    }
};
} // namespace

QDialog* createLightMixer(QWidget* view, const std::shared_ptr<tl::Player>& player,
    const QVector<ReviewLayer>& layers, const ColorTransformSnapshot& transform, int frameNumber)
{
    return new Mixer(view,player,layers,transform,frameNumber);
}

} // namespace cgplay
