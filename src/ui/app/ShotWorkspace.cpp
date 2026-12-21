#include "ShotWorkspace.h"
#include "ShotModel.h"
#include "playback/api/IPlaybackService.h"
#include "common/theme/ReviewStyle.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QStringListModel>
#include <QSet>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFile>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QActionGroup>
#include <QToolButton>
#include <QKeyEvent>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QOpenGLContext>
#include <stdexcept>
#include <QMimeData>
#include <QMouseEvent>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLWidget>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QStyleOptionFrame>
#include <QPromise>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QtConcurrent>
#include <algorithm>
#include <cmath>
#include <limits>

namespace cgplay::shot {
namespace {

enum Mode { ModelOnly, SideBySide, Overlay, Wipe, PlateOnly };
enum Source { Geometry, Lens, Movie };

struct ViewCheck
{
    int inside = 0, total = 0, outside = 0, matched = 0;
    float x = 0, y = 0;
    bool tracked = false;
    int issue() const
    {
        if (!total) return 4;
        if (outside == matched) return 3;
        if (outside) return 2;
        return inside < total ? 1 : 0;
    }
};

struct ImagePair
{
    std::shared_ptr<Pose> pose;
    QImage plate;
    std::weak_ptr<Plate> reference;
    ViewCheck stats;
    QString match;
    int slot = -1;
    float gate = 0.f;
    double seconds = -1.;
    int tick = 0;
    int movieIndex = 0;
    int revision = 0;
    float aspect = 0.f;
    QString error;
};

struct Sources
{
    std::shared_ptr<Model> scene, camera;
    std::shared_ptr<Plate> movie;
    float modelScale = 1.f;
    bool sourceTime = false;
    void evaluate(double seconds, Pose& pose) const
    {
        if (scene) {
            const auto& t = scene->time;
            scene->evaluate(std::min(t.start + seconds, t.end),pose);
        }
        if (camera) {
            const auto& t = camera->time;
            pose.cameras.clear();
            const double start = sourceTime && scene && scene->time.animated() ? scene->time.start : t.start;
            camera->evaluate(std::clamp(start + seconds, t.start, t.end),pose,true);
            // Treat the model-to-camera unit conversion as a view transform.
            // Native mesh positions and free orbit remain untouched.
            if (modelScale != 1.f)
                for (auto& c : pose.cameras) c.view.scale(modelScale);
        }
    }
    Timing timing() const
    {
        if (scene && scene->time.animated()) return scene->time;
        if (camera && camera->time.animated()) return camera->time;
        if (movie && movie->frames > 1) return {0., (movie->frames - 1) / movie->fps, movie->fps};
        return {};
    }
};

QRect fit(QRect target, float aspect)
{
    if (!target.isValid() || !(aspect > 0.f)) return {};
    auto box = QRect(0, 0, std::min(target.width(), qRound(target.height() * aspect)),
        std::min(target.height(), qRound(target.width() / aspect)));
    box.moveCenter(target.center());
    return box;
}

struct Report { QVector<ViewCheck> frames; QString error; };

ViewCheck checkFrustum(const Pose& pose, const QMatrix4x4& m, const QString& filter, bool trace = false)
{
    ViewCheck result;
    double x = 0., y = 0., wSum = 0.;
    for (const auto& mesh : pose.objects) {
        if (!mesh.count || (!filter.isEmpty() && !mesh.name.contains(filter,Qt::CaseInsensitive))) continue;
        ++result.matched;
        unsigned common = 63;
        for (uint32_t i = 0; i < mesh.count; ++i) {
            const auto v = m * QVector4D(pose.vertices[mesh.first + i], 1.f);
            const float w = v.w();
            if (trace) { x += v.x(); y += v.y(); wSum += w; }
            const unsigned mask = (v.x() < -w) | ((v.x() > w) << 1) | ((v.y() < -w) << 2) |
                ((v.y() > w) << 3) | ((v.z() < -w) << 4) | ((v.z() > w) << 5);
            common &= mask;
            if (!mask && w > 0) ++result.inside;
            ++result.total;
        }
        if (mesh.count && common) ++result.outside;
    }
    // Clip space is linear before perspective division. Project the centroid
    // of every selected vertex, including vertices outside the camera.
    if (trace && wSum > 1.e-8 * result.total) {
        result.x = float(.5 + .5*x/wSum);
        result.y = float(.5 - .5*y/wSum);
        result.tracked = std::isfinite(result.x) && std::isfinite(result.y);
    }
    return result;
}

// Keep the full path for editing, keyboard copy and accessibility.
class PathField final : public QLineEdit
{
public:
    using QLineEdit::QLineEdit;
protected:
    void paintEvent(QPaintEvent* event) override
    {
        if (hasFocus() || text().isEmpty() || hasSelectedText()) return QLineEdit::paintEvent(event);
        QStyleOptionFrame option;
        initStyleOption(&option);
        QPainter p(this);
        style()->drawPrimitive(QStyle::PE_PanelLineEdit,&option,&p,this);
        const auto box = rect().adjusted(10,0,-27,0);
        p.setPen(option.palette.color(QPalette::Text));
        p.drawText(box,Qt::AlignLeft | Qt::AlignVCenter,
            fontMetrics().elidedText(QFileInfo(text()).fileName(),Qt::ElideMiddle,box.width()));
    }
};

class GateView final : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core
{
public:
    GateView(QWidget* parent, QSlider* split) : QOpenGLWidget(parent), wipePosition(split)
    {
        auto format = this->format();
        format.setDepthBufferSize(24);
        format.setSamples(4);
        format.setVersion(3, 3);
        format.setProfile(QSurfaceFormat::CoreProfile);
        setFormat(format);
        setMinimumSize(380, 210);
        setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Expanding);
        setObjectName(QStringLiteral("ShotCanvas"));
        setFocusPolicy(Qt::StrongFocus);
        setAccessibleName(QStringLiteral("模型与参考视频对位画面"));
        setToolTip(QStringLiteral("空格播放或暂停，左右方向键逐帧，Home / End 到首尾。划像时直接拖动分界。自由视角下左键旋转，滚轮推拉，双击居中。"));
    }
    ~GateView() override
    {
        if (context()) {
            disconnect(context(), nullptr, this, nullptr);
            release();
        }
    }

    ImagePair pair;
    QVector<ViewCheck> trail;
    bool showTrail = false;
    int camera = -1;
    int mode = ModelOnly;
    int opacity = 60;
    bool wire = false, safe = true, showOutside = false;
    QString fault;

    const Camera* currentCamera() const
    {
        return pair.pose && camera >= 0 && size_t(camera) < pair.pose->cameras.size()
            ? &pair.pose->cameras[size_t(camera)] : nullptr;
    }
    float manualAspect = 0.f;
    float aspect() const
    {
        if (pair.aspect > 0) return pair.aspect;
        if (manualAspect > 0) return manualAspect;
        if (const auto* c = currentCamera()) return c->aspect();
        return 16.f/9.f;
    }
    QMatrix4x4 cameraMatrix() const
    {
        const auto* c = currentCamera();
        return c ? c->projection(aspect()) * c->view : QMatrix4x4();
    }
    bool orbit() const { return showOutside || !currentCamera(); }
    QMatrix4x4 matrix() const
    {
        if (!orbit()) return cameraMatrix();
        QMatrix4x4 m;
        m.perspective(38.f,aspect(),radius * .002f,radius * 1000.f);
        m.translate(0,0,-radius * distance);
        m.rotate(pitch,1,0,0);
        m.rotate(yaw,0,1,0);
        m.translate(-center);
        return m;
    }
    void resetOrbit()
    {
        if (pair.pose && !pair.pose->vertices.empty()) {
            center = (pair.pose->max + pair.pose->min) * .5f;
            radius = std::max(.0001f,(pair.pose->max - pair.pose->min).length() * .5f);
        }
        distance = 3.35f; pitch = 14.f; yaw = -22.f;
        update();
    }
    void present(ImagePair image, bool recenter)
    {
        dirty = dirty || pair.pose != image.pose;
        pair = std::move(image);
        if (recenter) resetOrbit();
        update();
    }

protected:
    void initializeGL() override
    {
        if (!initializeOpenGLFunctions()) { fault = QStringLiteral("需要支持 OpenGL 3.3 的显卡"); return; }
        connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, [this] { release(); },Qt::DirectConnection);
        shader = std::make_unique<QOpenGLShaderProgram>();
        const char* vertex = R"(#version 330 core
layout(location=0) in vec3 p;
uniform mat4 mvp;
out vec3 world;
void main() { world = p; gl_Position = mvp * vec4(p,1.0); }
)";
        const char* fragment = R"(#version 330 core
in vec3 world;
out vec4 fragColor;
uniform float opacity;
uniform int wire;
uniform int markOutside;
uniform mat4 capture;
void main(){
    vec3 face = cross(dFdx(world), dFdy(world));
    vec3 n = face / max(length(face), 1e-15);
    float light = max(dot(n,normalize(vec3(0.52,0.83,0.45))),0.);
    float rim = max(dot(n,normalize(vec3(-0.84,0.6,-0.75))),0.);
    vec3 base = vec3(0.23,0.30,0.37) + light * vec3(0.66,0.65,0.59) + rim * vec3(0.1,0.38,0.49);
    if(wire==1) base = vec3(0.24,0.96,0.95);
    if (markOutside!=0) {
        vec4 clip=capture*vec4(world,1.0);
        if (clip.w<=0.0 || any(greaterThan(abs(clip.xyz),vec3(clip.w))))
            base=vec3(1.0,0.32,0.045)*(0.78+0.22*light);
    }
    fragColor=vec4(base,opacity);
}
)";
        if (!shader->addShaderFromSourceCode(QOpenGLShader::Vertex,vertex) ||
            !shader->addShaderFromSourceCode(QOpenGLShader::Fragment,fragment) || !shader->link()) {
            fault = shader->log();
            shader.reset();
            return;
        }
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glGenBuffers(1, &ebo);
        dirty = true;
    }
    void release()
    {
        if (!shader && !vao) return;
        makeCurrent();
        shader.reset();
        if (vao) glDeleteVertexArrays(1, &vao);
        if (vbo) glDeleteBuffers(1, &vbo);
        if (ebo) glDeleteBuffers(1, &ebo);
        vao = vbo = ebo = 0;
        doneCurrent();
    }
    void meshGL(const QRect& gate)
    {
        if (!shader || !gate.isValid() || !pair.pose || pair.pose->indices.empty()) return;
        const auto& p = *pair.pose;
        const auto dpr = devicePixelRatioF();
        const int w = qRound(gate.width()*dpr), h = qRound(gate.height()*dpr);
        const int x = qRound(gate.x()*dpr), y = qRound((height() - gate.bottom() - 1)*dpr);
        glViewport(x,y,w,h);
        glEnable(GL_SCISSOR_TEST);
        glScissor(x,y,mode == Wipe ? w * opacity / 100 : w,h);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDisable(GL_CULL_FACE);
        glBindVertexArray(vao);
        if (dirty) {
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(p.vertices.size()*sizeof(QVector3D)), p.vertices.data(), GL_DYNAMIC_DRAW);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,sizeof(QVector3D),nullptr);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,ebo);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(p.indices.size()*sizeof(quint32)),p.indices.data(),GL_DYNAMIC_DRAW);
            dirty = false;
        }
        shader->bind();
        shader->setUniformValue("mvp",matrix());
        shader->setUniformValue("capture",cameraMatrix());
        shader->setUniformValue("markOutside",showOutside && currentCamera() ? 1 : 0);
        shader->setUniformValue("wire",wire ? 1 : 0);
        shader->setUniformValue("opacity",mode == Overlay ? opacity * .01f : 1.f);
        const auto draw = [&] { glDrawElements(GL_TRIANGLES,GLsizei(p.indices.size()),GL_UNSIGNED_INT,nullptr); };
        if (wire) glPolygonMode(GL_FRONT_AND_BACK,GL_LINE);
        glDepthFunc(GL_LESS);
        // Resolve visible surfaces before blending so a dense mesh never
        // accumulates into an opaque silhouette over the reference plate.
        if (mode == Overlay) {
            glColorMask(GL_FALSE,GL_FALSE,GL_FALSE,GL_FALSE);
            draw();
            glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
            glDepthFunc(GL_EQUAL);
            glEnable(GL_BLEND);
            glBlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
        } else glDisable(GL_BLEND);
        draw();
        glPolygonMode(GL_FRONT_AND_BACK,GL_FILL);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDepthFunc(GL_LESS);
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER,0);
        shader->release();
        glViewport(0,0,qRound(width()*dpr),qRound(height()*dpr));
    }

    void drawTrail(QPainter& painter, const QRect& box) const
    {
        if (!showTrail || pair.tick < 0 || pair.tick >= trail.size() || !box.isValid()) return;
        painter.save();
        painter.setClipRect(box);
        painter.setRenderHint(QPainter::Antialiasing);
        const int start = std::max(0,pair.tick-12);
        const int end = std::min(int(trail.size())-1,pair.tick+12);
        auto point = [&](int i) {
            const auto& s = trail.at(i);
            return QPointF(box.left()+box.width()*s.x,box.top()+box.height()*s.y);
        };
        auto usable = [&](int i) {
            const auto& s = trail.at(i);
            return s.tracked && std::abs(s.x) < 10 && std::abs(s.y) < 10;
        };
        for (int i=start;i<=end;++i) {
            if (!usable(i)) continue;
            const QPointF q = point(i);
            const QColor color = i<=pair.tick ? QColor("#40E8DC") : QColor("#FF9B49");
            if (i > start && usable(i-1)) {
                painter.setPen(QPen(QColor(5,12,16,180),4.5,Qt::SolidLine,Qt::RoundCap));
                painter.drawLine(point(i-1),q);
                painter.setPen(QPen(color,2,Qt::SolidLine,Qt::RoundCap));
                painter.drawLine(point(i-1),q);
            }
            painter.setBrush(color);
            painter.setPen(QPen(QColor(5,10,14,215),1));
            const double radius = std::abs(i-pair.tick)%4 == 0 ? 3.8 : 2.1;
            painter.drawEllipse(q,radius,radius);
        }
        if (usable(pair.tick)) {
            const QPointF q = point(pair.tick);
            painter.setBrush(QColor(8,15,20,110));
            painter.setPen(QPen(QColor(5,10,14,190),4));
            painter.drawEllipse(q,7,7);
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(Qt::white,2));
            painter.drawEllipse(q,7,7);
            painter.setBrush(Qt::white);
            painter.drawEllipse(q,1,1);
        }
        painter.restore();
    }

    void paintGL() override
    {
        QPainter p(this);
        p.fillRect(rect(),QColor("#0B0E11"));
        if (!fault.isEmpty()) {
            p.setPen(QColor("#FFBD81"));
            p.drawText(rect().adjusted(30,30,-30,-30),Qt::AlignCenter | Qt::TextWordWrap, fault);
            return;
        }
        if (!pair.pose) {
            p.setPen(QColor("#D3D9E2"));
            auto f = p.font(); f.setPixelSize(19); f.setWeight(QFont::DemiBold); p.setFont(f);
            p.drawText(rect().translated(0,-21),Qt::AlignCenter,QStringLiteral("拖入 ABC、FBX 或 OBJ"));
            f.setPixelSize(14); f.setWeight(QFont::Normal); p.setFont(f); p.setPen(QColor("#A3AFBA"));
            p.drawText(rect().translated(0,17),Qt::AlignCenter,QStringLiteral("可分别载入模型、镜头相机和 MOV 参考片"));
            return;
        }
        const auto area = rect().adjusted(12,12,-12,-12);
        const auto half = QRect(area.x(),area.y(),(area.width()-12)/2,area.height());
        const auto scene = fit(mode == SideBySide ? half : area, aspect());
        const auto movie = mode == SideBySide ? scene.translated(half.width()+12,0) : scene;
        p.fillRect(scene,QColor("#1B242E"));
        p.setRenderHint(QPainter::SmoothPixmapTransform,true);
        if (mode != ModelOnly) {
            if (!pair.plate.isNull()) p.drawImage(movie,pair.plate);
            else {
                p.fillRect(movie,QColor("#11161D"));
                p.setPen(QColor("#E2B585"));
                p.drawText(movie,Qt::AlignCenter,QStringLiteral("参考片不在当前帧范围内"));
            }
        }
        if (mode == Wipe) p.fillRect(QRect(scene.topLeft(),QSize(scene.width()*opacity/100,scene.height())),QColor("#1B242E"));
        if (mode != PlateOnly) {
            p.beginNativePainting();
            meshGL(scene);
            p.endNativePainting();
        }
        auto guide = [&](const QRect& box) {
            p.setPen(QPen(QColor(180,202,221,100),1));
            p.drawRect(box.adjusted(0,0,-1,-1));
            if (!safe || (showOutside && box==scene)) return;
            p.setPen(QPen(QColor(224,239,250,113),1,Qt::DashLine));
            for (int d : {5,10}) {
                const int x = box.width()*d/100, y = box.height()*d/100;
                p.drawRect(box.adjusted(x,y,-x-1,-y-1));
            }
            auto c = box.center();
            p.drawLine(c-QPoint(7,0),c+QPoint(7,0));
            p.drawLine(c-QPoint(0,7),c+QPoint(0,7));
        };
        guide(scene);
        if (mode == SideBySide) guide(movie);
        if (!orbit()) drawTrail(p,scene);
        if (mode == SideBySide && !pair.plate.isNull()) drawTrail(p,movie);
        if (mode == Wipe) {
            int x = scene.left() + scene.width()*opacity/100;
            p.setPen(QPen(QColor("#FF9540"),2));
            p.drawLine(x,scene.top(),x,scene.bottom());
        }
        auto flag = [&](const QRect& box, QString text) {
            const QRect tag(box.left()+10,box.top()+10,p.fontMetrics().horizontalAdvance(text)+20,25);
            p.fillRect(tag,QColor(8,12,18,204)); p.setPen(QColor("#F0F4F9")); p.drawText(tag,Qt::AlignCenter,text);
        };
        if (showOutside) flag(scene,QStringLiteral("自由视角   ·   橙色为画外"));
        else if (mode == SideBySide) flag(scene,QStringLiteral("模型"));
        if (mode == SideBySide) flag(movie,QStringLiteral("参考片"));
        if (showTrail && !trail.isEmpty() && (!orbit() || mode == SideBySide)) {
            const QRect tag(scene.left()+10,scene.bottom()-35,205,26);
            p.fillRect(tag,QColor(8,12,18,220));
            p.setPen(QColor("#40E8DC"));
            p.drawText(tag.adjusted(11,0,0,0),Qt::AlignVCenter,QStringLiteral("●  前 12 帧"));
            p.setPen(QColor("#FF9B49"));
            p.drawText(tag.adjusted(105,0,0,0),Qt::AlignVCenter,QStringLiteral("●  后 12 帧"));
        }
    }

    QSlider* wipePosition = nullptr;
    void mousePressEvent(QMouseEvent* event) override
    {
        drag = event->position();
        if (event->button() != Qt::LeftButton || mode != Wipe || !wipePosition) return;
        const auto box = fit(rect().adjusted(12,12,-12,-12),aspect());
        if (!box.contains(drag.toPoint())) return;
        const auto edge = box.x() + box.width()*opacity/100;
        if (!orbit() || std::abs(edge-drag.x())<12) {
            sliding = true;
            wipePosition->setValue(qRound(100*(drag.x()-box.x())/box.width()));
        }
    }
    void mouseReleaseEvent(QMouseEvent*) override { sliding = false; }
    void mouseDoubleClickEvent(QMouseEvent*) override { if (orbit()) resetOrbit(); }
    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!event->buttons().testFlag(Qt::LeftButton)) return;
        if (sliding && mode == Wipe && wipePosition) {
            const auto box = fit(rect().adjusted(12,12,-12,-12),aspect());
            if (box.isValid()) wipePosition->setValue(qRound(100*(event->position().x()-box.x())/box.width()));
            return;
        }
        if (!orbit()) return;
        auto d = event->position() - drag; drag = event->position();
        yaw += float(d.x()) * .45f;
        pitch = std::clamp(pitch + float(d.y()) * .45f,-89.f,89.f);
        update();
    }
    void wheelEvent(QWheelEvent* event) override
    {
        if (!orbit()) { event->ignore(); return; }
        distance = std::clamp(distance * float(std::pow(.84, event->angleDelta().y()/120.)), .03f, 120.f);
        update();
    }

private:
    float yaw = 0, pitch = 0, radius = 1, distance = 3.f;
    QVector3D center;
    QPointF drag;
    bool dirty = true, sliding = false;
    std::unique_ptr<QOpenGLShaderProgram> shader;
    GLuint vao = 0, vbo = 0, ebo = 0;
};

// A comparison file is deliberately separate from a playback session. All
// media references are relative to the folder the user chooses to share.
struct Setup
{
    Sources sources;
    QJsonObject ui;
    QString error;
};

constexpr float unitFactors[] = {1.f, .001f, .01f, .1f, 10.f, 100.f, 1000.f};

QString assetPath(const QDir& folder, const QString& reference, bool saving)
{
    if (reference.isEmpty()) return {};
    const auto name = QDir::fromNativeSeparators(reference);
    if (!saving && (QDir::isAbsolutePath(name) || name.contains(':') || name.split('/').contains("..")))
        throw std::runtime_error("对位文件只能引用所在文件夹及其子目录");
    const auto path = QFileInfo(saving ? name : folder.filePath(name)).canonicalFilePath();
    const auto relative = folder.relativeFilePath(path);
    if (path.isEmpty() || !QFileInfo(path).isFile() || relative.startsWith("../") ||
        QDir::isAbsolutePath(relative) || relative.contains(':'))
        throw std::runtime_error("请将对位文件保存在所有素材的共同目录，并确认素材存在");
    return saving ? relative : path;
}

Setup readSetup(const QString& filename)
{
    Setup result;
    try {
        QFile in(filename);
        if (!in.open(QIODevice::ReadOnly) || in.size() > 65536)
            throw std::runtime_error("无法读取对位文件或文件超过 64 KiB");
        const auto data = QJsonDocument::fromJson(in.read(65537)).object();
        const QDir folder(QFileInfo(filename).canonicalPath());
        const auto index = [&](const char* key, int min, int max) {
            const auto value = data.value(key).toInt(min-1);
            if (value<min || value>max) throw std::runtime_error("对位参数超出范围");
            return value;
        };
        const double fps = data.value("fps").toDouble();
        if (data.value("format")!="CGPlayShot/1" || !(fps >= .1 && fps <= 1000.) ||
            data.value("filter").toString().size()>4096)
            throw std::runtime_error("对位格式或帧率无效");
        const int slot = index("cameraIndex",-1,500000);
        const int tick = index("tick",0,100000000);
        index("mode",ModelOnly,PlateOnly);
        index("gate",0,5);
        index("mix",0,100);
        const int shift = index("offset",-1000000,1000000);
        auto& sources = result.sources;
        sources.modelScale = unitFactors[index("units",0,6)];
        sources.sourceTime = data.value("sourceTime").toBool();
        sources.scene = Model::open(assetPath(folder,data.value("model").toString(),false));
        if (!sources.scene->hasGeometry) throw std::runtime_error("对位文件缺少模型");
        const auto external = assetPath(folder,data.value("camera").toString(),false);
        const auto plate = assetPath(folder,data.value("plate").toString(),false);
        if (!external.isEmpty()) sources.camera = Model::open(external);
        if (!plate.isEmpty()) sources.movie = Plate::open(plate);
        const auto timing = sources.timing();
        if (tick > std::round((timing.end-timing.start)*fps))
            throw std::runtime_error("记录帧已超出素材时长");
        Pose check;
        sources.evaluate(tick/fps,check);
        if ((sources.camera && check.cameras.empty()) || slot >= int(check.cameras.size()) ||
            (slot>=0 && check.cameras[size_t(slot)].name!=data.value("cameraName").toString()))
            throw std::runtime_error("记录的相机已更名或不存在");
        if (sources.movie) {
            const int frame = int(std::min(1.e9,std::round(tick/fps*sources.movie->fps)))+shift;
            if (frame >= 0 && (!sources.movie->frames || frame < sources.movie->frames) &&
                sources.movie->imageAt(frame).isNull()) throw std::runtime_error("无法解码对位帧");
        }
        result.ui = data;
    } catch (const std::exception& e) { result.error = QString::fromUtf8(e.what()).left(200); }
    catch (...) { result.error = QStringLiteral("无法读取对位文件"); }
    return result;
}

struct Opened
{
    std::shared_ptr<Model> model;
    std::shared_ptr<Plate> plate;
    Source type = Geometry;
    QString error;
};

class Workspace final : public QDialog
{
public:
    std::weak_ptr<IPlaybackService> active;
    explicit Workspace(QWidget* owner) : QDialog(owner)
    {
        setWindowTitle(QStringLiteral("三维镜头检查  ·  CGPlay"));
        setObjectName(QStringLiteral("ShotWorkspace"));
        setAcceptDrops(true);
        setAttribute(Qt::WA_DeleteOnClose);
        setProperty("cgplay.surfaceRole",QStringLiteral("dialog"));
        resize(1240,790);
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(16,14,16,14);
        layout->setSpacing(10);
        auto* files = new QHBoxLayout();
        layout->addLayout(files);
        auto button = [this](QHBoxLayout* row, const char* name, const QString& title) {
            auto* b = new QPushButton(title,this);
            b->setObjectName(QString::fromLatin1(name)); b->setMinimumHeight(34); b->setAutoDefault(false);
            row->addWidget(b);
            return b;
        };
        auto field = [this](QHBoxLayout* row, const char* name, const QString& hint) {
            auto* edit = new PathField(this);
            edit->setObjectName(QString::fromLatin1(name));
            edit->setAccessibleName(hint); edit->setPlaceholderText(hint); edit->setMinimumHeight(32);
            edit->setClearButtonEnabled(true);
            row->addWidget(edit,1);
            return edit;
        };
        for (int i=0;i<3;++i) {
            const auto type = Source(i);
            auto* pick = button(files, i == 0 ? "ShotOpenModel" : i == 1 ? "ShotOpenCamera" : "ShotOpenMovie",
                i == 0 ? QStringLiteral("模型…") : i == 1 ? QStringLiteral("相机…") : QStringLiteral("参考片…"));
            auto* edit = paths[i] = field(files,i == 0 ? "ShotModel" : i == 1 ? "ShotCameraFile" : "ShotMovie",
                i == 0 ? QStringLiteral("ABC / FBX / OBJ") : i == 1 ? QStringLiteral("可选外部相机") : QStringLiteral("MOV / MP4"));
            connect(edit,&QLineEdit::returnPressed,this,[this,edit,type] {
                if (edit->text().trimmed().isEmpty()) detach(type);
                else load(edit->text().trimmed(),type);
            });
            connect(edit,&QLineEdit::textEdited,this,[this,type](const QString& value) {
                if (value.isEmpty()) detach(type);
            });
            connect(pick,&QPushButton::clicked,this,[this,type] {
                const auto name = qApp->property("cgplay.automationBackground").toBool() ?
                    property("automationShotFile").toString() : QFileDialog::getOpenFileName(this,
                    type == Movie ? QStringLiteral("选择参考片") : type == Lens ? QStringLiteral("选择镜头相机") : QStringLiteral("选择模型"),
                    {},type == Movie ? QStringLiteral("参考片 (*.mov *.mp4 *.m4v *.mxf *.mkv *.avi *.webm)") :
                    type == Lens ? QStringLiteral("相机 (*.abc *.fbx)") : QStringLiteral("模型 (*.abc *.fbx *.obj)"));
                if (!name.isEmpty()) load(name,type);
            });
        }
        auto* anchor = button(files,"ShotAnchor",QStringLiteral("对齐当前帧"));
        anchor->setToolTip(QStringLiteral("以主播放器当前视频作为参考片，将主播放器当前帧对齐此处的模型帧。"));
        connect(anchor,&QPushButton::clicked,this,[this] {
            const auto service=active.lock();
            if (!service || !service->isValid() || !(service->fps()>0.) || !src.scene) {
                notice->setText(QStringLiteral("请先在主播放器中打开视频，并在此处载入模型。"));
                return;
            }
            load(service->currentPath(),Movie,{},service->currentFrame()/service->fps());
        });
        auto* tools = new QHBoxLayout();
        layout->addLayout(tools);
        camera = new QComboBox(this);
        camera->setObjectName(QStringLiteral("ShotCamera"));
        camera->setAccessibleName(QStringLiteral("取景相机"));
        camera->setMinimumHeight(33);
        camera->setMinimumContentsLength(12);
        camera->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        camera->addItem(QStringLiteral("自由视角"));
        tools->addWidget(camera,1);
        gate = new QComboBox(this);
        gate->setObjectName(QStringLiteral("ShotGate"));
        gate->setAccessibleName(QStringLiteral("画幅比例"));
        gate->setMinimumHeight(33);
        gate->addItem(QStringLiteral("原生画幅"),0.);
        gate->addItem(QStringLiteral("16 ∶ 9"),16./9.);
        gate->addItem(QStringLiteral("2.39 ∶ 1"),2.39);
        gate->addItem(QStringLiteral("4 ∶ 3"),4./3.);
        gate->addItem(QStringLiteral("1 ∶ 1"),1.);
        gate->addItem(QStringLiteral("9 ∶ 16"),9./16.);
        gate->setToolTip(QStringLiteral("保持水平视角。载入参考片后自动使用参考片画幅。"));
        tools->addWidget(gate);
        mode = new QComboBox(this);
        mode->setObjectName(QStringLiteral("ShotCompare"));
        mode->setAccessibleName(QStringLiteral("模型与参考片对比方式"));
        mode->addItems({QStringLiteral("仅模型"),QStringLiteral("左右并排"),QStringLiteral("叠加对位"),QStringLiteral("划像对比"),QStringLiteral("仅参考片")});
        mode->setMinimumHeight(33); mode->setMinimumWidth(120);
        tools->addWidget(mode);
        blend = new QSlider(Qt::Horizontal,this);
        blend->setObjectName(QStringLiteral("ShotBlend"));
        blend->setAccessibleName(QStringLiteral("模型不透明度或划像位置"));
        blend->setRange(0,100);blend->setValue(60);blend->setMaximumWidth(126);
        tools->addWidget(blend);
        auto* wire = new QCheckBox(QStringLiteral("线框"),this);
        wire->setObjectName(QStringLiteral("ShotWire"));
        auto* safe = new QCheckBox(QStringLiteral("安全框"),this);
        safe->setObjectName(QStringLiteral("ShotSafe"));safe->setChecked(true);
        safe->setToolTip(QStringLiteral("90% 动作安全框和 80% 标题安全框"));
        tools->addWidget(wire);tools->addWidget(safe);
        auto* center = button(tools,"ShotCenter",QStringLiteral("居中"));
        center->setToolTip(QStringLiteral("回到自由视角并适配当前模型"));
        offset = new QSpinBox(this);
        offset->setObjectName(QStringLiteral("ShotOffset"));
        offset->setRange(-1000000,1000000);
        offset->setPrefix(QStringLiteral("片偏移  ")); offset->setSuffix(QStringLiteral(" 帧"));
        offset->setAccessibleName(QStringLiteral("参考视频帧偏移"));
        offset->setToolTip(QStringLiteral("正值让参考片提前，负值让参考片延后。按参考片帧率计算。"));
        offset->setMinimumHeight(32);offset->setKeyboardTracking(false);
        tools->addWidget(offset);
        auto* options = new QToolButton(this);
        options->setObjectName(QStringLiteral("ShotOptions"));
        options->setText(QStringLiteral("对位"));
        options->setMinimumSize(66,32);
        options->setToolTip(QStringLiteral("读写对位文件、导出当前对比图、设置外部相机时间和单位"));
        options->setPopupMode(QToolButton::InstantPopup);
        auto* manage = new QMenu(options);
        options->setMenu(manage);
        auto* openFile = manage->addAction(QStringLiteral("打开对位文件…"));
        openFile->setObjectName(QStringLiteral("ShotLoadSetup"));
        auto* saveFile = manage->addAction(QStringLiteral("保存对位文件…"));
        saveFile->setObjectName(QStringLiteral("ShotSaveSetup"));
        auto* still = manage->addAction(QStringLiteral("导出当前对比图…"));
        still->setObjectName(QStringLiteral("ShotSaveStill"));
        connect(openFile,&QAction::triggered,this,[this]{ chooseFile(OpenSetup); });
        connect(saveFile,&QAction::triggered,this,[this]{ chooseFile(SaveSetup); });
        connect(still,&QAction::triggered,this,[this]{ chooseFile(SaveStill); });
        manage->addSeparator();
        sourceClock = manage->addAction(QStringLiteral("外部相机按场景时间同步"));
        sourceClock->setObjectName(QStringLiteral("ShotSceneTime"));
        sourceClock->setCheckable(true);
        sourceClock->setToolTip(QStringLiteral("默认各自从首帧开始。启用后在同一时刻采样模型和外部相机。"));
        connect(sourceClock,&QAction::triggered,this,[this](bool enabled){
            src.sourceTime = enabled;
            resample = true;
            invalidate();
            request();
        });
        units = manage->addMenu(QStringLiteral("外部相机与模型的单位换算"));
        units->setObjectName(QStringLiteral("ShotUnits"));
        auto* group = new QActionGroup(units);
        for (int i=0;i<7;++i) {
            const auto item = i==0 ? QStringLiteral("原始大小") :
                QStringLiteral("模型 × %1").arg(unitFactors[i],0,'g',4);
            auto* action = units->addAction(item);
            group->addAction(action);
            action->setObjectName(QStringLiteral("ShotUnits%1").arg(i));
            action->setCheckable(true);
            action->setChecked(i==0);
            connect(action,&QAction::triggered,this,[this,i] {
                src.modelScale = unitFactors[i];
                resample = true;
                invalidate();
                request();
            });
        }
        manage->setToolTipsVisible(true);
        connect(manage,&QMenu::aboutToShow,this,[this,saveFile,still] {
            saveFile->setEnabled(src.scene && canvas->pair.pose && !pending);
            still->setEnabled(canvas->pair.pose && !pending && canvas->isValid());
        });
        tools->addWidget(options);
        canvas = new GateView(this,blend);
        layout->addWidget(canvas,1);
        notice = new QLabel(QStringLiteral("支持动画缓存、FBX 骨骼与内置相机。可单独拖入相机和参考片。"),this);
        notice->setTextFormat(Qt::PlainText);
        notice->setObjectName(QStringLiteral("ShotStatus"));notice->setWordWrap(true);
        notice->setMinimumHeight(28);
        layout->addWidget(notice);
        auto* audit = new QHBoxLayout();
        layout->addLayout(audit);
        filter = new QLineEdit(this);
        filter->setObjectName(QStringLiteral("ShotMeshFilter"));
        filter->setPlaceholderText(QStringLiteral("按网格名筛选  ·  全部"));
        filter->setAccessibleName(QStringLiteral("检查的网格名称"));
        filter->setToolTip(QStringLiteral("按名称包含的文字筛选，仅影响统计和扫描，保留完整画面。"));
        filter->setMinimumHeight(32);
        filter->setClearButtonEnabled(true);
        meshNames = new QStringListModel(filter);
        auto* choices = new QCompleter(meshNames,filter);
        choices->setCaseSensitivity(Qt::CaseInsensitive);
        choices->setFilterMode(Qt::MatchContains);
        choices->setMaxVisibleItems(10);
        filter->setCompleter(choices);
        audit->addWidget(filter,2);
        trajectory=new QCheckBox(QStringLiteral("运动轨迹"),this);
        trajectory->setObjectName(QStringLiteral("ShotTrajectory"));
        trajectory->setToolTip(QStringLiteral("扫描全片后，在模型和参考片上标出匹配网格的顶点重心投影。青色为过去，橙色为未来。"));
        audit->addWidget(trajectory);
        connect(trajectory,&QCheckBox::toggled,this,[this](bool checked){
            canvas->showTrail = checked;
            canvas->update();
        });
        outside=new QCheckBox(QStringLiteral("标出画外"),this);
        outside->setObjectName(QStringLiteral("ShotOutside"));
        outside->setToolTip(QStringLiteral("切到自由视角，用橙色标出相机视锥外的部分。按住左键旋转。取消后返回对位画面。"));
        audit->addWidget(outside);
        connect(outside,&QCheckBox::toggled,this,[this](bool on){
            if (on) canvas->resetOrbit();
            display();
        });
        scan = button(audit,"ShotScan",QStringLiteral("扫描全片"));
        scan->setToolTip(QStringLiteral("逐帧检查取景，不解码参考片。拖动时间轴会中止扫描。"));
        findings = new QComboBox(this);
        findings->setObjectName(QStringLiteral("ShotFindings"));
        findings->setAccessibleName(QStringLiteral("跳转至出框帧段"));
        findings->setMinimumHeight(33);
        findings->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        findings->setMinimumContentsLength(14);
        audit->addWidget(findings,3);
        csv = button(audit,"ShotCsv",QStringLiteral("导出 CSV…"));
        csv->setToolTip(QStringLiteral("导出每帧对应的参考片帧号、网格及顶点取景统计"));
        connect(scan,&QPushButton::clicked,this,[this]{ scanShot(); });
        connect(csv,&QPushButton::clicked,this,[this]{ exportCsv(); });
        connect(filter,&QLineEdit::textChanged,this,[this]{ invalidate(); request(); });
        connect(findings,&QComboBox::activated,this,[this](int index) {
            if (index > 0) { stop();line->setValue(findings->itemData(index).toInt()); }
        });
        connect(gate,&QComboBox::currentIndexChanged,this,[this]{
            canvas->manualAspect = gate->currentData().toFloat();
            invalidate(); canvas->update(); request();
        });
        auto* transport = new QHBoxLayout();
        layout->addLayout(transport);
        auto* prev = button(transport,"ShotPrevious",QStringLiteral("上一帧"));
        play = button(transport,"ShotPlay",QStringLiteral("播放"));
        auto* next = button(transport,"ShotNext",QStringLiteral("下一帧"));
        line = new QSlider(Qt::Horizontal,this);
        line->setObjectName(QStringLiteral("ShotTimeline"));
        line->setAccessibleName(QStringLiteral("动画时间轴"));
        line->setRange(0,0);
        transport->addWidget(line,1);
        number = new QSpinBox(this);
        number->setMinimumHeight(32); number->setKeyboardTracking(false);
        number->setObjectName(QStringLiteral("ShotFrame"));number->setAccessibleName(QStringLiteral("当前源帧"));
        transport->addWidget(number);
        rate = new QDoubleSpinBox(this);
        rate->setRange(.1,1000.);rate->setDecimals(3);rate->setValue(24.);rate->setSuffix(QStringLiteral(" fps"));
        rate->setObjectName(QStringLiteral("ShotRate"));rate->setAccessibleName(QStringLiteral("时间轴每秒采样帧数"));
        rate->setMinimumHeight(32); rate->setKeyboardTracking(false);
        transport->addWidget(rate);
        connect(prev,&QPushButton::clicked,this,[this]{ stop();line->setValue(line->value()-1); });
        connect(next,&QPushButton::clicked,this,[this]{ stop();line->setValue(line->value()+1); });
        connect(center,&QPushButton::clicked,this,[this]{ camera->setCurrentIndex(0); canvas->resetOrbit(); });
        connect(wire,&QCheckBox::toggled,this,[this](bool b){ canvas->wire=b;canvas->update(); });
        connect(safe,&QCheckBox::toggled,this,[this](bool b){ canvas->safe=b;canvas->update(); });
        connect(camera,&QComboBox::currentIndexChanged,this,[this](int index){
            invalidate();
            canvas->camera = index-1;
            if (index<=0) outside->setChecked(false);
            display();
            request();
        });
        connect(mode,&QComboBox::currentIndexChanged,this,[this]{ display(); });
        connect(blend,&QSlider::valueChanged,this,[this]{ display(); });
        connect(line,&QSlider::sliderPressed,this,[this]{ stop(); });
        connect(line,&QSlider::valueChanged,this,[this](int tick){
            const QSignalBlocker blocked(number);number->setValue(tick+first);
            request();
        });
        connect(number,&QSpinBox::valueChanged,this,[this](int frame){ stop();line->setValue(frame-first); });
        connect(offset,&QSpinBox::valueChanged,this,[this]{ request(); });
        connect(rate,&QDoubleSpinBox::valueChanged,this,[this]{
            resetTime(false,line->value()/timelineRate,true);
        });
        timer.setTimerType(Qt::PreciseTimer);
        connect(play,&QPushButton::clicked,this,[this] {
            if (timer.isActive()) { stop(); return; }
            if (line->maximum() == 0) return;
            if (line->value() == line->maximum()) line->setValue(0);
            startTick = line->value(); clock.restart(); timer.start(qBound(4,qRound(500./rate->value()),50));
            play->setText(QStringLiteral("暂停"));
        });
        connect(&timer,&QTimer::timeout,this,[this] {
            if (pending) return;
            const auto target = qMin(line->maximum(),startTick + int(clock.elapsed()*rate->value()/1000.));
            line->setValue(target);
            if (target == line->maximum()) stop();
        });
        display();
        invalidate();
    }

    ~Workspace() override { if (scanning) scanning->cancel(); }

    void load(const QString& name, Source which, const QString& follow = {}, double anchor = -1.)
    {
        if (which == Geometry && name.endsWith(".cgshot",Qt::CaseInsensitive)) { openSetup(name); return; }
        stop();
        ++setupTicket;
        if (scanning) scanning->cancel();
        const int serial = ++serials[which];
        const int lensSerial = serials[Lens];
        const double at=line->value()/rate->value();
        notice->setText(QStringLiteral("读取  %1").arg(QFileInfo(name).fileName()));
        auto* task = new QFutureWatcher<Opened>(this);
        connect(task,&QFutureWatcher<Opened>::finished,this,[this,task,serial,which,follow,lensSerial,anchor,at] {
            task->deleteLater();
            if (serial != serials[which]) return;
            const Opened result = task->result();
            if (!result.error.isEmpty()) {
                paths[which]->setText(path(which));
                notice->setText(result.error);
                return;
            }
            const bool cameraOnly = which == Geometry && result.type == Lens;
            auto target = result.type;
            if (cameraOnly) {
                paths[Geometry]->setText(path(Geometry));
                if (serials[Lens] != lensSerial) return;
                ++serials[Lens];
            }
            if (target == Movie) {
                const qint64 shift = anchor>=0. ? qRound64(anchor*result.plate->fps)-qRound64(at*result.plate->fps) : 0;
                if (shift<offset->minimum() || shift>offset->maximum()) {
                    notice->setText(QStringLiteral("所需偏移超出范围，请选择更近的对齐点"));
                    paths[Movie]->setText(path(Movie));
                    return;
                }
                src.movie = result.plate;
                const QSignalBlocker blocked(offset); offset->setValue(int(shift));
                outside->setChecked(false);
                mode->setCurrentIndex(SideBySide);
            } else if (target == Lens) src.camera = result.model;
            else src.scene = result.model;
            paths[target]->setText(path(target));
            paths[target]->setToolTip(path(target).toHtmlEscaped());
            paths[target]->setCursorPosition(path(target).size());
            if (paths[target]->hasFocus()) canvas->setFocus();
            if (target==Movie && (src.scene || src.camera)) {
                const bool motion=(src.scene && src.scene->time.animated()) || (src.camera && src.camera->time.animated());
                resetTime(!motion,at,true);
            } else resetTime(true);
            if (!follow.isEmpty()) load(follow,Geometry);
        });
        task->setFuture(QtConcurrent::run([name,which] {
            Opened result;
            result.type = which;
            try {
                if (which == Movie) result.plate = Plate::open(name);
                else {
                    result.model = Model::open(name);
                    Pose initial;
                    result.model->evaluate(result.model->time.start,initial,which == Lens);
                    if (which == Lens && initial.cameras.empty()) invalidCamera();
                    if (which == Geometry && !result.model->hasGeometry && !initial.cameras.empty()) result.type = Lens;
                }
            } catch (const std::exception& e) {
                result.error = QStringLiteral("未替换当前内容    ·    ") + QString::fromUtf8(e.what()).left(240);
            } catch (...) { result.error = QStringLiteral("文件无法读取，已保留当前内容"); }
            return result;
        }));
    }

    bool loadDrop(const QMimeData* data)
    {
        QStringList scenes;
        QString plate;
        for (const auto& url : data->urls()) {
            const QString name = url.toLocalFile();
            if (name.isEmpty()) continue;
            const auto suffix = QFileInfo(name).suffix().toLower();
            if (suffix=="cgshot") { openSetup(name); return true; }
            if (isScenePath(name) && scenes.size()<2) scenes.append(name);
            else if (plate.isEmpty() && QStringList{"mov","mp4","m4v","mkv","avi","mxf","webm"}.contains(suffix))
                plate = name;
        }
        if (!plate.isEmpty()) load(plate,Movie);
        if (!scenes.isEmpty()) load(scenes.first(),Geometry,scenes.value(1));
        return !scenes.isEmpty() || !plate.isEmpty();
    }

protected:
    void keyPressEvent(QKeyEvent* event) override
    {
        auto* focus = focusWidget();
        const bool editing = qobject_cast<QLineEdit*>(focus) || qobject_cast<QAbstractSpinBox*>(focus) ||
            qobject_cast<QComboBox*>(focus);
        if (!editing && event->modifiers()==Qt::NoModifier) {
            switch (event->key()) {
            case Qt::Key_Space: if (!event->isAutoRepeat()) play->click(); return;
            case Qt::Key_Left: stop(); line->setValue(line->value()-1); return;
            case Qt::Key_Right: stop(); line->setValue(line->value()+1); return;
            case Qt::Key_Home: stop(); line->setValue(0); return;
            case Qt::Key_End: stop(); line->setValue(line->maximum()); return;
            }
        }
        QDialog::keyPressEvent(event);
    }

    void dragEnterEvent(QDragEnterEvent* event) override
    {
        if (event->mimeData()->hasUrls()) event->acceptProposedAction();
    }
    void dropEvent(QDropEvent* event) override
    {
        if (loadDrop(event->mimeData())) event->acceptProposedAction();
    }

private:
    enum FileTask { OpenSetup, SaveSetup, SaveStill };

    void chooseFile(FileTask task)
    {
        stop();
        const QString preset = QStringLiteral("镜头对位 (*.cgshot)");
        QString file;
        if (qApp->property("cgplay.automationBackground").toBool())
            file = property("automationShotOutput").toString();
        else if (task == OpenSetup)
            file = QFileDialog::getOpenFileName(this,QStringLiteral("打开镜头对位"),{},preset);
        else {
            const auto model = QFileInfo(path(Geometry));
            const auto stem = model.absoluteDir().filePath(model.completeBaseName());
            file = task == SaveSetup ?
                QFileDialog::getSaveFileName(this,QStringLiteral("保存到素材共同目录"),stem+".cgshot",preset) :
                QFileDialog::getSaveFileName(this,QStringLiteral("导出当前对比图"),
                    stem+QStringLiteral("_%1.png").arg(number->value()),QStringLiteral("PNG (*.png)"));
        }
        if (file.isEmpty()) return;
        if (task == OpenSetup) { openSetup(file); return; }
        if (!canvas->pair.pose || pending || !canvas->fault.isEmpty()) {
            notice->setText(QStringLiteral("请等待画面就绪再保存"));return;
        }
        QSaveFile output(file);
        bool ok = false;
        try {
            if (task == SaveSetup && src.scene && file.endsWith(".cgshot",Qt::CaseInsensitive)) {
                const auto location = QFileInfo(file).absoluteDir().canonicalPath();
                if (location.isEmpty()) throw std::runtime_error("请选择现有的素材目录");
                const QDir root(location);
                if (filter->text().size()>4096) throw std::runtime_error("请缩短网格筛选文字");
                const QJsonObject data{
                    {"format","CGPlayShot/1"},{"model",assetPath(root,path(Geometry),true)},
                    {"camera",assetPath(root,path(Lens),true)},{"plate",assetPath(root,path(Movie),true)},
                    {"cameraName",canvas->currentCamera() ? canvas->currentCamera()->name : QString()},
                    {"cameraIndex",canvas->camera},{"sourceTime",src.sourceTime},
                    {"units",int(units->actions().indexOf(checkedUnit()))},{"gate",gate->currentIndex()},
                    {"tick",line->value()},{"offset",offset->value()},{"fps",rate->value()},
                    {"mode",mode->currentIndex()},{"mix",blend->value()},{"filter",filter->text()},
                    {"wire",canvas->wire},{"safe",canvas->safe},{"outside",outside->isChecked()}};
                const auto bytes = QJsonDocument(data).toJson();
                ok = bytes.size() <= 65536 && output.open(QIODevice::WriteOnly) && output.write(bytes)==bytes.size();
            } else if (task == SaveStill && file.endsWith(".png",Qt::CaseInsensitive)) {
                QImage image = canvas->grabFramebuffer();
                image.setDevicePixelRatio(1);
                const auto& pair = canvas->pair;
                const QString plate = !src.movie ? QString() : pair.plate.isNull() ?
                    QStringLiteral("   /   参考片超出范围") : QStringLiteral("   /   %1   ·   %2")
                        .arg(QFileInfo(path(Movie)).fileName()).arg(pair.movieIndex+1);
                const auto caption = QStringLiteral("%1   ·   %2   ·   %3 fps%4")
                    .arg(QFileInfo(path(Geometry)).fileName()).arg(first+pair.tick).arg(rate->value()).arg(plate);
                const int h = qBound(36,image.width()/30,78);
                QImage sheet(image.width(),image.height()+h,QImage::Format_RGB32);
                if (!image.isNull() && !sheet.isNull()) {
                    sheet.fill(QColor("#11171C"));
                    QPainter p(&sheet);
                    p.drawImage(0,0,image);
                    QFont font = this->font(); font.setPixelSize(h*2/5); p.setFont(font);
                    p.setPen(QColor("#E1E9ED"));
                    p.drawText(QRect(16,image.height(),image.width()-32,h),Qt::AlignVCenter,
                        p.fontMetrics().elidedText(caption,Qt::ElideMiddle,image.width()-32));
                    p.end();
                    ok = output.open(QIODevice::WriteOnly) && sheet.save(&output,"PNG");
                }
            }
        } catch (const std::exception& e) { notice->setText(QString::fromUtf8(e.what()));return; }
        notice->setText(ok && output.commit() ? QStringLiteral("已保存    ·    ")+QFileInfo(file).fileName() :
            QStringLiteral("保存失败，请检查文件类型和目录权限"));
    }

    QAction* checkedUnit() const
    {
        for (auto* a : units->actions()) if (a->isChecked()) return a;
        return units->actions().first();
    }

    void openSetup(const QString& file)
    {
        stop();
        if (scanning) scanning->cancel();
        for (auto& serial : serials) ++serial;
        const int ticket = ++setupTicket;
        notice->setText(QStringLiteral("读取对位文件    ·    ")+QFileInfo(file).fileName());
        auto* task = new QFutureWatcher<Setup>(this);
        connect(task,&QFutureWatcher<Setup>::finished,this,[this,task,ticket] {
            task->deleteLater();
            if (ticket!=setupTicket) return;
            const auto setup=task->result();
            if (!setup.error.isEmpty()) {
                notice->setText(QStringLiteral("未替换当前内容    ·    ")+setup.error);
                return;
            }
            const auto& ui=setup.ui;
            const QSignalBlocker a(rate), b(offset), c(gate), d(filter);
            src = setup.sources;
            for (const auto key : {Geometry,Lens,Movie}) {
                paths[key]->setText(path(key));
                paths[key]->setToolTip(path(key).toHtmlEscaped());
            }
            sourceClock->setChecked(src.sourceTime);
            units->actions().at(ui.value("units").toInt())->setChecked(true);
            offset->setValue(ui.value("offset").toInt());
            rate->setValue(ui.value("fps").toDouble());
            gate->setCurrentIndex(ui.value("gate").toInt());
            canvas->manualAspect = gate->currentData().toFloat();
            mode->setCurrentIndex(ui.value("mode").toInt());
            blend->setValue(ui.value("mix").toInt());
            filter->setText(ui.value("filter").toString());
            findChild<QCheckBox*>("ShotSafe")->setChecked(ui.value("safe").toBool());
            findChild<QCheckBox*>("ShotWire")->setChecked(ui.value("wire").toBool());
            outside->setChecked(ui.value("outside").toBool());
            restoreCamera = ui.value("cameraIndex").toInt();
            refreshSources = true;
            resetTime(false,ui.value("tick").toInt()/rate->value(),true);
        });
        task->setFuture(QtConcurrent::run([file]{ return readSetup(file); }));
    }

    static void invalidCamera() { throw std::runtime_error("文件中未找到相机"); }
    QString path(Source type) const
    {
        if (type == Movie) return src.movie ? src.movie->path : QString();
        const auto& model = type == Lens ? src.camera : src.scene;
        return model ? model->path : QString();
    }
    void detach(Source type)
    {
        ++serials[type]; ++setupTicket;
        if (type == Movie) { src.movie.reset(); mode->setCurrentIndex(ModelOnly); }
        else if (type == Lens) src.camera.reset();
        else src.scene.reset();
        paths[type]->clear();paths[type]->setToolTip({});
        resetTime(true);
    }
    void stop()
    {
        timer.stop();
        play->setText(QStringLiteral("播放"));
    }
    void display()
    {
        sourceClock->setEnabled(src.camera && src.scene && src.scene->time.animated());
        units->setEnabled(src.camera && src.scene);
        if (!src.camera) {
            sourceClock->setChecked(false);
            units->actions().first()->setChecked(true);
            src.sourceTime = false;
            src.modelScale = 1.f;
        }
        gate->setEnabled(!src.movie);
        gate->setItemText(0,src.movie ? QStringLiteral("随片源") : QStringLiteral("原生画幅"));
        if (src.movie && gate->currentIndex() != 0) {
            const QSignalBlocker blocked(gate);
            gate->setCurrentIndex(0);
            canvas->manualAspect = 0.f;
        }
        canvas->showOutside = outside->isChecked() && canvas->currentCamera();
        mode->setEnabled(bool(src.movie) && !canvas->showOutside);
        offset->setEnabled(bool(src.movie));
        canvas->mode = src.movie ? (canvas->showOutside ? SideBySide : mode->currentIndex()) : ModelOnly;
        blend->setEnabled(canvas->mode == Wipe || canvas->mode == Overlay);
        canvas->opacity = blend->value();
        blend->setToolTip(QStringLiteral("%1  %2%").arg(canvas->mode == Wipe ? QStringLiteral("分界位置") :
            QStringLiteral("模型不透明度")).arg(blend->value()));
        canvas->update();
    }
    void resetTime(bool sourceChanged,double at = 0.,bool keepCamera = false)
    {
        stop();
        invalidate();
        const auto timing = src.timing();
        const QSignalBlocker a(rate), b(line), c(number);
        if (sourceChanged) rate->setValue(timing.fps);
        const double fps = timelineRate = rate->value();
        const bool nativeTime = (src.scene && src.scene->time.animated()) || (src.camera && src.camera->time.animated());
        first = !nativeTime ? 1 : int(std::clamp(std::round(timing.start * fps),-1.e8,1.e8));
        line->setRange(0,int(std::clamp(std::round((timing.end - timing.start)*fps),0.,1.e8)));
        line->setValue(int(std::clamp(std::round(at*fps),0.,double(line->maximum()))));
        number->setRange(first,first+line->maximum());
        number->setValue(first+line->value());
        play->setEnabled(line->maximum() > 0);
        if (!keepCamera) { outside->setChecked(false); restoreCamera = -2; }
        display();
        refreshSources = refreshSources || !keepCamera || !canvas->pair.pose;
        request();
    }
    void request()
    {
        ++revision;
        if (scanning) scanning->cancel();
        if (pending) return;
        dispatch();
    }
    void dispatch()
    {
        if (!src.scene && !src.camera && !src.movie) {
            canvas->present({},true);
            refreshAudit();
            notice->setText(QStringLiteral("拖入模型文件开始"));
            const QSignalBlocker blocked(camera);
            camera->clear(); camera->addItem(QStringLiteral("自由视角"));
            canvas->camera = -1;
            return;
        }
        const auto sources = src;
        const int tick = line->value(), ticket = revision;
        const double seconds = tick / rate->value();
        const int shift = offset->value();
        const int slot = refreshSources ? (restoreCamera >= -1 ? restoreCamera : 0) : canvas->camera;
        const QString match = filter->text().trimmed();
        const float ratio = sources.movie ? float(sources.movie->aspect) : canvas->manualAspect;
        // Reuse a static mesh for a moving plate. Reader calls and large vertex
        // reductions stay on one worker even when scrubbing or changing gates.
        const auto previous = canvas->pair;
        const bool reuse = !refreshSources && !resample && previous.pose && (seconds == previous.seconds ||
            ((!sources.scene || !sources.scene->time.animated()) &&
             (!sources.camera || !sources.camera->time.animated())));
        pending = true;
        refreshAudit();
        auto* task = new QFutureWatcher<ImagePair>(this);
        connect(task,&QFutureWatcher<ImagePair>::finished,this,[this,task,ticket] {
            task->deleteLater();
            pending = false;
            // Never show a plate from an older seek next to a newer model.
            if (ticket != revision) { dispatch(); return; }
            const auto pair = task->result();
            if (!pair.error.isEmpty()) {
                stop();
                canvas->present({},false);
                refreshAudit();
                notice->setText(pair.error);
                return;
            }
            if (refreshSources) {
                const QSignalBlocker block(camera);
                camera->clear();
                camera->addItem(QStringLiteral("自由视角"));
                for (const auto& c : pair.pose->cameras) camera->addItem(c.name);
                QStringList names;
                QSet<QString> seen;
                for (const auto& object : pair.pose->objects) {
                    if (!object.name.isEmpty() && !seen.contains(object.name)) {
                        seen.insert(object.name);
                        names.append(object.name);
                        if (names.size()>=4096) break;
                    }
                }
                meshNames->setStringList(names);
                const int active = std::clamp(pair.slot+1,0,int(pair.pose->cameras.size()));
                restoreCamera = -2;
                camera->setCurrentIndex(active);
                canvas->camera = active - 1;
            }
            canvas->present(pair,refreshSources);
            resample = false;
            if (refreshSources) display();
            refreshSources = false;
            updateInfo();
        });
        task->setFuture(QtConcurrent::run([sources,tick,ticket,seconds,shift,previous,reuse,slot,ratio,match] {
            ImagePair pair;
            pair.tick = tick;
            pair.seconds = seconds;
            pair.revision = ticket;
            pair.slot = slot;
            pair.gate = ratio;
            pair.match = match;
            try {
                if (reuse) pair.pose = previous.pose;
                else {
                    pair.pose = std::make_shared<Pose>();
                    sources.evaluate(seconds,*pair.pose);
                }
                if (slot >= 0 && size_t(slot) < pair.pose->cameras.size()) {
                    if (reuse && slot == previous.slot && ratio == previous.gate && match == previous.match) {
                        pair.stats = previous.stats;
                    } else {
                        const auto& c = pair.pose->cameras[size_t(slot)];
                        pair.stats = checkFrustum(*pair.pose,c.projection(ratio > 0 ? ratio : c.aspect()) * c.view,match);
                    }
                }
                if (sources.movie) {
                    pair.reference = sources.movie;
                    pair.aspect = float(sources.movie->aspect);
                    pair.movieIndex = int(std::min(1.e9, std::round(seconds * sources.movie->fps))) + shift;
                    if (previous.reference.lock() == sources.movie && pair.movieIndex == previous.movieIndex &&
                        !previous.plate.isNull()) pair.plate = previous.plate;
                    else pair.plate = sources.movie->imageAt(pair.movieIndex);
                }
            } catch (const std::exception& e) {
                pair.error = QStringLiteral("当前帧无法解算    ·    ") + QString::fromUtf8(e.what()).left(240);
            } catch (...) { pair.error = QStringLiteral("当前帧读取失败"); }
            return pair;
        }));
    }
    void updateInfo()
    {
        refreshAudit();
        const auto& pair = canvas->pair;
        if (!pair.pose) return;
        const auto& pose = *pair.pose;
        QStringList info;
        info << QStringLiteral("%1 / %2 帧").arg(pair.tick+first).arg(line->maximum()+first);
        info << QStringLiteral("%1 个网格   %2 个三角形").arg(pose.objects.size()).arg(pose.indices.size()/3);
        if (const auto* c = canvas->currentCamera()) {
            info << (c->ortho ? QStringLiteral("正交") : QStringLiteral("%1 mm").arg(c->lens,0,'f',1));
            const auto& stats = pair.stats;
            if (!filter->text().trimmed().isEmpty()) info << QStringLiteral("匹配 %1 个").arg(stats.matched);
            if (stats.total) {
                info << QStringLiteral("画内顶点 %1%   完全出框 %2 个网格")
                    .arg(100.*stats.inside/stats.total,0,'f',1).arg(stats.outside);
            } else info << (src.scene ? QStringLiteral("没有匹配的可见网格") : QStringLiteral("请载入模型"));
        } else info << QStringLiteral("左键旋转，滚轮推拉");
        if (src.movie) info << (pair.plate.isNull() ? QStringLiteral("参考片超出范围") :
            QStringLiteral("参考片第 %1 帧").arg(pair.movieIndex+1));
        notice->setText(info.join(QStringLiteral("     ·     ")));
        notice->setToolTip(QStringLiteral("按齐次裁剪平面统计，出框指所有顶点都越过同一边界，不含遮挡。外部相机、模型和参考片从各自首帧对齐。"));
    }

    void refreshAudit()
    {
        if (!pending && !scanning && findings->count()==1 && report.isEmpty() &&
            (findings->itemText(0)==QStringLiteral("选择相机后扫描，定位切边和出框") ||
             findings->itemText(0)==QStringLiteral("扫描全片可定位切边与出框帧段"))) {
            findings->setItemText(0,src.scene && canvas->currentCamera() ?
                QStringLiteral("扫描全片可定位切边与出框帧段") : QStringLiteral("选择相机后扫描，定位切边和出框"));
        }
        outside->setEnabled(src.scene && canvas->currentCamera());
        scan->setEnabled(scanning || (!pending && src.scene && canvas->currentCamera()));
        csv->setEnabled(!report.isEmpty() && !scanning);
        trajectory->setEnabled(report.size() > 1 && !scanning && hasTrack);
        findings->setEnabled(findings->count() > 1);
    }

    void invalidate()
    {
        if (scanning) scanning->cancel();
        report.clear();
        hasTrack = false;
        canvas->trail.clear();
        trajectory->setChecked(false);
        findings->clear();
        findings->addItem(QStringLiteral("选择相机后扫描，定位切边和出框"));
        refreshAudit();
    }

    void scanShot()
    {
        if (scanning) { scanning->cancel(); return; }
        if (pending || !src.scene || !canvas->currentCamera()) return;
        stop();
        invalidate();
        const int count = line->maximum()+1, ticket = revision, slot = canvas->camera;
        const double fps = rate->value();
        const float aspect = src.movie ? float(src.movie->aspect) : canvas->manualAspect;
        const QString match = filter->text().trimmed();
        if (count > 1000000) {
            findings->setItemText(0,QStringLiteral("超过 100 万帧，请降低采样帧率"));
            return;
        }
        auto* task = scanning = new QFutureWatcher<Report>(this);
        pending = true; // serialize access to the same Alembic stream as the viewport
        refreshAudit();
        findings->setItemText(0,QStringLiteral("逐帧计算中…"));
        scan->setText(QStringLiteral("取消扫描"));
        connect(task,&QFutureWatcher<Report>::progressValueChanged,this,[this,count](int done) {
            findings->setItemText(0,QStringLiteral("正在检查   %1 / %2 帧").arg(done).arg(count));
        });
        connect(task,&QFutureWatcher<Report>::finished,this,[this,task,ticket] {
            task->deleteLater();
            scanning = nullptr;
            pending = false;
            scan->setText(QStringLiteral("扫描全片"));
            if (task->isCanceled() || ticket != revision) {
                findings->setItemText(0,QStringLiteral("扫描已停止，可重新扫描"));
            } else {
                const auto result = task->result();
                report = result.frames;
                if (!result.error.isEmpty()) findings->setItemText(0,result.error);
                else summarize();
            }
            refreshAudit();
            if (ticket != revision) dispatch();
        });
        task->setFuture(QtConcurrent::run([sources=src,slot,count,fps,aspect,match](QPromise<Report>& promise) {
            Report out;
            promise.setProgressRange(0,count);
            try {
                Pose pose;
                pose.pointsOnly = true;
                out.frames.reserve(count);
                for (int i=0;i<count;++i) {
                    if (promise.isCanceled()) return;
                    pose.vertices.clear();pose.objects.clear();pose.cameras.clear();
                    sources.evaluate(i/fps,pose);
                    if (slot < 0 || size_t(slot) >= pose.cameras.size()) throw std::runtime_error("当前帧缺少相机");
                    const auto& c = pose.cameras[size_t(slot)];
                    out.frames.push_back(checkFrustum(pose,c.projection(aspect>0 ? aspect : c.aspect())*c.view,match,true));
                    promise.setProgressValue(i+1);
                }
            } catch (...) {
                out.error = QStringLiteral("第 %1 个采样点读取失败，未生成报告").arg(out.frames.size()+1);
                out.frames.clear();
            }
            promise.addResult(std::move(out));
        }));
    }

    void summarize()
    {
        const QStringList names = {QString(),QStringLiteral("部分切边"),QStringLiteral("有网格完全出框"),
            QStringLiteral("全部出框"),QStringLiteral("没有匹配的网格")};
        canvas->trail = report;
        hasTrack = std::any_of(report.cbegin(),report.cend(),[](const ViewCheck& check){return check.tracked;});
        int runs = 0, affected = 0;
        for (int i=0;i<report.size();) {
            const int level=report[i].issue();
            int j=i+1;
            while (j<report.size() && report[j].issue()==level) ++j;
            if (level) {
                ++runs; affected += j-i;
                if (runs<=2000) findings->addItem(QStringLiteral("%1 – %2 帧    ·    %3")
                    .arg(first+i).arg(first+j-1).arg(names[level]),i);
            }
            i=j;
        }
        findings->setItemText(0,affected ? QStringLiteral("%1 / %2 帧需查看    ·    %3 段%4")
            .arg(affected).arg(report.size()).arg(runs).arg(runs>2000 ? QStringLiteral("（列出前 2000 段）") : QString())
            : QStringLiteral("已检查 %1 帧，全部在画内").arg(report.size()));
    }

    void exportCsv()
    {
        if (report.isEmpty()) return;
        const bool background = qApp->property("cgplay.automationBackground").toBool();
        const auto file = background ? property("automationCsv").toString() :
            QFileDialog::getSaveFileName(this,QStringLiteral("保存取景检查表"),QStringLiteral("framing.csv"),QStringLiteral("CSV (*.csv)"));
        if (file.isEmpty()) return;
        QSaveFile out(file);
        bool ok = file.endsWith(".csv",Qt::CaseInsensitive) && out.open(QIODevice::WriteOnly);
        const QByteArray header("source_frame,plate_frame,meshes,fully_outside,vertices,inside,inside_percent,center_x,center_y,status\n");
        if (ok) ok = out.write(header) == header.size();
        const QList<QByteArray> labels{"in","partial","mesh_out","all_out","no_match"};
        for (int i=0;ok && i<report.size();++i) {
            const auto& v=report[i];
            const auto movieFrame = src.movie ? qRound64(i/rate->value()*src.movie->fps)+offset->value() : -1;
            const auto plate = src.movie && movieFrame >= 0 && movieFrame < src.movie->frames ?
                QByteArray::number(movieFrame+1) : QByteArray();
            const auto row = QByteArray::number(first+i)+','+plate+','+QByteArray::number(v.matched)+','+
                QByteArray::number(v.outside)+','+QByteArray::number(v.total)+','+QByteArray::number(v.inside)+','+
                (v.total ? QByteArray::number(100.*v.inside/v.total,'f',3) : QByteArray())+','+
                (v.tracked ? QByteArray::number(v.x,'f',7) : QByteArray())+','+
                (v.tracked ? QByteArray::number(v.y,'f',7) : QByteArray())+','+labels[v.issue()]+'\n';
            ok = out.write(row)==row.size();
        }
        notice->setText(ok && out.commit() ? QStringLiteral("已导出取景检查表    ·    ")+QFileInfo(file).fileName()
            : QStringLiteral("未写入，请选择可写入的 .csv 文件"));
    }

    QFutureWatcher<Report>* scanning = nullptr;
    QVector<ViewCheck> report;
    QComboBox *gate, *findings;
    QPushButton *scan,*csv;
    QLineEdit* filter;
    QCheckBox *outside,*trajectory;
    QStringListModel* meshNames;
    bool hasTrack = false;
    Sources src;
    QLineEdit* paths[3]{};
    int serials[3]{};
    int setupTicket = 0, restoreCamera = -2;
    QAction* sourceClock;
    QMenu* units;
    QComboBox *camera, *mode;
    QSlider *line, *blend;
    QSpinBox *number, *offset;
    QDoubleSpinBox* rate;
    GateView* canvas;
    QPushButton* play;
    QLabel* notice;
    QTimer timer;
    QElapsedTimer clock;
    int first = 0, startTick = 0, revision = 0;
    double timelineRate = 24.;
    bool pending = false, refreshSources = false, resample = false;
};

} // namespace

void enableSceneDrop(QWidget* target, QWidget* owner, std::weak_ptr<IPlaybackService> current)
{
    // Ordinary media drops continue through the existing single-file player.
    class DropHandler final : public QObject
    {
    public:
        DropHandler(QWidget* target, QWidget* owner, std::weak_ptr<IPlaybackService> service) :
            QObject(target), window(owner), playback(std::move(service)) { target->installEventFilter(this); }
    private:
        bool eventFilter(QObject*, QEvent* e) override
        {
            if (e->type()!=QEvent::Drop || !window) return false;
            auto* drop = static_cast<QDropEvent*>(e);
            const auto* data = drop->mimeData();
            if (!data || !data->hasUrls()) return false;
            for (const auto& url : data->urls()) {
                if (!url.isLocalFile() || !isScenePath(url.toLocalFile())) continue;
                auto* inspector = static_cast<Workspace*>(showWorkspace(window,{},playback));
                if (!inspector->loadDrop(data)) return false;
                drop->acceptProposedAction();
                return true;
            }
            return false;
        }
        QPointer<QWidget> window;
        std::weak_ptr<IPlaybackService> playback;
    };
    if (target && owner) new DropHandler(target,owner,std::move(current));
}

bool isScenePath(const QString& path)
{
    const auto type = QFileInfo(path).suffix().toLower();
    return type == "abc" || type == "fbx" || type == "obj" || type == "cgshot";
}

QDialog* showWorkspace(QWidget* owner, const QString& scene, std::weak_ptr<IPlaybackService> current)
{
    auto* dlg = dynamic_cast<Workspace*>(owner->findChild<QDialog*>(QStringLiteral("ShotWorkspace")));
    if (!dlg || !dlg->isVisible()) {
        if (dlg) dlg->setObjectName(QString());
        dlg = new Workspace(owner);
    }
    dlg->active=std::move(current);
    const bool hidden = qApp->property("cgplay.automationBackground").toBool();
    if (hidden) {
        dlg->setAttribute(Qt::WA_DontShowOnScreen);
        dlg->setAttribute(Qt::WA_ShowWithoutActivating);
    }
    dlg->show();
    if (!hidden) { dlg->raise(); dlg->activateWindow(); }
    if (!scene.isEmpty()) dlg->load(scene,Geometry);
    return dlg;
}

} // namespace cgplay::shot
