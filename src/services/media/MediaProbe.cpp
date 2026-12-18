#include "MediaProbe.h"
#include "PlaybackVideoStream.h"
#include "annotation/ReviewExport.h"
#include "component/ComponentManager.h"
#include "core/AsyncImageLoader.h"
#include "common/jobs/JobSystem.h"

#include <QCoreApplication>
#include <QCache>
#include <QHash>
#include <QScopeGuard>
#include <QWaitCondition>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace cgplay {

namespace {

// Video metadata is small and reused by opening, playlist and thumbnail paths.
// Never cache image sequences (their directory contents can change independently).
QMutex videoProbeCacheMutex;
QCache<QString, MediaInfo> videoProbeCache(128);
struct ActiveProbe {
    QWaitCondition finished;
    QString error;
};
QHash<QString, std::shared_ptr<ActiveProbe>> activeVideoProbes;

QString videoProbeCacheKey(const QFileInfo& file)
{
    if (!file.isFile()) return {};
    const QString canonical = file.canonicalFilePath();
    return QStringLiteral("%1|%2|%3|%4")
        .arg(canonical.isEmpty() ? file.absoluteFilePath() : canonical,
             QString::number(file.size()), QString::number(file.lastModified().toMSecsSinceEpoch()),
             QString::number(file.birthTime().toMSecsSinceEpoch()));
}

bool fileHasSubtitleSuffix(const QString& path)
{
    const QString suffix = QFileInfo(path).suffix().trimmed().toLower();
    return suffix == QStringLiteral("srt") ||
        suffix == QStringLiteral("vtt") ||
        suffix == QStringLiteral("ass") ||
        suffix == QStringLiteral("ssa") ||
        suffix == QStringLiteral("sub");
}

bool isCgplayGeneratedSubtitleSidecar(const QFileInfo& mediaFile, const QString& path)
{
    const QFileInfo subtitleFile(path);
    const QString mediaBase = mediaFile.completeBaseName();
    const QString subtitleBase = subtitleFile.completeBaseName();
    if (!subtitleBase.startsWith(mediaBase + QLatin1Char('.'), Qt::CaseInsensitive)) {
        return false;
    }

    const QString tag = subtitleBase.mid(mediaBase.size() + 1).toLower();
    return tag == QStringLiteral("source") ||
        tag == QStringLiteral("zh") ||
        tag == QStringLiteral("zh-hans");
}

QStringList collectExternalSubtitleCandidates(const QFileInfo& mediaFile)
{
    QStringList candidates;
    const QDir dir = mediaFile.dir();
    const QString baseName = mediaFile.completeBaseName();
    const QStringList suffixes{
        QStringLiteral(".srt"),
        QStringLiteral(".vtt"),
        QStringLiteral(".ass"),
        QStringLiteral(".ssa")
    };
    for (const QString& suffix : suffixes) {
        const QString candidate = dir.filePath(baseName + suffix);
        const QFileInfo subtitleFile(candidate);
        if (subtitleFile.isFile()) {
            candidates.push_back(subtitleFile.absoluteFilePath());
        }
    }

    // A literal '[' opens a wildcard character class in QDir name filters.
    // Narrow by the literal prefix, then compare the full base name below.
    const QString filterPrefix = baseName.section(QLatin1Char('['), 0, 0);
    const QStringList entries = dir.entryList(
        {filterPrefix + QStringLiteral("*.srt"),
         filterPrefix + QStringLiteral("*.vtt"),
         filterPrefix + QStringLiteral("*.ass"),
         filterPrefix + QStringLiteral("*.ssa")},
        QDir::Files,
        QDir::Name);
    for (const QString& entry : entries) {
        const QString subtitleBase = QFileInfo(entry).completeBaseName();
        // episode1 must not automatically pick episode10. Language/track
        // variants such as episode1.en and episode1_zh retain a name boundary.
        if (subtitleBase.compare(baseName, Qt::CaseInsensitive) != 0 &&
            !subtitleBase.startsWith(baseName + QLatin1Char('.'), Qt::CaseInsensitive) &&
            !subtitleBase.startsWith(baseName + QLatin1Char('_'), Qt::CaseInsensitive) &&
            !subtitleBase.startsWith(baseName + QLatin1Char('-'), Qt::CaseInsensitive)) continue;
        const QString candidate = dir.filePath(entry);
        if (fileHasSubtitleSuffix(candidate) &&
            !isCgplayGeneratedSubtitleSidecar(mediaFile, candidate)) {
            candidates.push_back(QFileInfo(candidate).absoluteFilePath());
        }
    }

    candidates.removeDuplicates();
    return candidates;
}

}

int MediaInfo::effectiveFrameCount() const
{
    if (frameCount > 0) {
        return frameCount;
    }
    if (lastFrame >= firstFrame) {
        return lastFrame - firstFrame + 1;
    }
    return 1;
}

QString MediaInfo::resolutionText() const
{
    return width > 0 && height > 0
        ? QStringLiteral("%1x%2").arg(width).arg(height)
        : QStringLiteral("--");
}

QString MediaInfo::codecDisplayText() const
{
    if (codecName.trimmed().isEmpty()) {
        return formatLabel.isEmpty() ? QStringLiteral("--") : formatLabel;
    }

    QString container = containerFormat.trimmed();
    if (container.isEmpty()) {
        container = extension.trimmed();
    }
    QString text = codecName.trimmed().toUpper();
    if (!container.isEmpty()) {
        text = container.toUpper() + QStringLiteral(" / ") + text;
    }
    if (!pixelFormat.trimmed().isEmpty()) {
        text += QStringLiteral(" ") + pixelFormat.trimmed();
    }
    return text;
}

QString MediaInfo::bitrateText(const QString& unit) const
{
    if (bitrateBitsPerSecond <= 0) {
        return QStringLiteral("--");
    }

    const QString normalizedUnit = unit.trimmed().toLower();
    const double megabits = static_cast<double>(bitrateBitsPerSecond) / 1000000.0;
    if (normalizedUnit == QStringLiteral("mbps") ||
        (normalizedUnit != QStringLiteral("kbps") && megabits >= 1.0)) {
        const int decimals = megabits >= 100.0 ? 0 : (megabits >= 10.0 ? 1 : 2);
        return QStringLiteral("%1 Mbps").arg(megabits, 0, 'f', decimals);
    }

    const double kilobits = static_cast<double>(bitrateBitsPerSecond) / 1000.0;
    const int decimals = kilobits >= 100.0 ? 0 : 1;
    return QStringLiteral("%1 kbps").arg(kilobits, 0, 'f', decimals);
}

bool MediaProbe::isStillImagePath(const QString& path)
{
    const QString ext = QFileInfo(path).suffix().toLower();
    return ext == "exr" || ext == "dpx" || ext == "png" ||
           ext == "jpg" || ext == "jpeg" || ext == "tif" ||
           ext == "tiff" || ext == "bmp" || ext == "psd" ||
           ext == "tga";
}

bool MediaProbe::isVideoPath(const QString& path)
{
    const QString ext = QFileInfo(path).suffix().toLower();
    return videoExtensions().contains(ext);
}

const QStringList& MediaProbe::videoExtensions()
{
    static const QStringList extensions {
        QStringLiteral("3g2"), QStringLiteral("3gp"), QStringLiteral("asf"),
        QStringLiteral("avi"), QStringLiteral("divx"), QStringLiteral("dv"),
        QStringLiteral("f4v"), QStringLiteral("flv"), QStringLiteral("ivf"),
        QStringLiteral("m1v"), QStringLiteral("m2ts"), QStringLiteral("m2v"),
        QStringLiteral("m4v"), QStringLiteral("mj2"), QStringLiteral("mkv"),
        QStringLiteral("mov"), QStringLiteral("mp4"), QStringLiteral("mpeg"),
        QStringLiteral("mpg"), QStringLiteral("mts"), QStringLiteral("mxf"),
        QStringLiteral("ogv"), QStringLiteral("prores"), QStringLiteral("rm"),
        QStringLiteral("rmvb"), QStringLiteral("ts"), QStringLiteral("vob"),
        QStringLiteral("webm"), QStringLiteral("wmv"), QStringLiteral("wtv"),
        QStringLiteral("y4m")
    };
    return extensions;
}

QString MediaProbe::mediaFileDialogFilter()
{
    QStringList patterns;
    patterns.reserve(videoExtensions().size() + 10);
    for (const QString& extension : videoExtensions()) {
        patterns.push_back(QStringLiteral("*.%1").arg(extension));
    }
    patterns.append({
        QStringLiteral("*.exr"), QStringLiteral("*.dpx"), QStringLiteral("*.png"),
        QStringLiteral("*.jpg"), QStringLiteral("*.jpeg"), QStringLiteral("*.tif"),
        QStringLiteral("*.tiff"), QStringLiteral("*.bmp"), QStringLiteral("*.psd"),
        QStringLiteral("*.tga")
    });
    return QStringLiteral("媒体文件 (%1);;所有文件 (*)").arg(patterns.join(QLatin1Char(' ')));
}

QString MediaProbe::formatLabelForPath(const QString& path)
{
    const QString ext = QFileInfo(path).suffix().toLower();
    if (ext == "exr") return QStringLiteral("EXR");
    if (ext == "dpx") return QStringLiteral("DPX");
    if (isVideoPath(path)) return QString::fromUtf8("视频");
    if (isStillImagePath(path)) return QString::fromUtf8("图片");
    return QString::fromUtf8("未知");
}

QString MediaProbe::displayNameForPath(const QString& path)
{
    const QFileInfo info(path);
    static const QRegularExpression seqRe(R"((.+?)\.\d+\.[a-zA-Z0-9]+$)");
    const auto match = seqRe.match(info.fileName());
    if (match.hasMatch()) {
        return match.captured(1);
    }
    return info.completeBaseName();
}

QVector<SequenceFrame> MediaProbe::collectSequenceFiles(const QString& path)
{
    const QFileInfo info(path);
    static const QRegularExpression seqRe(R"(^(.*?)(\d+)(\.[^.]+)$)");
    const auto match = seqRe.match(info.fileName());
    if (!match.hasMatch()) {
        return {};
    }

    const QString prefix = match.captured(1);
    const QString digits = match.captured(2);
    const QString suffix = match.captured(3);
    const QRegularExpression exactRe(
        QStringLiteral("^%1(\\d{%2})%3$")
            .arg(QRegularExpression::escape(prefix))
            .arg(digits.size())
            .arg(QRegularExpression::escape(suffix)));

    const QDir dir = info.dir();
    const QString filterPrefix = prefix.section(QLatin1Char('['), 0, 0);
    const QStringList names = dir.entryList({filterPrefix + "*" + suffix}, QDir::Files, QDir::Unsorted);
    QVector<SequenceFrame> frames;
    frames.reserve(names.size());
    for (const QString& name : names) {
        const auto fileMatch = exactRe.match(name);
        if (!fileMatch.hasMatch()) {
            continue;
        }
        bool ok = false;
        const int frameNumber = fileMatch.captured(1).toInt(&ok);
        if (ok) {
            frames.push_back({frameNumber, dir.filePath(name)});
        }
    }

    std::sort(frames.begin(), frames.end(), [](const SequenceFrame& a, const SequenceFrame& b) {
        return a.frameNumber < b.frameNumber;
    });

    if (frames.size() <= 1) {
        frames.clear();
    }
    return frames;
}

QString MediaProbe::locateFfmpeg()
{
    return ReviewExport::locateFfmpeg();
}

QString MediaProbe::locateFfprobe()
{
    if (!QCoreApplication::instance() || QCoreApplication::closingDown()) return {};
    const QString componentPath =
        ComponentManager::instance().componentExecutablePath(QStringLiteral("ffmpeg"), QStringLiteral("ffprobe.exe"));
    if (!componentPath.isEmpty()) {
        return componentPath;
    }

    const QString ffmpeg = locateFfmpeg();
    if (!ffmpeg.isEmpty()) {
        const QString sibling = QFileInfo(ffmpeg).absolutePath() + QStringLiteral("/ffprobe.exe");
        if (QFileInfo::exists(sibling)) {
            return sibling;
        }
    }

    const QString appSibling = QCoreApplication::applicationDirPath() + QStringLiteral("/ffprobe.exe");
    if (QFileInfo::exists(appSibling)) {
        return appSibling;
    }

    return QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
}

double MediaProbe::parseFpsRatio(const QString& value)
{
    const QString trimmed = value.trimmed();
    if (trimmed.isEmpty() || trimmed == QStringLiteral("0/0")) {
        return 0.0;
    }

    const auto parts = trimmed.split('/');
    bool okA = false;
    bool okB = false;
    if (parts.size() == 2) {
        const double numerator = parts[0].toDouble(&okA);
        const double denominator = parts[1].toDouble(&okB);
        if (okA && okB && std::isfinite(numerator) && std::isfinite(denominator) &&
            numerator > 0.0 && denominator > 0.0) {
            const double rate = numerator / denominator;
            return std::isfinite(rate) ? rate : 0.0;
        }
    }

    const double fps = trimmed.toDouble(&okA);
    return okA && std::isfinite(fps) && fps > 0.0 ? fps : 0.0;
}

static void probeVideo(const QString& path, MediaInfo& info, JobContext* job)
{
    const QString ffprobe = MediaProbe::locateFfprobe();
    if (ffprobe.isEmpty()) {
        info.error = QStringLiteral("ffprobe not found");
        return;
    }

    QProcess proc;
    proc.start(ffprobe, {
        QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-show_entries"),
        QStringLiteral("stream=index,codec_type,width,height,codec_name,pix_fmt,avg_frame_rate,r_frame_rate,nb_frames,duration,bit_rate:stream_disposition"),
        QStringLiteral("-show_entries"),
        QStringLiteral("format=format_name,format_long_name,bit_rate,duration"),
        QStringLiteral("-of"), QStringLiteral("json"),
        path
    }, QIODevice::ReadOnly);
    JobContext localJob(8000);
    JobContext& context = job ? *job : localJob;
    const ProcessOutcome process = context.waitForProcess(proc, 25, 8000);
    if (!process.succeeded()) {
        if (process.state == JobState::Canceled) {
            info.error = QStringLiteral("Media probe canceled");
        } else if (process.state == JobState::TimedOut) {
            info.error = QStringLiteral("Media probe timed out");
        } else {
            info.error = QString::fromUtf8(process.standardError).trimmed();
            if (info.error.isEmpty()) info.error = QStringLiteral("Media probe failed");
        }
        return;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(process.standardOutput);
    const QJsonObject format = doc.object().value(QStringLiteral("format")).toObject();
    const QString formatNames = format.value(QStringLiteral("format_name")).toString().trimmed();
    if (!formatNames.isEmpty()) {
        info.containerFormat = QFileInfo(path).suffix().trimmed().toLower();
        if (info.containerFormat.isEmpty()) {
            info.containerFormat = formatNames.split(QLatin1Char(',')).value(0).trimmed();
        }
    }

    const auto parseBitrate = [](const QJsonValue& value) {
        if (value.isString()) {
            bool ok = false;
            const qint64 bitrate = value.toString().trimmed().toLongLong(&ok);
            return ok && bitrate > 0 ? bitrate : qint64(0);
        }
        if (value.isDouble()) {
            const double numeric = value.toDouble();
            return std::isfinite(numeric) && numeric > 0.0 &&
                numeric < static_cast<double>(std::numeric_limits<qint64>::max())
                ? static_cast<qint64>(numeric)
                : qint64(0);
        }
        return qint64(0);
    };
    info.bitrateBitsPerSecond = parseBitrate(format.value(QStringLiteral("bit_rate")));
    const QJsonArray streams = doc.object().value(QStringLiteral("streams")).toArray();
    if (streams.isEmpty()) {
        info.error = QStringLiteral("No video stream");
        return;
    }

    const int videoPosition = playbackVideoStreamPosition(streams);
    for (qsizetype i = 0; i < streams.size(); ++i) {
        const QJsonObject stream = streams[i].toObject();
        const QString codecType = stream.value(QStringLiteral("codec_type")).toString().trimmed().toLower();
        if (i == videoPosition) {
            info.width = stream.value(QStringLiteral("width")).toInt(0);
            info.height = stream.value(QStringLiteral("height")).toInt(0);
            info.hasRealDimensions = info.width > 0 && info.height > 0;
            info.codecName = stream.value(QStringLiteral("codec_name")).toString();
            info.pixelFormat = stream.value(QStringLiteral("pix_fmt")).toString();
            if (info.bitrateBitsPerSecond <= 0) {
                info.bitrateBitsPerSecond = parseBitrate(stream.value(QStringLiteral("bit_rate")));
            }

            const double avgFps = MediaProbe::parseFpsRatio(stream.value(QStringLiteral("avg_frame_rate")).toString());
            const double streamFps = MediaProbe::parseFpsRatio(stream.value(QStringLiteral("r_frame_rate")).toString());
            if (avgFps > 0.0) {
                info.fps = avgFps;
                info.hasRealFps = true;
            } else if (streamFps > 0.0) {
                info.fps = streamFps;
                info.hasRealFps = true;
            }

            bool okFrames = false;
            info.frameCount = stream.value(QStringLiteral("nb_frames")).toString().toInt(&okFrames);
            if (okFrames && info.frameCount > 0) {
                info.firstFrame = 0;
                info.lastFrame = info.frameCount - 1;
                info.hasRealFrameCount = true;
            }

            bool okDuration = false;
            info.durationSeconds = stream.value(QStringLiteral("duration")).toString().toDouble(&okDuration);
            if (!okDuration || !std::isfinite(info.durationSeconds) || info.durationSeconds <= 0.0) {
                info.durationSeconds = format.value(QStringLiteral("duration")).toString().toDouble(&okDuration);
            }
            if (!okDuration || !std::isfinite(info.durationSeconds) || info.durationSeconds <= 0.0) {
                info.durationSeconds = info.hasRealFrameCount && std::isfinite(info.fps) && info.fps > 0.0
                    ? static_cast<double>(info.frameCount) / info.fps : 0.0;
            }
            const double estimatedFrames = std::round(info.durationSeconds * info.fps);
            if (!info.hasRealFrameCount && std::isfinite(estimatedFrames) && estimatedFrames >= 1.0 &&
                estimatedFrames <= std::numeric_limits<int>::max()) {
                info.frameCount = static_cast<int>(estimatedFrames);
                info.firstFrame = 0;
                info.lastFrame = info.frameCount - 1;
                info.hasRealFrameCount = true;
            }
        } else if (codecType == QStringLiteral("audio")) {
            ++info.audioStreamCount;
        } else if (codecType == QStringLiteral("subtitle")) {
            ++info.subtitleStreamCount;
        }
    }

    info.hasAudio = info.audioStreamCount > 0;
    info.hasEmbeddedSubtitles = info.subtitleStreamCount > 0;
}

static void probeStill(const QString& path, MediaInfo& info)
{
    int exrW = 0;
    int exrH = 0;
    if (QFileInfo(path).suffix().compare(QStringLiteral("exr"), Qt::CaseInsensitive) == 0 &&
        AsyncImageLoader::probeEXR(path, exrW, exrH)) {
        info.width = exrW;
        info.height = exrH;
        info.hasRealDimensions = true;
    } else {
        QImageReader reader(path);
        reader.setAutoTransform(true);
        reader.setDecideFormatFromContent(true);
        const QSize size = reader.size();
        if (size.isValid()) {
            info.width = size.width();
            info.height = size.height();
            info.hasRealDimensions = true;
        }
    }

    const QVector<SequenceFrame> sequence = MediaProbe::collectSequenceFiles(path);
    if (!sequence.isEmpty()) {
        info.isSequence = true;
        info.firstFrame = sequence.front().frameNumber;
        info.lastFrame = sequence.back().frameNumber;
        info.frameCount = sequence.size();
        info.hasRealFrameCount = true;
    } else {
        info.firstFrame = 0;
        info.lastFrame = 0;
        info.frameCount = 1;
        info.hasRealFrameCount = true;
    }
}

MediaInfo MediaProbe::probe(const QString& path, double fpsOverride, JobContext* job)
{
    MediaInfo info;
    info.path = path;
    const QFileInfo fileInfo(path);
    info.exists = fileInfo.isFile();
    info.name = displayNameForPath(path);
    info.extension = fileInfo.suffix().toLower();
    info.formatLabel = formatLabelForPath(path);
    info.isStillImage = isStillImagePath(path);
    info.isVideo = isVideoPath(path);

    if (!info.exists) {
        info.error = QStringLiteral("File not found");
        return info;
    }

    if (info.isVideo) {
        if (job && job->shouldStop()) {
            info.error = QStringLiteral("Media probe canceled or timed out");
            return info;
        }
        QString key = videoProbeCacheKey(fileInfo);
        bool needsProbe = true;
        std::shared_ptr<ActiveProbe> owner;
        if (!key.isEmpty()) {
            QMutexLocker lock(&videoProbeCacheMutex);
            // Opening a playlist entry and building its thumbnail can request
            // the same source concurrently. Share the raw probe, never a
            // caller's sequence rate or subtitle sidecars. Each waiter keeps
            // its own cancellation deadline and unrelated files run in parallel.
            while (const auto active = activeVideoProbes.value(key)) {
                active->finished.wait(&videoProbeCacheMutex, 25);
                if (job && job->shouldStop()) {
                    info.error = QStringLiteral("Media probe canceled or timed out");
                    return info;
                }
                if (activeVideoProbes.value(key) != active) {
                    lock.unlock();
                    const auto currentKey = videoProbeCacheKey(QFileInfo(path));
                    lock.relock();
                    // Only callers which joined this exact request see its
                    // error. A later independent open always retries.
                    if (currentKey == key && !active->error.isEmpty()) {
                        info.error = active->error;
                        break;
                    }
                    key = currentKey;
                }
            }
            if (!info.error.isEmpty()) {
                needsProbe = false;
            } else if (const auto* entry = videoProbeCache.object(key)) {
                info = *entry;
                // Preserve the caller's path/alias and display identity.
                info.path = path;
                info.name = displayNameForPath(path);
                info.extension = fileInfo.suffix().toLower();
                info.containerFormat = info.extension;
                needsProbe = false;
            } else if (!key.isEmpty()) {
                owner = std::make_shared<ActiveProbe>();
                activeVideoProbes.insert(key, owner);
            }
        }
        if (needsProbe) {
            const auto release = qScopeGuard([&] {
                if (!owner) return;
                QMutexLocker lock(&videoProbeCacheMutex);
                if ((!job || !job->shouldStop()) &&
                    info.error != QStringLiteral("Media probe timed out") &&
                    info.error != QStringLiteral("Media probe canceled")) {
                    owner->error = info.error;
                }
                activeVideoProbes.remove(key);
                owner->finished.wakeAll();
            });
            probeVideo(path, info, job);
            // A failed, canceled or concurrently replaced file must be retried.
            if (!key.isEmpty() && info.error.isEmpty() && info.hasRealDimensions &&
                (!job || !job->shouldStop()) && key == videoProbeCacheKey(QFileInfo(path))) {
                QMutexLocker lock(&videoProbeCacheMutex);
                videoProbeCache.insert(key, new MediaInfo(info));
            }
        }
        // Subtitle sidecars can appear/disappear while video bytes stay unchanged.
        // Refresh them on every request, before applying the per-call FPS override.
        if (info.error.isEmpty()) {
            info.externalSubtitlePaths = collectExternalSubtitleCandidates(fileInfo);
            info.hasExternalSubtitles = !info.externalSubtitlePaths.isEmpty();
        }
    } else if (info.isStillImage) {
        probeStill(path, info);
    }

    if (std::isfinite(fpsOverride) && fpsOverride > 0.0) {
        info.fps = fpsOverride;
        info.hasRealFps = true;
    } else if (info.fps <= 0.0) {
        info.fps = 24.0;
    }

    if (info.frameCount <= 0) {
        info.frameCount = info.effectiveFrameCount();
    }

    return info;
}

} // namespace cgplay
