#ifdef CGPLAY_SHOT_IO
#include <Alembic/AbcCoreOgawa/All.h>
#include <Alembic/AbcGeom/All.h>
#include <ufbx.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}
#endif
#include "ShotModel.h"

#include <QFileInfo>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <deque>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace cgplay::shot {
namespace {
[[noreturn]] void invalid(const char* why) { throw std::runtime_error(why); }

bool finite(const QVector3D& p)
{
    return std::isfinite(p.x()) && std::isfinite(p.y()) && std::isfinite(p.z());
}

QMatrix4x4 cameraView(const QMatrix4x4& world)
{
    const auto eye = world.map(QVector3D());
    const auto forward = world.mapVector(QVector3D(0, 0, -1)).normalized();
    const auto up = world.mapVector(QVector3D(0, 1, 0)).normalized();
    if (!finite(eye) || !finite(forward) || !finite(up) || QVector3D::crossProduct(forward, up).isNull())
        invalid("相机变换无效");
    QMatrix4x4 result;
    result.lookAt(eye, eye + forward, up);
    return result;
}

void finishCamera(Camera& cam)
{
    if (!(std::isfinite(cam.aspect()) && cam.aspect() > .01f && cam.aspect() < 100.f &&
          cam.left < cam.right && cam.bottom < cam.top)) invalid("相机画幅参数无效");
    if (!(cam.nearClip > 0.f && std::isfinite(cam.nearClip))) cam.nearClip = .01f;
    if (!(cam.farClip > cam.nearClip && std::isfinite(cam.farClip))) cam.farClip = cam.nearClip + 100000.f;
}
} // namespace

float Camera::aspect() const { return (right - left) / (top - bottom); }

QMatrix4x4 Camera::projection(float gateAspect) const
{
    // Horizontal fit preserves the film width and optical center for plates
    // whose height differs from the camera's original sensor gate.
    const float middle = (bottom + top) * .5f;
    const float half = (right - left) * .5f / gateAspect;
    QMatrix4x4 result;
    if (ortho) result.ortho(left, right, middle - half, middle + half, nearClip, farClip);
    else result.frustum(left * nearClip, right * nearClip, (middle - half) * nearClip,
        (middle + half) * nearClip, nearClip, farClip);
    return result;
}

void Pose::vertex(const QVector3D& p)
{
    if (!finite(p)) invalid("模型含非有限坐标");
    if (vertices.size() >= 16000000) invalid("单帧顶点过多，请使用代理模型");
    if (vertices.empty()) min = max = p;
    for (int k = 0; k < 3; ++k) { min[k] = std::min(min[k], p[k]); max[k] = std::max(max[k], p[k]); }
    vertices.push_back(p);
}

void Pose::triangle(quint32 a, quint32 b, quint32 c)
{
    if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size()) invalid("面索引超出顶点范围");
    if (indices.size() >= 48000000) invalid("单帧面数过多，请使用代理模型");
    indices.push_back(a); indices.push_back(b); indices.push_back(c);
}

#ifdef CGPLAY_SHOT_IO
namespace {
namespace Abc = Alembic::Abc;
namespace Geom = Alembic::AbcGeom;

class AlembicModel final : public Model
{
public:
    explicit AlembicModel(const QString& name)
        : stream(std::filesystem::path(name.toStdWString()), std::ios::binary)
    {
        if (!stream) invalid("无法读取 Alembic 文件");
        char signature[5]{};
        stream.read(signature, 5);
        if (!stream || std::string(signature, 5) != "Ogawa") invalid("需要 Ogawa 格式的 Alembic 缓存");
        stream.seekg(0);
        Alembic::AbcCoreOgawa::ReadArchive reader(std::vector<std::istream*>{&stream});
        archive = Abc::IArchive(reader, name.toStdString());
        scan(archive.getTop(), 0);
        if (!hasShapes) invalid("ABC 中没有可用的网格或相机");
    }

    void evaluate(double t, Pose& pose, bool camerasOnly) override
    {
        walk(archive.getTop(), QMatrix4x4(), Abc::ISampleSelector(t, Abc::ISampleSelector::kNearIndex), pose, camerasOnly);
    }

private:
    std::ifstream stream;
    Abc::IArchive archive;
    bool hasShapes = false;
    int nodes = 0;

    template<class Schema>
    void timing(const Schema& schema)
    {
        const auto n = schema.getNumSamples();
        if (n < 2) return;
        const auto sampling = schema.getTimeSampling();
        const double first = sampling->getSampleTime(0), last = sampling->getSampleTime(n - 1);
        if (!(std::isfinite(first) && std::isfinite(last) && last > first)) return;
        const double rate = (n - 1) / (last - first);
        if (!time.animated()) time = {first, last, rate};
        else {
            time.start = std::min(first, time.start);
            time.end = std::max(last, time.end);
            time.fps = std::max(time.fps, rate);
        }
    }

    void scan(const Abc::IObject& o, int depth)
    {
        if (depth > 256 || ++nodes > 500000) invalid("ABC 层级过大");
        const auto& h = o.getHeader();
        if (Geom::IXform::matches(h)) timing(Geom::IXform(o, Abc::kWrapExisting).getSchema());
        else if (Geom::IPolyMesh::matches(h)) { hasGeometry = hasShapes = true; timing(Geom::IPolyMesh(o, Abc::kWrapExisting).getSchema()); }
        else if (Geom::ISubD::matches(h)) { hasGeometry = hasShapes = true; timing(Geom::ISubD(o, Abc::kWrapExisting).getSchema()); }
        else if (Geom::ICamera::matches(h)) { hasShapes = true; timing(Geom::ICamera(o, Abc::kWrapExisting).getSchema()); }
        for (size_t i = 0; i < o.getNumChildren(); ++i) scan(o.getChild(i), depth + 1);
    }

    template<class Sample>
    static void mesh(const Sample& sample, const QMatrix4x4& world, const QString& name, Pose& p)
    {
        const auto vertices = sample.getPositions();
        const auto counts = sample.getFaceCounts();
        const auto indices = sample.getFaceIndices();
        if (!vertices || !counts || !indices || !vertices->size()) return;
        Mesh object{name, static_cast<quint32>(p.vertices.size()), static_cast<quint32>(vertices->size())};
        for (size_t i = 0; i < vertices->size(); ++i) {
            const auto& v = (*vertices)[i];
            p.vertex(world.map(QVector3D(v.x, v.y, v.z)));
        }
        if (p.pointsOnly) { p.objects.push_back(object); return; }
        size_t cursor = 0;
        auto at = [&](size_t j) {
            const auto index = (*indices)[cursor + j];
            if (index < 0 || static_cast<size_t>(index) >= vertices->size()) invalid("ABC 顶点索引无效");
            return object.first + static_cast<quint32>(index);
        };
        for (size_t face = 0; face < counts->size(); ++face) {
            const auto count = (*counts)[face];
            if (count < 0 || static_cast<size_t>(count) > indices->size() - cursor) invalid("ABC 面拓扑无效");
            for (int i = 2; i < count; ++i) p.triangle(at(0), at(i - 1), at(i));
            cursor += count;
        }
        p.objects.push_back(object);
    }

    void walk(const Abc::IObject& o, QMatrix4x4 world, const Abc::ISampleSelector& sample, Pose& p, bool camerasOnly)
    {
        const auto& h = o.getHeader();
        if (Geom::IXform::matches(h)) {
            const auto value = Geom::IXform(o, Abc::kWrapExisting).getSchema().getValue(sample);
            const auto matrix = value.getMatrix();
            QMatrix4x4 local;
            for (int row = 0; row < 4; ++row)
                for (int col = 0; col < 4; ++col) local(row, col) = float(matrix[col][row]);
            world = value.getInheritsXforms() ? world * local : local;
        } else if (Geom::ICamera::matches(h)) {
            auto value = Geom::ICamera(o, Abc::kWrapExisting).getSchema().getValue(sample);
            Camera cam;
            cam.name = QString::fromStdString(o.getFullName());
            cam.view = cameraView(world);
            cam.lens = float(value.getFocalLength());
            double t, b, l, r;
            value.getScreenWindow(t, b, l, r);
            const double scale = value.getHorizontalAperture() * 5. / cam.lens;
            cam.left = float(l * scale); cam.right = float(r * scale);
            cam.bottom = float(b * scale); cam.top = float(t * scale);
            cam.nearClip = float(value.getNearClippingPlane());
            cam.farClip = float(value.getFarClippingPlane());
            finishCamera(cam);
            p.cameras.push_back(cam);
        } else if (!camerasOnly && (Geom::IPolyMesh::matches(h) || Geom::ISubD::matches(h)) &&
                   !Geom::IsAncestorInvisible(o, sample)) {
            const auto name = QString::fromStdString(o.getFullName());
            if (Geom::IPolyMesh::matches(h))
                mesh(Geom::IPolyMesh(o, Abc::kWrapExisting).getSchema().getValue(sample), world, name, p);
            else mesh(Geom::ISubD(o, Abc::kWrapExisting).getSchema().getValue(sample), world, name, p);
        }
        for (size_t i = 0; i < o.getNumChildren(); ++i) walk(o.getChild(i), world, sample, p, camerasOnly);
    }
};

struct SceneDeleter { void operator()(ufbx_scene* s) const { ufbx_free_scene(s); } };
using Scene = std::unique_ptr<ufbx_scene, SceneDeleter>;

class FbxModel final : public Model
{
public:
    explicit FbxModel(const QString& name)
    {
        ufbx_load_opts opts{};
        opts.ignore_embedded = true;
        opts.load_external_files = false;
        opts.node_depth_limit = 256;
        opts.target_axes = ufbx_axes_right_handed_y_up;
        opts.target_camera_axes = ufbx_axes_right_handed_y_up;
        opts.target_unit_meters = 1.;
        opts.evaluate_skinning = true;
        opts.temp_allocator.memory_limit = 1024ull * 1024 * 1024;
        opts.result_allocator.memory_limit = 2ull * 1024 * 1024 * 1024;
        ufbx_error error{};
        scene.reset(ufbx_load_file(name.toUtf8().constData(), &opts, &error));
        if (!scene) invalid("FBX / OBJ 读取失败，请检查格式和文件完整性");
        if (!scene->meshes.count && !scene->cameras.count) invalid("未找到网格和相机");
        hasGeometry = scene->meshes.count != 0;
        const auto* anim = scene->anim;
        const double fps = scene->settings.frames_per_second;
        time = {anim->time_begin, anim->time_end, fps > 0 ? fps : 24.};
    }

    void evaluate(double seconds, Pose& pose, bool camerasOnly) override
    {
        ufbx_evaluate_opts opts{};
        opts.evaluate_skinning = !camerasOnly;
        ufbx_error error{};
        Scene sample;
        if (time.animated()) {
            sample.reset(ufbx_evaluate_scene(scene.get(), scene->anim, seconds, &opts, &error));
            if (!sample) invalid("无法计算这一帧的 FBX 骨骼或几何变换");
        }
        const auto* current = sample ? sample.get() : scene.get();
        for (const auto* node : current->nodes) {
            const QString name = QString::fromUtf8(node->name.data, qsizetype(node->name.length));
            if (const auto* camera = node->camera) {
                Camera cam;
                cam.name = name;
                QMatrix4x4 world;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 4; ++c) world(r,c) = float(node->node_to_world.v[c * 3 + r]);
                cam.view = cameraView(world);
                cam.ortho = camera->projection_mode == UFBX_PROJECTION_MODE_ORTHOGRAPHIC;
                cam.lens = float(camera->focal_length_mm);
                const float x = float(camera->projection_plane.x), y = float(camera->projection_plane.y);
                const float tx = !cam.ortho && cam.lens > 0 ? float(ufbx_find_real(&camera->props, "FilmOffsetX", 0.) * 25.4 / cam.lens) : 0.f;
                const float ty = !cam.ortho && cam.lens > 0 ? float(ufbx_find_real(&camera->props, "FilmOffsetY", 0.) * 25.4 / cam.lens) : 0.f;
                cam.left = tx - x; cam.right = tx + x; cam.bottom = ty - y; cam.top = ty + y;
                // ufbx converts the root transform to metres. Camera clip
                // distances remain in the source file's world units.
                const auto units = float(scene->settings.original_unit_meters);
                cam.nearClip = float(camera->near_plane) * units;
                cam.farClip = float(camera->far_plane) * units;
                finishCamera(cam);
                pose.cameras.push_back(cam);
            }
            const auto* mesh = node->mesh;
            if (camerasOnly || !mesh || !node->visible || !mesh->num_triangles) continue;
            if (mesh->num_vertices > 16000000 || mesh->num_triangles > 16000000) invalid("模型超出单帧预览预算");
            Mesh object{name, static_cast<quint32>(pose.vertices.size()), static_cast<quint32>(mesh->num_vertices)};
            for (size_t i = 0; i < mesh->num_vertices; ++i) {
                const auto index = mesh->vertex_first_index.data[i];
                const bool have = index < mesh->skinned_position.indices.count;
                auto v = have ? ufbx_get_vertex_vec3(&mesh->skinned_position, index) : mesh->vertices.data[i];
                if (!have || mesh->skinned_is_local) v = ufbx_transform_position(&node->geometry_to_world, v);
                pose.vertex({float(v.x),float(v.y),float(v.z)});
            }
            if (pose.pointsOnly) { pose.objects.push_back(object); continue; }
            std::vector<uint32_t> triangles(mesh->max_face_triangles * 3);
            for (auto face : mesh->faces) {
                if (face.num_indices < 3) continue;
                const size_t count = ufbx_triangulate_face(triangles.data(), triangles.size(), mesh, face);
                auto at = [&](size_t j) { return object.first + mesh->vertex_indices.data[triangles[j]]; };
                for (size_t i = 0; i < count * 3; i += 3) pose.triangle(at(i), at(i + 1), at(i + 2));
            }
            pose.objects.push_back(object);
        }
    }
private:
    Scene scene;
};

// Decode only the requested plate. Forward steps reuse the decoder and
// nearby backward steps reuse the small frame cache instead of reopening MOV.
class Movie final : public Plate
{
public:
    ~Movie() override
    {
        sws_freeContext(convert);
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
    }

    void load(const QString& fileName)
    {
        const auto file = QFileInfo(fileName);
        if (!file.isFile() || !QStringList{"mov","mp4","m4v","mxf","mkv","avi","webm"}.contains(file.suffix().toLower()))
            invalid("请选择本地 MOV、MP4、MXF、MKV、AVI 或 WebM");
        AVDictionary* options = nullptr;
        av_dict_set(&options, "protocol_whitelist", "file", 0);
        av_dict_set(&options, "format_whitelist", "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,mxf,avi", 0);
        const int opened = avformat_open_input(&format, file.absoluteFilePath().toUtf8().constData(), nullptr, &options);
        av_dict_free(&options);
        if (opened < 0 || avformat_find_stream_info(format,nullptr) < 0) invalid("无法读取参考视频");
        const AVCodec* decoder = nullptr;
        track = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
        if (track < 0 || !decoder) invalid("没有可解码的视频流");
        stream = format->streams[track];
        codec = avcodec_alloc_context3(decoder);
        if (!codec || avcodec_parameters_to_context(codec,stream->codecpar) < 0) invalid("无法初始化视频参数");
        codec->thread_count = 4;
        codec->max_pixels = 134217728;
        if (avcodec_open2(codec,decoder,nullptr) < 0 || codec->width <= 0 || codec->height <= 0)
            invalid("无法解码参考视频");
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!frame || !packet) invalid("视频缓冲区分配失败");
        fps = av_q2d(av_guess_frame_rate(format,stream,nullptr));
        if (!std::isfinite(fps) || fps < .01 || fps > 1000.) invalid("无法确认参考视频帧率");
        auto sar = av_guess_sample_aspect_ratio(format,stream,nullptr);
        aspect = double(codec->width) / codec->height * (sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.);
        if (!(aspect >= .01 && aspect <= 100)) invalid("参考视频的画幅比例无效");
        const double sec = stream->duration > 0 ? stream->duration * av_q2d(stream->time_base)
            : format->duration > 0 ? double(format->duration) / AV_TIME_BASE : 0.;
        frames = int(std::clamp(stream->nb_frames > 0 ? double(stream->nb_frames) : std::round(sec * fps), 0., 100000000.));
        origin = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
        path = fileName;
    }

    QImage imageAt(int index) override
    {
        if (index < 0 || (frames && index >= frames)) return {};
        for (const auto& f : cache) if (f.first == index) return f.second;
        if (index <= last || index > last + 12 || eof) {
            const auto stamp = origin + av_rescale_q(index, av_inv_q(av_d2q(fps, 100000)), stream->time_base);
            if (av_seek_frame(format, track, stamp, AVSEEK_FLAG_BACKWARD) < 0) invalid("参考视频跳转失败");
            avcodec_flush_buffers(codec);
            av_packet_unref(packet);
            eof = false;
            last = -1;
        }
        while (true) {
            const auto status = avcodec_receive_frame(codec, frame);
            if (status == AVERROR_EOF) return {};
            if (status == AVERROR(EAGAIN)) {
                if (eof) return {};
                for (;;) {
                    av_packet_unref(packet);
                    if (av_read_frame(format,packet) < 0) { eof = true; break; }
                    if (packet->stream_index == track) break;
                }
                if (avcodec_send_packet(codec, eof ? nullptr : packet) < 0) invalid("参考视频解码失败");
                continue;
            }
            if (status < 0) invalid("参考视频帧损坏");
            const auto pts = frame->best_effort_timestamp;
            last = pts == AV_NOPTS_VALUE ? last + 1 :
                qRound((pts - origin) * av_q2d(stream->time_base) * fps);
            if (last < index) continue;
            const auto bound = QSize(frame->width,frame->height).scaled(1600,900,Qt::KeepAspectRatio);
            const QSize size(qMin(bound.width(),frame->width), qMin(bound.height(),frame->height));
            QImage image(size,QImage::Format_RGBA8888);
            if (image.isNull()) invalid("参考视频帧尺寸无效");
            convert = sws_getCachedContext(convert,frame->width,frame->height,AVPixelFormat(frame->format),
                size.width(),size.height(),AV_PIX_FMT_RGBA,SWS_BILINEAR,nullptr,nullptr,nullptr);
            if (!convert) invalid("无法转换参考视频颜色");
            const int cs = frame->colorspace == AVCOL_SPC_BT709 ? SWS_CS_ITU709 :
                frame->colorspace == AVCOL_SPC_BT2020_NCL ? SWS_CS_BT2020 : SWS_CS_DEFAULT;
            const auto* coeff = sws_getCoefficients(cs);
            sws_setColorspaceDetails(convert,coeff,frame->color_range == AVCOL_RANGE_JPEG,coeff,1,0,1<<16,1<<16);
            uint8_t* target[] = {image.bits(), nullptr, nullptr, nullptr};
            int stride[] = {int(image.bytesPerLine()),0,0,0};
            if (sws_scale(convert,frame->data,frame->linesize,0,frame->height,target,stride) != size.height())
                invalid("参考帧转换失败");
            cache.emplace_back(index,image);
            if (cache.size() > 8) cache.pop_front();
            return image;
        }
    }
private:
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVStream* stream = nullptr;
    SwsContext* convert = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    int track = -1, last = -1;
    int64_t origin = 0;
    bool eof = false;
    std::deque<std::pair<int,QImage>> cache;
};
} // namespace
#endif

std::shared_ptr<Model> Model::open(const QString& filename)
{
#ifdef CGPLAY_SHOT_IO
    if (!QFileInfo(filename).isFile()) invalid("请选择本地模型或相机文件");
    const auto suffix = QFileInfo(filename).suffix().toLower();
    std::shared_ptr<Model> model;
    if (suffix == "abc") model = std::make_shared<AlembicModel>(filename);
    else if (suffix == "fbx" || suffix == "obj") model = std::make_shared<FbxModel>(filename);
    else invalid("请选择 ABC、FBX 或 OBJ 文件");
    auto& t = model->time;
    if (!std::isfinite(t.start) || !std::isfinite(t.end) || std::abs(t.start) > 1.e8 || std::abs(t.end) > 1.e8)
        invalid("无效的动画时间范围");
    if (!std::isfinite(t.fps) || t.fps <= 0. || t.fps > 1000.) t.fps = 24.;
    model->path = filename;
    return model;
#else
    Q_UNUSED(filename);
    invalid("此构建未启用三维镜头检查组件");
#endif
}

std::shared_ptr<Plate> Plate::open(const QString& filename)
{
#ifdef CGPLAY_SHOT_IO
    auto result = std::make_shared<Movie>();
    result->load(filename);
    return result;
#else
    Q_UNUSED(filename);
    invalid("此构建未启用参考视频组件");
#endif
}

} // namespace cgplay::shot
