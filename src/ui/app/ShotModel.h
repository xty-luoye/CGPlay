#pragma once

#include <QImage>
#include <QMatrix4x4>
#include <QStringList>
#include <QVector3D>
#include <memory>
#include <vector>

namespace cgplay::shot {

struct Timing
{
    double start = 0., end = 0., fps = 24.;
    bool animated() const { return end > start; }
};

struct Camera
{
    QString name;
    QMatrix4x4 view;
    float left = -.5f, right = .5f, bottom = -.28125f, top = .28125f;
    float nearClip = .01f, farClip = 10000.f, lens = 0;
    bool ortho = false;
    float aspect() const;
    QMatrix4x4 projection(float gateAspect) const;
};

struct Mesh
{
    QString name;
    quint32 first = 0, count = 0;
};

struct Pose
{
    bool pointsOnly = false;
    std::vector<QVector3D> vertices;
    std::vector<quint32> indices;
    std::vector<Mesh> objects;
    std::vector<Camera> cameras;
    QVector3D min, max;
    void vertex(const QVector3D&);
    void triangle(quint32 a, quint32 b, quint32 c);
};

class Model
{
public:
    virtual ~Model() = default;
    QString path;
    Timing time;
    bool hasGeometry = false;
    static std::shared_ptr<Model> open(const QString&);
    // A reader is used by one serialized worker at a time.
    virtual void evaluate(double seconds, Pose& frame, bool camerasOnly = false) = 0;
};

class Plate
{
public:
    virtual ~Plate() = default;
    QString path;
    double fps = 24., aspect = 16. / 9.;
    int frames = 0;
    static std::shared_ptr<Plate> open(const QString&);
    virtual QImage imageAt(int frame) = 0;
};

} // namespace cgplay::shot
