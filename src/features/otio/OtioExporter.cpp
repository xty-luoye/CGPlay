// CGPlay OtioExporter.cpp

#include "OtioExporter.h"
#include "common/MediaOutputGuard.h"
#include "playlist/PlaylistModel.h"

#include <opentimelineio/timeline.h>
#include <opentimelineio/track.h>
#include <opentimelineio/stack.h>
#include <opentimelineio/clip.h>
#include <opentimelineio/composition.h>
#include <opentimelineio/externalReference.h>
#include <opentimelineio/imageSequenceReference.h>
#include <opentimelineio/serialization.h>
#include <opentime/rationalTime.h>
#include <opentime/timeRange.h>

#include <QFileInfo>
#include <QDir>
#include <QRegularExpression>
#include <QDebug>
#include <QSaveFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QFutureWatcher>
#include <QtConcurrentRun>
#include <map>
#include <algorithm>
#include <cmath>

namespace cgplay {

namespace OTIO = opentimelineio::OPENTIMELINEIO_VERSION;
namespace opentime = opentime::OPENTIME_VERSION;

void OtioExporter::exportAsync(const QString& path, PlaylistModel* model, std::function<void(QString)> done)
{
    std::vector<ShotItem> rows;
    rows.reserve(model->rowCount());
    for (int i = 0; i < model->rowCount(); ++i) {
        rows.push_back(model->shotAt(i));
        rows.back().thumbnail = {};
    }
    auto* watcher = new QFutureWatcher<QString>(model);
    QObject::connect(watcher, &QFutureWatcher<QString>::finished, model, [watcher, done] {
        watcher->deleteLater();
        done(watcher->result());
    });
    watcher->setFuture(QtConcurrent::run([path, rows = std::move(rows)] {
        try {
            OtioExporter writer;
            if (writer.exportShotsToFile(path, rows)) return QString();
            if (!writer.errorString().isEmpty()) return writer.errorString();
        } catch (...) {}
        return QStringLiteral("无法写入 OTIO 文件，请检查保存位置。");
    }));
}

bool OtioExporter::exportToFile(const QString& otioPath, PlaylistModel* model,
                                 const QString& timelineName)
{
    _errorString.clear();
    if (!model || model->rowCount() == 0) {
        _errorString = QStringLiteral("播放列表为空，无法导出 OTIO。");
        return false;
    }

    std::vector<ShotItem> shots;
    for (int i = 0; i < model->rowCount(); ++i)
        shots.push_back(model->shotAt(i));

    return exportShotsToFile(otioPath, shots, timelineName);
}

bool OtioExporter::exportShotsToFile(const QString& otioPath,
                                      const std::vector<ShotItem>& shots,
                                      const QString& timelineName)
{
    _errorString.clear();
    if (shots.empty()) {
        _errorString = QStringLiteral("播放列表为空，无法导出 OTIO。");
        return false;
    }
    MediaOutputGuard guard(otioPath);
    // Reject incomplete rows before constructing or writing any output. A
    // freshly imported row only has placeholder frame/FPS values until probed.
    for (const auto& shot : shots) {
        if (!shot.isMetadataReady() || shot.path.trimmed().isEmpty() || shot.lastFrame < shot.firstFrame ||
            !std::isfinite(shot.fps) || qint64(shot.lastFrame) - shot.firstFrame >= INT_MAX) {
            _errorString = QStringLiteral("媒体信息尚未读取完成或读取失败，无法导出 OTIO：%1。请等待读取完成，或移除无法读取的条目后重试。")
                .arg(shot.name.isEmpty() ? shot.path : shot.name);
            return false;
        }
        const QFileInfo file(shot.path);
        const QString ext = file.suffix().toLower();
        const bool image = ext == "exr" || ext == "dpx" || ext == "tif" || ext == "tiff" ||
            ext == "png" || ext == "jpg" || ext == "jpeg";
        static const QRegularExpression sequencePattern(QStringLiteral("^(.*?)([0-9]+)(\\.[^.]+)$"));
        const bool sequence = shot.otioSequence || (image && shot.otioTrack < 0 && shot.lastFrame > shot.firstFrame);
        const bool conflict = guard.conflicts(shot.path, shot.otioClip, sequence);
        if (conflict) {
            _errorString = QStringLiteral("导出目标与源素材冲突，请选择其他路径：%1").arg(otioPath);
            return false;
        }
        if (sequence && shot.otioClip.isEmpty() && !sequencePattern.match(file.fileName()).hasMatch()) {
            _errorString = QStringLiteral("无法识别序列帧号：%1").arg(shot.path);
            return false;
        }
    }

    // Imported clips already have a normalized OTIO representation. Only
    // construct a library graph when the list also contains fresh media.
    std::vector<std::vector<const ShotItem*>> groups;
    std::map<std::pair<int, QString>, size_t> byTrack;
    bool imported = false, fresh = false;
    for (const auto& shot : shots) {
        const auto kind = shot.trackKind.isEmpty() ? QStringLiteral("Video") : shot.trackKind;
        const auto [it, added] = byTrack.emplace(std::make_pair(shot.otioTrack, kind), groups.size());
        if (added) groups.emplace_back();
        groups[it->second].push_back(&shot);
        if (shot.otioClip.isEmpty()) fresh = true;
        else imported = true;
    }
    QByteArray bytes;
    if (fresh) {
        // Determine global FPS from first valid shot
        double globalFps = 24.0;
        for (const auto& s : shots) {
            if (s.fps > 0.0) { globalFps = s.fps; break; }
        }

        opentime::RationalTime globalStart(0.0, globalFps);

        // OTIO owns child objects; retain the root for this export and release the
        // entire graph afterwards, including when serialization fails.
        QString tName = timelineName.isEmpty() ? "CGPlay Timeline" : timelineName;
        OTIO::SerializableObject::Retainer<OTIO::Timeline> timeline(
            new OTIO::Timeline(tName.toStdString(), std::make_optional(globalStart)));

        // Stack
        auto* stack = new OTIO::Stack("Stack");

        std::map<std::pair<int, QString>, OTIO::Track*> tracks;
        timeline->set_tracks(stack);

        for (const auto& shot : shots) {
            const auto kind = shot.trackKind.isEmpty() ? QStringLiteral("Video") : shot.trackKind;
            auto& track = tracks[{shot.otioTrack, kind}];
            if (!track) {
                const auto name = shot.otioTrack < 0 && shot.trackName.isEmpty() ? kind : shot.trackName;
                track = new OTIO::Track(name.toStdString(), std::nullopt, kind.toStdString(), OTIO::AnyDictionary());
                stack->append_child(track);
            }
            QFileInfo fi(shot.path);
            double shotRate = shot.fps > 0.0 ? shot.fps : globalFps;
            bool isSequence = (shot.lastFrame > shot.firstFrame);

            QString ext = fi.suffix().toLower();
            bool isImageSeq = (ext == "exr" || ext == "dpx" || ext == "tif" ||
                               ext == "tiff" || ext == "png" || ext == "jpg" ||
                               ext == "jpeg");

            OTIO::MediaReference* mediaRef = nullptr;

            const bool sequence = shot.otioSequence || (shot.otioTrack < 0 && isImageSeq && isSequence);
            if (sequence && shot.otioClip.isEmpty()) {
                static const QRegularExpression pattern(QStringLiteral("^(.*?)([0-9]+)(\\.[^.]+)$"));
                const auto match = pattern.match(fi.fileName());
                const std::string dirPath = (fi.absolutePath() + QLatin1Char('/')).toStdString();
                const std::string prefix = match.captured(1).toStdString();
                const std::string suffix = match.captured(3).toStdString();
                const int padding = match.captured(2).size();

                mediaRef = new OTIO::ImageSequenceReference(
                    dirPath, prefix, suffix,
                    shot.firstFrame, 1, shotRate, padding,
                    OTIO::ImageSequenceReference::MissingFramePolicy::error);
            } else {
                mediaRef = new OTIO::ExternalReference(shot.path.toStdString());
            }

            int duration = shot.frameCount() > 0 ? shot.frameCount() : 1;
            opentime::TimeRange sourceRange(
                opentime::RationalTime(sequence ? 0.0 : shot.firstFrame, shotRate),
                opentime::RationalTime(static_cast<double>(duration), shotRate));

            auto* clip = new OTIO::Clip(
                shot.name.toStdString(),
                mediaRef,
                std::make_optional(sourceRange));

            track->append_child(clip);
        }

        OTIO::ErrorStatus error;
        const auto data = timeline->to_json_string(&error, nullptr, 4);
        if (data.empty() || error.outcome != OTIO::ErrorStatus::OK) {
            _errorString = QString::fromStdString(error.full_description);
            return false;
        }
        bytes = QByteArray::fromStdString(data);
    }
    if (imported) {
        auto root = QJsonDocument::fromJson(bytes).object();
        auto stackJson = root["tracks"].toObject();
        auto trackList = stackJson["children"].toArray();
        if (fresh && trackList.size() != groups.size()) return false;
        bool headerSet = false;
        QJsonArray outputTracks;
        for (size_t i = 0; i < groups.size(); ++i) {
            auto trackJson = trackList.at(i).toObject();
            const auto generated = trackJson["children"].toArray();
            QJsonArray clips;
            if (fresh && generated.size() != groups[i].size()) return false;
            for (size_t j = 0; j < groups[i].size(); ++j) {
                const auto& item = *groups[i][j];
                if (item.otioClip.isEmpty()) {
                    clips.append(generated.at(j));
                    continue;
                }
                if (!headerSet) {
                    root = item.otioTimeline;
                    stackJson = item.otioStack;
                    if (!timelineName.isEmpty()) root["name"] = timelineName;
                    headerSet = true;
                }
                trackJson = item.otioTrackData;
                auto clip = item.otioClip;
                auto refs = clip["media_references"].toObject();
                const QString key = clip["active_media_reference_key"].toString();
                auto ref = refs.value(key).toObject();
                if (ref.isEmpty() || trackJson.isEmpty() || root.isEmpty() || stackJson.isEmpty()) return false;
                if (!item.otioSequence) ref["target_url"] = item.path;
                refs[key] = ref;
                clip["media_references"] = refs;
                clips.append(clip);
            }
            trackJson["children"] = clips;
            outputTracks.append(trackJson);
        }
        const auto emptyTracks = stackJson.take("_cgplay_empty_tracks").toArray();
        for (const auto& value : emptyTracks) {
            const auto entry = value.toObject();
            outputTracks.insert(std::clamp(entry["index"].toInt(), 0, int(outputTracks.size())), entry["track"]);
        }
        stackJson["children"] = outputTracks;
        root["tracks"] = stackJson;
        bytes = QJsonDocument(root).toJson(QJsonDocument::Compact);
    }
    QSaveFile file(otioPath);
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(bytes) != bytes.size() || !file.commit()) {
        _errorString = file.errorString();
        return false;
    }
    return true;
}

} // namespace cgplay
