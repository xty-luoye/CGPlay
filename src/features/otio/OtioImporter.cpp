// CGPlay OtioImporter.cpp

#include "OtioImporter.h"
#include "playlist/PlaylistModel.h"

#include <opentimelineio/timeline.h>
#include <opentimelineio/track.h>
#include <opentimelineio/stack.h>
#include <opentimelineio/clip.h>
#include <opentimelineio/composition.h>
#include <opentimelineio/externalReference.h>
#include <opentimelineio/imageSequenceReference.h>
#include <opentimelineio/deserialization.h>
#include <opentime/rationalTime.h>
#include <opentime/timeRange.h>

#include <QFileInfo>
#include <QDir>
#include <QDebug>
#include <QUrl>
#include <QJsonArray>
#include <QJsonDocument>
#include <QFutureWatcher>
#include <QtConcurrentRun>
#include <cmath>
#include <climits>

namespace cgplay {

namespace OTIO = opentimelineio::OPENTIMELINEIO_VERSION;
namespace opentime = opentime::OPENTIME_VERSION;

ShotItem OtioImporter::_clipToShot(const std::string& clipName,
                                    const std::string& mediaPath,
                                    int firstFrame, int lastFrame,
                                    double fps,
                                    const std::string& trackKind)
{
    ShotItem item;
    QString qPath = QString::fromStdString(mediaPath);

    item.path       = qPath;
    item.name       = clipName.empty()
                        ? QString::fromStdString(trackKind) + " - " + QFileInfo(qPath).completeBaseName()
                        : QString::fromStdString(clipName);
    item.firstFrame = firstFrame;
    item.lastFrame  = lastFrame;
    item.format     = PlaylistModel::_detectFormatPublic(qPath);
    item.fps        = fps;
    item.trackKind  = QString::fromStdString(trackKind);

    return item;
}

std::vector<ShotItem> OtioImporter::importFile(const QString& otioPath)
{
    std::vector<ShotItem> shots;

    std::any result;
    OTIO::ErrorStatus error;
    bool ok = OTIO::deserialize_json_from_file(otioPath.toStdString(), &result, &error);

    if (!ok || !result.has_value()) {
        qWarning() << "[OtioImporter] Failed to parse OTIO:"
                    << QString::fromStdString(error.full_description);
        return shots;
    }

    // OpenTimelineIO deserializes a root object into a Retainer so that the
    // object remains managed while callers inspect it.  Keep both retainers
    // alive for the complete import; a raw pointer alone would leave the
    // timeline dangling as soon as the temporary any/retainer is released.
    OTIO::SerializableObject::Retainer<> rootRetainer;
    OTIO::SerializableObject::Retainer<OTIO::Timeline> timelineRetainer;
    auto* timeline = std::any_cast<OTIO::Timeline>(&result);
    if (!timeline) {
        if (auto* retainer = std::any_cast<OTIO::SerializableObject::Retainer<> >(&result)) {
            rootRetainer = *retainer;
            timelineRetainer = OTIO::dynamic_retainer_cast<OTIO::Timeline>(rootRetainer);
            timeline = timelineRetainer.value;
            if (!timeline) {
                qWarning() << "[OtioImporter] OTIO root is not a Timeline";
                return shots;
            }
        } else {
            qWarning() << "[OtioImporter] Unknown OTIO root type";
            return shots;
        }
    }

    OTIO::Stack* stack = timeline->tracks();
    if (!stack) {
        qWarning() << "[OtioImporter] Timeline has no tracks (Stack)";
        return shots;
    }

    double globalRate = 24.0;
    std::optional<opentime::RationalTime> gst = timeline->global_start_time();
    if (gst.has_value()) globalRate = gst->rate();

    auto header = QJsonDocument::fromJson(QByteArray::fromStdString(timeline->to_json_string(&error))).object();
    auto stackData = header.take("tracks").toObject();
    const auto tracks = stackData.take("children").toArray();
    if (error.outcome != OTIO::ErrorStatus::OK || tracks.size() != stack->children().size()) return {};
    QJsonArray emptyTracks;
    for (int i = 0; i < tracks.size(); ++i) {
        const auto t = tracks.at(i).toObject();
        if (t["children"].toArray().isEmpty())
            emptyTracks.append(QJsonObject{{"index", i}, {"track", t}});
    }
    if (!emptyTracks.isEmpty()) stackData["_cgplay_empty_tracks"] = emptyTracks;
    const auto resolve = [&](QString name) {
        if (name.startsWith("file:", Qt::CaseInsensitive)) name = QUrl(name).toLocalFile();
        if (QDir::isRelativePath(name) && QUrl(name).scheme().isEmpty())
            name = QFileInfo(otioPath).absoluteDir().absoluteFilePath(name);
        return name;
    };
    // Iterate tracks
    auto& children = stack->children();
    for (size_t ti = 0; ti < children.size(); ++ti) {
        auto* otioTrack = dynamic_cast<OTIO::Track*>(children[ti].value);
        if (!otioTrack) return {};

        std::string trackKind = otioTrack->kind();

        auto trackData = tracks.at(ti).toObject();
        const auto clips = trackData.take("children").toArray();
        auto& trackChildren = otioTrack->children();
        for (size_t ci = 0; ci < trackChildren.size(); ++ci) {
            auto* clip = dynamic_cast<OTIO::Clip*>(trackChildren[ci].value);
            if (!clip) return {}; // Gaps and transitions cannot be flattened without shifting cuts.

            std::string clipName = clip->name();
            double clipRate = globalRate;
            int firstFrame = 0, lastFrame = 0;

            // Source range
            auto srcRange = clip->source_range();
            if (!srcRange) srcRange = clip->media_reference() ? clip->media_reference()->available_range() : std::nullopt;
            if (!srcRange) return {};
            clipRate = srcRange->start_time().rate();
            if (!std::isfinite(clipRate) || clipRate <= 0 || srcRange->duration().rate() <= 0) return {};
            const double start = srcRange->start_time().value();
            const double duration = srcRange->duration().value_rescaled_to(clipRate);
            if (!std::isfinite(start) || !std::isfinite(duration) ||
                start < 0 || duration < 1 || start + duration > INT_MAX ||
                std::abs(start - std::round(start)) > 1e-6 ||
                std::abs(duration - std::round(duration)) > 1e-6) return {};
            firstFrame = int(std::round(start));
            lastFrame = firstFrame + int(std::round(duration)) - 1;

            // Media reference
            std::string mediaPath;
            auto* extRef = dynamic_cast<OTIO::ExternalReference*>(clip->media_reference());
            auto* seqRef = dynamic_cast<OTIO::ImageSequenceReference*>(clip->media_reference());

            if (extRef) {
                mediaPath = extRef->target_url();
            } else if (seqRef) {
                const int padding = seqRef->frame_zero_padding();
                if (seqRef->frame_step() != 1 || padding < 0 || padding > 32 ||
                    seqRef->start_frame() < 0 || seqRef->start_frame() > INT_MAX - lastFrame ||
                    std::abs(seqRef->rate() - clipRate) > 1e-6) return {};
                firstFrame += seqRef->start_frame();
                lastFrame += seqRef->start_frame();
                const QString number = QString::number(firstFrame).rightJustified(padding, QLatin1Char('0'));
                mediaPath = seqRef->target_url_base() + seqRef->name_prefix() +
                    number.toStdString() + seqRef->name_suffix();
            } else {
                return {};
            }
            QString path = QString::fromStdString(mediaPath);
            if (path.trimmed().isEmpty()) return {};
            if (path.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)) path = QUrl(path).toLocalFile();
            if (path.trimmed().isEmpty()) return {};
            if (QDir::isRelativePath(path) && QUrl(path).scheme().isEmpty())
                path = QFileInfo(otioPath).absoluteDir().absoluteFilePath(path);
            auto shot = _clipToShot(clipName, path.toStdString(), firstFrame, lastFrame, clipRate, trackKind);
            shot.otioTimeline = header;
            shot.otioStack = stackData;
            shot.otioTrackData = trackData;
            shot.otioClip = clips.at(ci).toObject();
            if (shot.otioClip.isEmpty()) return {};
            auto refs = shot.otioClip["media_references"].toObject();
            for (const auto& key : refs.keys()) {
                auto ref = refs.value(key).toObject();
                if (ref.contains("target_url")) {
                    const auto url = ref["target_url"].toString();
                    if (url.trimmed().isEmpty()) return {};
                    ref["target_url"] = resolve(url);
                } else if (ref.contains("target_url_base")) {
                    QString base = resolve(ref["target_url_base"].toString());
                    if (!base.endsWith('/')) base += '/';
                    ref["target_url_base"] = base;
                } else if (!ref["OTIO_SCHEMA"].toString().startsWith("MissingReference.")) return {};
                refs[key] = ref;
            }
            shot.otioClip["media_references"] = refs;
            shot.otioTrack = int(ti);
            shot.otioSequence = seqRef != nullptr;
            shot.trackName = QString::fromStdString(otioTrack->name());
            shots.push_back(std::move(shot));
        }
    }

    return shots;
}

bool OtioImporter::importToModel(const QString& otioPath, PlaylistModel* model)
{
    if (!model) return false;

    return model->replaceShots(importFile(otioPath));
}

void OtioImporter::importAsync(const QString& path, PlaylistModel* model, std::function<void(bool)> done)
{
    using Watcher = QFutureWatcher<std::vector<ShotItem>>;
    auto* watcher = new Watcher(model);
    // A later import or edits to the list supersede a pending read.
    const auto generation = model->property("otioGeneration").toULongLong() + 1;
    model->setProperty("otioGeneration", generation);
    auto changed = [watcher] { watcher->setProperty("stale", true); };
    QObject::connect(model, &QAbstractItemModel::modelReset, watcher, changed);
    QObject::connect(model, &QAbstractItemModel::rowsInserted, watcher, changed);
    QObject::connect(model, &QAbstractItemModel::rowsRemoved, watcher, changed);
    QObject::connect(model, &QAbstractItemModel::rowsMoved, watcher, changed);
    QObject::connect(model, &QAbstractItemModel::layoutChanged, watcher, changed);
    QObject::connect(model, &QAbstractItemModel::dataChanged, watcher,
        [changed](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
            if (roles.contains(PlaylistModel::StatusColorRole)) changed();
        });
    QObject::connect(watcher, &Watcher::finished, model, [watcher, model, generation, done] {
        watcher->deleteLater();
        if (generation != model->property("otioGeneration").toULongLong()) return;
        done(!watcher->property("stale").toBool() && model->replaceShots(watcher->future().takeResult()));
    });
    watcher->setFuture(QtConcurrent::run([path] {
        try { return OtioImporter().importFile(path); }
        catch (...) { return std::vector<ShotItem>{}; }
    }));
}

} // namespace cgplay
