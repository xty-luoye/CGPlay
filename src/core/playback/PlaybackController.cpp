// CGPlay PlaybackController.cpp
// Uses tl::Player directly (like DJV) — no Qt wrappers.

#include "PlaybackController.h"
#include "PlaybackStats.h"
#include "common/core/ServiceLocator.h"
#include "common/events/api/EventTypes.h"
#include "common/events/api/IEventBus.h"
#include "common/jobs/JobSystem.h"
#include "cache/CacheManager.h"
#include "cache/ReadAheadCache.h"
#include "component/ComponentManager.h"
#include "core/ThreadPool.h"
#include "ocio/OcioManager.h"

#include <QTimer>
#include <QtConcurrentRun>
#include <utility>
#include <QTimerEvent>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QLockFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QPointer>
#include <QDebug>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#if CGPLAY_HAS_TLRENDER
  #if __has_include(<tlRender/Core/Version.h>)
    #include <tlRender/Core/Version.h>
  #endif
  #include <tlRender/Timeline/Timeline.h>
  #include <tlRender/Timeline/Player.h>
  #include <tlRender/Timeline/PlayerOptions.h>
  #include <tlRender/Timeline/System.h>
  #include <tlRender/Timeline/Init.h>
  #include <tlRender/IO/System.h>
  #if __has_include(<tlRender/Timeline/AudioSystem.h>)
    #include <tlRender/Timeline/AudioSystem.h>
  #else
    #include <tlRender/Core/AudioSystem.h>
  #endif
#endif

#if CGPLAY_HAS_FTK
  #include <ftk/Core/Context.h>
  #include <ftk/Core/Observable.h>
  #include <ftk/UI/Style.h>
#endif

namespace cgplay {

namespace {

constexpr int kSystemTickIntervalActiveMs = 2;
constexpr int kSystemTickIntervalPausedMs = 16;
constexpr int kSystemTickIntervalIdleMs = 100;

constexpr int kUiTickIntervalActiveMs = 16;
constexpr int kUiTickIntervalPausedMs = 50;
constexpr int kUiTickIntervalIdleMs = 100;

#if CGPLAY_HAS_TLRENDER
// Sequence sources can start at an arbitrary number. The public frame is
// always zero-based, in the timeline duration's rate.
int sourceFrameIndex(const tl::Player& player, int total)
{
    const auto& range = player.getTimeRange();
    const double rate = range.duration().rate();
    const double offset = player.getCurrentTime().value_rescaled_to(rate) -
        range.start_time().value_rescaled_to(rate);
    if (!std::isfinite(offset)) return 0;
    return static_cast<int>(std::llround(std::clamp(offset, 0., double(std::max(0, total - 1)))));
}

#endif

#if CGPLAY_HAS_TLRENDER && CGPLAY_HAS_FTK
struct PlayerConfiguration {
    tl::PlayerOptions options;
    float normalAudioGB = 0.F;
    bool primeCache = false;
};

PlayerConfiguration playerConfiguration(const std::shared_ptr<tl::Timeline>& timeline,
    const std::shared_ptr<CacheManager>& cache, bool preparedForStartup)
{
    PlayerConfiguration config;
    auto& pOpts = config.options;
    if (cache) {
        size_t ramGB = cache->ramCacheSizeGB();
        pOpts.cache.videoGB = static_cast<float>(ramGB);

        // videoRequestMax has no runtime setter in this tlRender API.
        // The settings UI explicitly says this limit applies on reopen.
        pOpts.videoRequestMax = std::max<size_t>(1, cache->readAheadFrames());
    }

    const auto& ioInfo = timeline->getIOInfo();
    config.primeCache = preparedForStartup && cache && !ioInfo.video.empty() &&
        ioInfo.video.front().getByteCount() >= 8 * 1024 * 1024;
    config.normalAudioGB = pOpts.cache.audioGB;
    if (config.primeCache) {
        const double rate = timeline->getTimeRange().duration().rate();
        if (std::isfinite(rate) && rate > 0.0)
            pOpts.cache.readBehind = static_cast<float>(cache->readBehindFrames() / rate);
        // Decode a short playable lead before filling a multi-gigabyte review cache.
        constexpr double bytesPerGB = 1024.0 * 1024.0 * 1024.0;
        const double frameGB = ioInfo.video.front().getByteCount() / bytesPerGB;
        pOpts.cache.videoGB = std::min(pOpts.cache.videoGB, static_cast<float>((ioInfo.video.front().size.w > 4096 ? 16 : 8) * frameGB));
        if (ioInfo.audio.sampleRate > 0 && ioInfo.audio.getByteCount() > 0) {
            const double secondGB = ioInfo.audio.sampleRate * ioInfo.audio.getByteCount() / bytesPerGB;
            pOpts.cache.audioGB = std::min(config.normalAudioGB, static_cast<float>(3 * secondGB));
        }
    }

    return config;
}
#endif

bool isVpFamilyCodec(const QString& value)
{
    static const QStringList codecs{
        QStringLiteral("vp3"), QStringLiteral("vp4"), QStringLiteral("vp5"),
        QStringLiteral("vp6"), QStringLiteral("vp6a"), QStringLiteral("vp6f"),
        QStringLiteral("vp7"), QStringLiteral("vp8"), QStringLiteral("vp9")
    };
    return codecs.contains(value.trimmed().toLower());
}

// AV1 streams are decoded by FFmpeg but some GPU/driver combinations expose
// an incomplete hardware pixel path. Force tlRender's stable software YUV
// conversion for AV1 so MP4/WebM and 8/10-bit sources share one fallback.
bool isAv1Codec(const QString& value)
{
    const QString codec = value.trimmed().toLower();
    return codec == QStringLiteral("av1") || codec == QStringLiteral("av01");
}

#if CGPLAY_HAS_TLRENDER
void configureVideoThreads(tl::Options& options, const QString& codec)
{
    // Frame-threaded HEVC must fill its thread pipeline before outputting frame one.
    if (codec.compare(QStringLiteral("hevc"), Qt::CaseInsensitive) == 0 && QThread::idealThreadCount() > 16)
        options.ioOptions["FFmpeg/ThreadCount"] = "8";
}

ftk::Path nativePlaybackPath(const std::shared_ptr<ftk::Context>& context,
    const QString& fileName, const tl::Options& options)
{
    ftk::Path path(fileName.toStdString());
#if TLRENDER_VERSION_MAJOR > 0 || TLRENDER_VERSION_MINOR >= 27
    const auto io = context->getSystem<tl::ReadSystem>();
    if (io && io->getFileType(QString::fromStdString(path.getExt()).toLower().toStdString()) == tl::FileType::Seq)
        path = ftk::expandSeq(path, options.pathOptions);
#endif
    return path;
}

int playbackStateToInt(tl::Playback playback)
{
    if (playback == tl::Playback::Forward) {
        return 1;
    }
    if (playback == tl::Playback::Reverse) {
        return 2;
    }
    return 0;
}
#endif

QString locateBundledTool(const QString& name)
{
    if (name.compare(QStringLiteral("ffmpeg.exe"), Qt::CaseInsensitive) == 0) {
        const QString componentPath = ComponentManager::instance().componentExecutablePath(
            QStringLiteral("ffmpeg"),
            QStringLiteral("ffmpeg.exe"));
        if (!componentPath.isEmpty()) {
            return componentPath;
        }
    }
    if (name.compare(QStringLiteral("ffprobe.exe"), Qt::CaseInsensitive) == 0) {
        const QString componentPath = ComponentManager::instance().componentExecutablePath(
            QStringLiteral("ffmpeg"),
            QStringLiteral("ffprobe.exe"));
        if (!componentPath.isEmpty()) {
            return componentPath;
        }
    }

    const QString appSibling = QCoreApplication::applicationDirPath() + QLatin1Char('/') + name;
    if (QFileInfo::exists(appSibling)) {
        return appSibling;
    }
    return QStandardPaths::findExecutable(name);
}

bool hasUsableVideoStream(JobContext& context, const QString& ffprobe, const QString& path)
{
    if (ffprobe.isEmpty() || path.isEmpty() || !QFileInfo::exists(path)) {
        return false;
    }

    QProcess proc;
    proc.start(ffprobe, {
        QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-select_streams"), QStringLiteral("v:0"),
        QStringLiteral("-show_entries"),
        QStringLiteral("stream=width,height,avg_frame_rate,nb_frames,duration"),
        QStringLiteral("-of"), QStringLiteral("json"),
        path
    }, QIODevice::ReadOnly);

    const ProcessOutcome process = context.waitForProcess(proc, 25, 8000);
    if (!process.succeeded()) {
        return false;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(process.standardOutput);
    const QJsonArray streams = doc.object().value(QStringLiteral("streams")).toArray();
    if (streams.isEmpty()) {
        return false;
    }

    const QJsonObject stream = streams.first().toObject();
    return stream.value(QStringLiteral("width")).toInt() > 0 &&
           stream.value(QStringLiteral("height")).toInt() > 0;
}

bool isPngEncodedMov(JobContext& context, const QString& path)
{
    const QFileInfo fileInfo(path);
    if (fileInfo.suffix().compare(QStringLiteral("mov"), Qt::CaseInsensitive) != 0) {
        return false;
    }

    const QString ffprobe = locateBundledTool(QStringLiteral("ffprobe.exe"));
    if (ffprobe.isEmpty()) {
        return false;
    }

    QProcess proc;
    proc.start(ffprobe, {
        QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-select_streams"), QStringLiteral("v:0"),
        QStringLiteral("-show_entries"),
        QStringLiteral("stream=codec_name,pix_fmt"),
        QStringLiteral("-of"), QStringLiteral("json"),
        path
    }, QIODevice::ReadOnly);

    const ProcessOutcome process = context.waitForProcess(proc, 25, 8000);
    if (!process.succeeded()) {
        return false;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(process.standardOutput);
    const QJsonArray streams = doc.object().value(QStringLiteral("streams")).toArray();
    if (streams.isEmpty()) {
        return false;
    }

    const QJsonObject stream = streams.first().toObject();
    const QString codec = stream.value(QStringLiteral("codec_name")).toString().toLower();
    // PNG is a valid FFmpeg video codec inside MOV. It can be RGB, RGB48,
    // or RGBA; restricting this check to alpha formats misses common Nuke
    // renders such as rgb48be and leaves tlRender with an invalid time range.
    return codec == QStringLiteral("png");
}

QDir transcodeCacheDirectory()
{
    QString root;
    if (QCoreApplication::applicationName().startsWith(QStringLiteral("CGPlayAutomation_")))
        root = qEnvironmentVariable("CGPLAY_TRANSCODE_CACHE_TEST_ROOT");
    if (!QDir::isAbsolutePath(root)) root = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (root.isEmpty()) root = QDir::tempPath() + QStringLiteral("/CGPlay");
    const QDir dir(QDir(root).filePath(QStringLiteral("transcode")));
    QDir().mkpath(dir.absolutePath());
    return dir;
}

QString pngMovCachePath(const QString& path)
{
    const QFileInfo fileInfo(path);
    const QString key = QStringLiteral("%1|%2|%3")
        .arg(fileInfo.absoluteFilePath(), QString::number(fileInfo.size()),
             QString::number(fileInfo.lastModified().toMSecsSinceEpoch()));
    const QByteArray digest = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex();

    return transcodeCacheDirectory().filePath(
        QStringLiteral("png_rgba_%1_prores4444.mov").arg(QString::fromLatin1(digest.left(16))));
}

QString uniqueTranscodeTempPath(const QString& cachePath, const QString& suffix)
{
    // A canceled JobHandle does not wait for the worker to finish.  Keep each
    // worker's intermediate file private so a late cleanup cannot remove a
    // newer transcode's output.
    const QString token = QUuid::createUuid().toString(QUuid::Id128);
    return cachePath + QLatin1Char('.') + token + suffix;
}

JobOutcome ensurePngMovCache(JobContext& context, const QString& path, bool knownPngMov)
{
    context.reportProgress(5, QStringLiteral("Inspecting media"));
    if (context.shouldStop()) {
        return context.isCancellationRequested() ? JobOutcome::canceled() : JobOutcome::timedOut();
    }
    if (!knownPngMov && !isPngEncodedMov(context, path)) {
        return context.shouldStop()
            ? (context.isCancellationRequested()
                ? JobOutcome::canceled()
                : JobOutcome::timedOut())
            : JobOutcome::success(QString());
    }

    const QString ffmpeg = locateBundledTool(QStringLiteral("ffmpeg.exe"));
    const QString ffprobe = locateBundledTool(QStringLiteral("ffprobe.exe"));
    if (ffmpeg.isEmpty() || ffprobe.isEmpty()) {
        qWarning() << "[PlaybackController] Cannot build PNG MOV cache: ffmpeg or ffprobe not found";
        return JobOutcome::failure(
            QStringLiteral("tool-not-found"),
            QStringLiteral("ffmpeg or ffprobe not found"));
    }

    const QString cachePath = pngMovCachePath(path);
    if (hasUsableVideoStream(context, ffprobe, cachePath)) {
        qInfo() << "[PlaybackController] Using cached PNG MOV transcode:" << cachePath;
        return JobOutcome::success(cachePath);
    }

    // Conversion may take minutes. Never steal a live writer's lock based
    // on its age. A second window reuses the result after acquiring it.
    QLockFile cacheLock(cachePath + QStringLiteral(".lock"));
    cacheLock.setStaleLockTime(0);
    while (!cacheLock.tryLock(100)) {
        if (context.shouldStop())
            return context.isCancellationRequested() ? JobOutcome::canceled() : JobOutcome::timedOut();
        if (cacheLock.error() != QLockFile::LockFailedError)
            return JobOutcome::failure(QStringLiteral("cache-lock"), QStringLiteral("Cannot lock PNG MOV cache"));
    }
    if (hasUsableVideoStream(context, ffprobe, cachePath)) return JobOutcome::success(cachePath);
    if (context.shouldStop())
        return context.isCancellationRequested() ? JobOutcome::canceled() : JobOutcome::timedOut();

    const QString tempPath = uniqueTranscodeTempPath(cachePath, QStringLiteral(".tmp.mov"));
    qInfo() << "[PlaybackController] Transcoding PNG MOV for playback:" << path << "->" << cachePath;
    context.reportProgress(10, QStringLiteral("Transcoding media"));

    QProcess proc;
    proc.start(ffmpeg, {
        QStringLiteral("-y"),
        QStringLiteral("-hide_banner"),
        QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-i"), path,
        QStringLiteral("-map"), QStringLiteral("0:v:0"),
        QStringLiteral("-map"), QStringLiteral("0:a?"),
        QStringLiteral("-c:v"), QStringLiteral("prores_ks"),
        QStringLiteral("-profile:v"), QStringLiteral("4"),
        QStringLiteral("-pix_fmt"), QStringLiteral("yuva444p10le"),
        QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"),
        tempPath
    }, QIODevice::ReadOnly);

    const ProcessOutcome process = context.waitForProcess(proc);
    if (!process.succeeded()) {
        qWarning() << "[PlaybackController] PNG MOV transcode failed:"
                   << QString::fromUtf8(process.standardError).trimmed();
        QFile::remove(tempPath);
        if (process.state == JobState::Canceled) {
            return JobOutcome::canceled(QStringLiteral("PNG MOV transcode canceled"));
        }
        if (process.state == JobState::TimedOut) {
            return JobOutcome::timedOut(QStringLiteral("PNG/RGBA MOV transcode timed out"));
        }
        return JobOutcome::failure(
            QStringLiteral("transcode-failed"),
            QString::fromUtf8(process.standardError).trimmed());
    }

    context.reportProgress(95, QStringLiteral("Validating media cache"));
    if (!hasUsableVideoStream(context, ffprobe, tempPath)) {
        qWarning() << "[PlaybackController] PNG MOV transcode produced an unusable cache:" << tempPath;
        QFile::remove(tempPath);
        return JobOutcome::failure(
            QStringLiteral("invalid-cache"),
            QStringLiteral("Transcode produced an unusable cache"));
    }

    if (QFileInfo::exists(cachePath) && hasUsableVideoStream(context, ffprobe, cachePath)) {
        QFile::remove(tempPath);
        return JobOutcome::success(cachePath);
    }
    if (context.shouldStop()) {
        QFile::remove(tempPath);
        return context.isCancellationRequested() ? JobOutcome::canceled() : JobOutcome::timedOut();
    }
    if (QFileInfo::exists(cachePath)) QFile::remove(cachePath);
    if (!QFile::rename(tempPath, cachePath)) {
        qWarning() << "[PlaybackController] Cannot move PNG/RGBA MOV cache into place:" << cachePath;
        QFile::remove(tempPath);
        if (hasUsableVideoStream(context, ffprobe, cachePath)) return JobOutcome::success(cachePath);
        return JobOutcome::failure(
            QStringLiteral("cache-commit-failed"),
            QStringLiteral("Cannot move transcode cache into place"));
    }

    context.reportProgress(100, QStringLiteral("Media cache ready"));
    return JobOutcome::success(cachePath);
}

QString av1CachePath(const QString& path)
{
    const QFileInfo fileInfo(path);
    const QString key = QStringLiteral("av1|%1|%2|%3")
        .arg(fileInfo.absoluteFilePath(), QString::number(fileInfo.size()),
             QString::number(fileInfo.lastModified().toMSecsSinceEpoch()));
    const QByteArray digest = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex();
    return transcodeCacheDirectory().filePath(
        QStringLiteral("av1_%1_h264.mp4").arg(QString::fromLatin1(digest.left(16))));
}

JobOutcome ensureAv1Cache(JobContext& context, const QString& path)
{
    const QString ffmpeg = locateBundledTool(QStringLiteral("ffmpeg.exe"));
    const QString ffprobe = locateBundledTool(QStringLiteral("ffprobe.exe"));
    if (ffmpeg.isEmpty() || ffprobe.isEmpty()) {
        return JobOutcome::failure(QStringLiteral("tool-not-found"), QStringLiteral("ffmpeg or ffprobe not found"));
    }
    const QString cachePath = av1CachePath(path);
    if (hasUsableVideoStream(context, ffprobe, cachePath)) return JobOutcome::success(cachePath);

    // Multiple open requests can target the same source while the first
    // transcode is still running.  Coordinate the final cache path so the
    // loser waits and reuses the completed cache instead of reporting a
    // spurious commit failure.
    QLockFile cacheLock(cachePath + QStringLiteral(".lock"));
    cacheLock.setStaleLockTime(0);
    while (!cacheLock.tryLock(100)) {
        if (context.shouldStop()) {
            return context.isCancellationRequested() ? JobOutcome::canceled() : JobOutcome::timedOut();
        }
        if (cacheLock.error() != QLockFile::LockFailedError)
            return JobOutcome::failure(QStringLiteral("cache-lock"), QStringLiteral("Cannot lock AV1 cache"));
    }
    if (hasUsableVideoStream(context, ffprobe, cachePath)) {
        return JobOutcome::success(cachePath);
    }
    if (context.shouldStop())
        return context.isCancellationRequested() ? JobOutcome::canceled() : JobOutcome::timedOut();

    const QString tempPath = uniqueTranscodeTempPath(cachePath, QStringLiteral(".tmp.mp4"));
    context.reportProgress(10, QStringLiteral("Preparing AV1 playback"));
    QProcess proc;
    proc.start(ffmpeg, {
        QStringLiteral("-y"), QStringLiteral("-hide_banner"), QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-i"), path, QStringLiteral("-map"), QStringLiteral("0:v:0"),
        QStringLiteral("-map"), QStringLiteral("0:a?"), QStringLiteral("-c:v"), QStringLiteral("libx264"),
        QStringLiteral("-preset"), QStringLiteral("ultrafast"), QStringLiteral("-crf"), QStringLiteral("20"),
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"), QStringLiteral("-movflags"), QStringLiteral("+faststart"),
        QStringLiteral("-c:a"), QStringLiteral("aac"), QStringLiteral("-b:a"), QStringLiteral("192k"), tempPath
    }, QIODevice::ReadOnly);
    const ProcessOutcome process = context.waitForProcess(proc, 30 * 60 * 1000);
    if (!process.succeeded()) {
        QFile::remove(tempPath);
        return process.state == JobState::Canceled ? JobOutcome::canceled(QStringLiteral("AV1 transcode canceled")) :
            JobOutcome::failure(QStringLiteral("transcode-failed"), QString::fromUtf8(process.standardError).trimmed());
    }
    if (!hasUsableVideoStream(context, ffprobe, tempPath)) {
        QFile::remove(tempPath);
        return JobOutcome::failure(QStringLiteral("invalid-cache"), QStringLiteral("AV1 transcode produced unusable media"));
    }
    // The cache is locked and has already been validated as absent/invalid.
    // Remove only an invalid stale file so a valid cache is never destroyed.
    if (QFileInfo::exists(cachePath) && !hasUsableVideoStream(context, ffprobe, cachePath)) {
        if (context.shouldStop()) {
            QFile::remove(tempPath);
            return context.isCancellationRequested() ? JobOutcome::canceled() : JobOutcome::timedOut();
        }
        QFile::remove(cachePath);
    }
    if (!QFile::rename(tempPath, cachePath)) {
        // Another process may have committed a valid cache without taking our
        // lock (for example an older build).  Revalidate before failing.
        if (hasUsableVideoStream(context, ffprobe, cachePath)) {
            QFile::remove(tempPath);
            context.reportProgress(100, QStringLiteral("AV1 playback ready"));
            return JobOutcome::success(cachePath);
        }
        QFile::remove(tempPath);
        return JobOutcome::failure(QStringLiteral("cache-commit-failed"), QStringLiteral("Cannot commit AV1 cache"));
    }
    context.reportProgress(100, QStringLiteral("AV1 playback ready"));
    return JobOutcome::success(cachePath);
}

} // namespace

// ─── Private ─────────────────────────────────────────────────────────────────
struct PlaybackController::Private
{
    std::shared_ptr<CacheManager> cache;
    std::shared_ptr<OcioManager>  ocio;
    PlaybackStats* stats = nullptr;
    PlaybackServiceSignals* signalProxy = nullptr;

#if CGPLAY_HAS_TLRENDER
    std::shared_ptr<tl::System> timelineSystem;
    QString startupVideoPath;
    bool startupHardware = false;
    QDateTime startupModified;
    qint64 startupSize = 0;
    QFuture<std::shared_ptr<tl::Timeline>> startupTimeline;
    std::shared_ptr<tl::Player> primedPlayer;
    tl::PlayerOptions primedOptions;
    std::shared_ptr<tl::Player> player;
    std::shared_ptr<ftk::Observer<tl::PlayerCacheInfo> > cacheInfoObserver;
#endif

#if CGPLAY_HAS_FTK
    std::shared_ptr<ftk::Context> context;
    std::shared_ptr<ftk::Style>   style;
#endif

    QString currentPath;
    QString comparePath;
    double compareSequenceFps = 0.;
    float lastVideoPercent = -1.F;
    float lastAudioPercent = -1.F;
    bool hardwareRequested = false;
    QPointer<JobHandle> transcodeJob;
    quint64 openGeneration = 0;

    // System tick for tlRender player driving
    int     systemTickId = 0;
    int     systemTickIntervalMs = 0;

    // Fallback timer for frame updates when tlRender is not available
    QTimer* tickTimer = nullptr;
    int     uiTickIntervalMs = 0;
    int     frameStub = 0;
    int     totalStub = 1;
    double  fpsStub   = 24.0;
    int     stateStub = 0; // 0=stop, 1=fwd, 2=rev
    double speedMultiplier = 1.0;
    int loopMode = 0;

    // In/Out points (-1 = not set)
    int     inPoint  = -1;
    int     outPoint = -1;

    int boundedFrame(int frame, int state) const
    {
        if (inPoint < 0 || outPoint <= inPoint) return frame;
        // Forward plays [A,B), reverse plays (A,B]. Paused browsing is free.
        if (state == 1 && (frame < inPoint || frame >= outPoint)) return inPoint;
        if (state == 2 && (frame <= inPoint || frame > outPoint)) return outPoint;
        return frame;
    }

#if CGPLAY_HAS_TLRENDER
    bool abRangeActive = false;
    void releaseABRange()
    {
        if (!std::exchange(abRangeActive, false) || !player) return;
        player->setInOutRange(player->getTimeRange());
    }

    void syncABRange()
    {
        const int state = player ? playbackStateToInt(player->getPlayback()) : 0;
        if (!state || loopMode != 0 || inPoint < 0 || outPoint <= inPoint) {
            releaseABRange();
            return;
        }
        // Bound the decoder and audio clock as well as the UI. If a tick is
        // delayed past the source boundary, the native wrap stays inside A/B.
        const auto& source = player->getTimeRange();
        const double rate = source.duration().rate();
        const auto zero = source.start_time().rescaled_to(rate);
        const int first = inPoint + (state == 2 ? 1 : 0);
        const int current = sourceFrameIndex(*player, totalStub);
        const int target = boundedFrame(current, state);
        if (target != current) player->seek(zero + OTIO_NS::RationalTime(target, rate));
        player->setInOutRange(OTIO_NS::TimeRange(
            zero + OTIO_NS::RationalTime(first, rate), OTIO_NS::RationalTime(outPoint - inPoint, rate)));
        abRangeActive = true;
    }
#endif

    // v1.1 性能层
    bool    readAheadEnabled = true;
    int     lastReadAheadFrame = -1;
    int     lastReadAheadTotal = -1;

    float   volume = 1.0f;
    bool    muted = false;
};

// ─── Constructor / Destructor ────────────────────────────────────────────────
PlaybackController::PlaybackController(
    std::shared_ptr<CacheManager> cache,
    std::shared_ptr<OcioManager>  ocio,
    QObject* parent)
    : QObject(parent)
    , _p(std::make_unique<Private>())
{
    _p->cache = std::move(cache);
    _p->ocio  = std::move(ocio);
    if (_p->cache) {
        connect(_p->cache.get(), &CacheManager::optionsChanged, this, [this] {
            _applyCacheOptions();
        });
        connect(_p->cache.get(), &CacheManager::playbackCacheClearRequested, this, [this] {
#if CGPLAY_HAS_TLRENDER
            if (_p->player) _p->player->clearCache();
#endif
        });
    }
    _p->stats = new PlaybackStats(this);
    _p->signalProxy = new PlaybackServiceSignals(this);

#if CGPLAY_HAS_TLRENDER
    // Keep selection changes synchronous, ahead of UI and service observers.
    const auto syncRange = [this] { _p->syncABRange(); };
    connect(this, &PlaybackController::playbackStateChanged, this, syncRange);
    connect(this, &PlaybackController::playbackOptionsChanged, this, syncRange);
    connect(this, &PlaybackController::inOutPointsChanged, this, syncRange);
#endif

    connect(this, &PlaybackController::fileOpened, _p->signalProxy, &PlaybackServiceSignals::fileOpened);
    connect(this, &PlaybackController::fileOpenFailed, _p->signalProxy, &PlaybackServiceSignals::fileOpenFailed);
    connect(this, &PlaybackController::fileClosed, _p->signalProxy, &PlaybackServiceSignals::fileClosed);
    connect(this, &PlaybackController::currentFrameChanged, _p->signalProxy, &PlaybackServiceSignals::currentFrameChanged);
    connect(this, &PlaybackController::fpsChanged, _p->signalProxy, &PlaybackServiceSignals::fpsChanged);
    connect(this, &PlaybackController::cacheUsageChanged, _p->signalProxy, &PlaybackServiceSignals::cacheUsageChanged);
    connect(this, &PlaybackController::playbackStateChanged, _p->signalProxy, &PlaybackServiceSignals::playbackStateChanged);
    connect(this, &PlaybackController::playbackOptionsChanged, _p->signalProxy, &PlaybackServiceSignals::playbackOptionsChanged);
    connect(this, &PlaybackController::inOutPointsChanged, _p->signalProxy, &PlaybackServiceSignals::inOutPointsChanged);
    connect(this, &PlaybackController::volumeChanged, _p->signalProxy, &PlaybackServiceSignals::volumeChanged);
    connect(this, &PlaybackController::muteChanged, _p->signalProxy, &PlaybackServiceSignals::muteChanged);
    connect(this, &PlaybackController::channelMuteChanged, _p->signalProxy, &PlaybackServiceSignals::channelMuteChanged);
    connect(this, &PlaybackController::audioDeviceChanged, _p->signalProxy, &PlaybackServiceSignals::audioDeviceChanged);
    connect(this, &PlaybackController::audioOffsetChanged, _p->signalProxy, &PlaybackServiceSignals::audioOffsetChanged);
#if CGPLAY_HAS_TLRENDER
    connect(this, &PlaybackController::playerReady, _p->signalProxy, &PlaybackServiceSignals::playerReady);
#endif

    if (auto* eventBus = ServiceLocator::getService<IEventBus>()) {
        connect(this, &PlaybackController::fileOpened, this, [this, eventBus](const QString& path) {
            eventBus->publish(MediaOpenedEvent{ path, totalFrames(), fps() });
        });
        connect(this, &PlaybackController::playbackStateChanged, this, [eventBus](int state) {
            if (state == 0) {
                eventBus->publish(PlaybackStoppedEvent{});
            } else {
                eventBus->publish(PlaybackStartedEvent{});
            }
        });
    }

#if CGPLAY_HAS_FTK
    // Create the feather-tk context (required by tlRender)
    _p->context = ftk::Context::create();
    _p->style   = ftk::Style::create(_p->context);
#endif

#if CGPLAY_HAS_TLRENDER
    // Initialize tlRender (registers IO plugins, audio, GL, OTIO types, System)
    tl::init(_p->context);
    // The registered system belongs to this context for its entire lifetime.
    // Resolve it once, outside the 2 ms timer.
    _p->timelineSystem = _p->context->getSystem<tl::System>();
#endif

    // v1.1: 确保 ThreadPool 已初始化
    ThreadPool::instance();

    // Tick timer for UI refresh
    _p->tickTimer = new QTimer(this);
    connect(_p->tickTimer, &QTimer::timeout, this, [this] { _tickTimer(); });
    _updateTimerCadence(true);
}

PlaybackController::~PlaybackController()
{
    // QObject unregisters basic timers during destruction.  Calling
    // killTimer() after the event dispatcher has already torn them down emits
    // a spurious "timer id is not valid" warning in capture/smoke shutdown.
    _p->systemTickId = 0;
    if (_p->transcodeJob) {
        _p->transcodeJob->cancel();
    }
    _destroyPlayer();
}

PlaybackServiceSignals* PlaybackController::signalProxy() const
{
    return _p->signalProxy;
}

// ─── System Tick ──────────────────────────────────────────────────────────────
void PlaybackController::timerEvent(QTimerEvent* event)
{
    if (event->timerId() == _p->systemTickId) {
        QObject::timerEvent(event);
#if CGPLAY_HAS_TLRENDER
        if (_p->player && _p->timelineSystem) _p->timelineSystem->tick();
#endif
    } else {
        QObject::timerEvent(event);
    }
}

void PlaybackController::_restartSystemTickTimer(int intervalMs)
{
    intervalMs = std::max(1, intervalMs);
    if (_p->systemTickId && _p->systemTickIntervalMs == intervalMs) {
        return;
    }
    if (_p->systemTickId) {
        killTimer(_p->systemTickId);
        _p->systemTickId = 0;
    }
    _p->systemTickIntervalMs = intervalMs;
    const Qt::TimerType timerType =
        intervalMs <= kSystemTickIntervalPausedMs ? Qt::PreciseTimer : Qt::CoarseTimer;
    _p->systemTickId = startTimer(intervalMs, timerType);
}

int PlaybackController::_desiredSystemTickIntervalMs() const
{
#if CGPLAY_HAS_TLRENDER
    if (!_p->player) {
        return kSystemTickIntervalIdleMs;
    }
#else
    if (_p->currentPath.isEmpty()) {
        return kSystemTickIntervalIdleMs;
    }
#endif
    if (_p->stateStub != 0) {
        return kSystemTickIntervalActiveMs;
    }
    return kSystemTickIntervalPausedMs;
}

int PlaybackController::_desiredUiTickIntervalMs() const
{
#if CGPLAY_HAS_TLRENDER
    if (!_p->player) {
        return kUiTickIntervalIdleMs;
    }
#else
    if (_p->currentPath.isEmpty()) {
        return kUiTickIntervalIdleMs;
    }
#endif
    if (_p->stateStub != 0) {
        return kUiTickIntervalActiveMs;
    }
    return kUiTickIntervalPausedMs;
}

void PlaybackController::_updateTimerCadence(bool force)
{
    const int desiredSystemTickMs = _desiredSystemTickIntervalMs();
    if (force || _p->systemTickIntervalMs != desiredSystemTickMs) {
        _restartSystemTickTimer(desiredSystemTickMs);
    }

    if (_p->tickTimer) {
        const int desiredUiTickMs = _desiredUiTickIntervalMs();
        if (force || _p->uiTickIntervalMs != desiredUiTickMs) {
            _p->uiTickIntervalMs = desiredUiTickMs;
            _p->tickTimer->setTimerType(
                desiredUiTickMs <= kUiTickIntervalActiveMs ? Qt::PreciseTimer : Qt::CoarseTimer);
            _p->tickTimer->setInterval(desiredUiTickMs);
        }
        if (!_p->tickTimer->isActive()) {
            _p->tickTimer->start();
        }
    }
}

// ─── File I/O ────────────────────────────────────────────────────────────────
bool PlaybackController::startupVideoReady() const
{
#if CGPLAY_HAS_TLRENDER && CGPLAY_HAS_FTK
    return !_p->startupVideoPath.isEmpty() && _p->startupTimeline.isFinished() &&
        static_cast<bool>(_p->startupTimeline.result());
#else
    return false;
#endif
}

void PlaybackController::primeStartupPlayer()
{
#if CGPLAY_HAS_TLRENDER && CGPLAY_HAS_FTK
    if (!startupVideoReady() || _p->primedPlayer) return;
    const auto timeline = _p->startupTimeline.result();
    try {
        const auto config = playerConfiguration(timeline, _p->cache, true);
        _p->primedOptions = config.options;
        _p->primedPlayer = tl::Player::create(_p->context, timeline, config.options);
    } catch (const std::exception&) {
        // The regular open path retries and reports decoder errors.
    }
#endif
}

void PlaybackController::prepareStartupVideo(
    const QString& path, const QString& codecHint, int width, int height, bool tryHardware)
{
#if CGPLAY_HAS_TLRENDER && CGPLAY_HAS_FTK
    if (codecHint != QStringLiteral("h264") && codecHint != QStringLiteral("hevc")) return;
    _p->startupVideoPath = path;
    const QFileInfo file(path);
    _p->startupModified = file.lastModified();
    _p->startupSize = file.size();
    tl::Options options;
    configureVideoThreads(options, codecHint);
    _p->startupHardware = tryHardware;
    if (tryHardware) options.ioOptions["FFmpeg/HWAccel"] = "1";
    // Deep frame-thread queues delay the first decoded image. Keep a smaller
    // queue for common movie sizes, leaving higher resolutions their full budget.
    if (QThread::idealThreadCount() > 16 && width > 0 && height > 0 &&
        qint64(width) * height <= 4096LL * 2160) {
        options.ioOptions["FFmpeg/ThreadCount"] = "4";
    }
    const auto nativePath = nativePlaybackPath(_p->context, path, options);
    _p->startupTimeline = QtConcurrent::run([context = _p->context, nativePath, options] {
        try {
            return tl::Timeline::create(context, nativePath, options);
        } catch (const std::exception&) {
            // Let the ordinary open path retry and report the native decoder error.
            return std::shared_ptr<tl::Timeline>{};
        }
    });
#else
    Q_UNUSED(path);
    Q_UNUSED(codecHint);
    Q_UNUSED(width);
    Q_UNUSED(height);
    Q_UNUSED(tryHardware);
#endif
}

void PlaybackController::openFile(const QString& path)
{
    openFile(path, 0.0);
}

void PlaybackController::openFile(const QString& path, double sequenceFpsOverride)
{
    openFile(path, sequenceFpsOverride, {});
}

void PlaybackController::openFile(
    const QString& path,
    double sequenceFpsOverride,
    const QString& codecHint,
    bool tryHardware)
{
    if (path.isEmpty()) return;

    cancelPendingOpen();
    QFileInfo fi(path);
    if (!fi.isFile()) {
        qWarning() << "[PlaybackController] File not found:" << path;
        Q_EMIT fileOpenFailed(path, QStringLiteral("File not found: %1").arg(path));
        return;
    }

    _createPlayer(path, sequenceFpsOverride, {}, codecHint, tryHardware);
}

bool PlaybackController::hardwareDecodeRequested() const { return _p->hardwareRequested; }
const QObject* PlaybackController::pendingConversion() const { return _p->transcodeJob.data(); }

void PlaybackController::cancelPendingOpen()
{
    ++_p->openGeneration;
    if (_p->transcodeJob) {
        _p->transcodeJob->cancel();
        _p->transcodeJob.clear();
    }
}

void PlaybackController::closeFile()
{
    const bool hadMedia = !_p->currentPath.isEmpty() || isValid();
    cancelPendingOpen();
    _destroyPlayer();
    _p->currentPath.clear();
    _resetMediaState();
    if (hadMedia) {
        Q_EMIT fileClosed();
    }
    _updateTimerCadence();
}

void PlaybackController::_resetMediaState()
{
    // Source-local state must be reset for both close and direct replacement.
    // Volume, playback multiplier and loop mode are session preferences.
    _p->frameStub = 0;
    _p->totalStub = 1;
    _p->fpsStub = 24.0;
    _p->lastReadAheadFrame = -1;
    _p->lastReadAheadTotal = -1;
    _p->inPoint = -1;
    _p->outPoint = -1;
    if (_p->cache) {
        _p->cache->onCacheInfoChanged(0.0f, 0.0f);
    }
    Q_EMIT cacheUsageChanged(0.0f, 0.0f);
    Q_EMIT playbackStateChanged(0);
    Q_EMIT inOutPointsChanged(-1, -1);
    Q_EMIT currentFrameChanged(0, 1);
    Q_EMIT fpsChanged(24.0);
}

QString PlaybackController::currentPath() const { return _p->currentPath; }

void PlaybackController::_createPlayer(
    const QString& path,
    double sequenceFpsOverride,
    const QString& logicalPath,
    const QString& codecHint,
    bool tryHardware)
{
    const QString sourcePath = logicalPath.isEmpty() ? path : logicalPath;

#if CGPLAY_HAS_TLRENDER && CGPLAY_HAS_FTK
    auto openWithTlRender = [&](const QString& mediaPath) -> bool {
        // Create timeline (like DJV)
        tl::Options tlOpts;
        if (sequenceFpsOverride > 0.0) {
            tlOpts.ioOptions["SeqIO/DefaultSpeed"] = QString::number(sequenceFpsOverride, 'f', 3).toStdString();
#if TLRENDER_VERSION_MAJOR > 0 || TLRENDER_VERSION_MINOR >= 27
            tlOpts.ioOptions["SeqIO/SpeedOverride"] = QString::number(sequenceFpsOverride, 'g', 17).toStdString();
#endif
        }
        configureVideoThreads(tlOpts, codecHint);
        if (tryHardware) tlOpts.ioOptions["FFmpeg/HWAccel"] = "1";
        const bool hintedVpFamily = isVpFamilyCodec(codecHint);
        const bool hintedAv1 = isAv1Codec(codecHint);
        if (hintedVpFamily) {
            tlOpts.ioOptions["FFmpeg/YUVToRGB"] = "1";
            tlOpts.ioOptions["FFmpeg/ThreadCount"] = "4";
        }
        if (hintedAv1) {
            tlOpts.ioOptions["FFmpeg/YUVToRGB"] = "1";
            tlOpts.ioOptions["FFmpeg/ThreadCount"] = "4";
        }
        std::shared_ptr<tl::Timeline> timeline;
        if (!_p->startupVideoPath.isEmpty()) {
            const QString preparedPath = std::exchange(_p->startupVideoPath, {});
            auto prepared = std::exchange(_p->startupTimeline, {});
            const QFileInfo file(mediaPath);
            if (mediaPath == preparedPath && sequenceFpsOverride == 0.0 && tryHardware == _p->startupHardware &&
                file.size() == _p->startupSize && file.lastModified() == _p->startupModified) {
                timeline = prepared.result();
            }
        }
        const bool preparedForStartup = static_cast<bool>(timeline);
        // The reader can fall back at the first frame. Also retry a device
        // that rejects the stream while constructing the timeline itself.
        if (!timeline && tryHardware) {
            try {
                timeline = tl::Timeline::create(_p->context, nativePlaybackPath(_p->context, mediaPath, tlOpts), tlOpts);
            } catch (const std::exception& e) {
                qWarning() << "[PlaybackController] Retrying with software decoding:" << e.what();
            }
            if (!timeline) {
                tryHardware = false;
                tlOpts.ioOptions.erase("FFmpeg/HWAccel");
            }
        }
        if (!timeline)
            timeline = tl::Timeline::create(_p->context, nativePlaybackPath(_p->context, mediaPath, tlOpts), tlOpts);

        if (!timeline) {
            qCritical() << "[PlaybackController] Timeline::create returned null for:"
                        << mediaPath << "— format may not be supported.";
            return false;
        }

        const auto codecIt = timeline->getIOInfo().tags.find("Video Codec");
        if (codecIt != timeline->getIOInfo().tags.end()) {
            const bool vpFamily = isVpFamilyCodec(QString::fromStdString(codecIt->second));
            const bool av1 = isAv1Codec(QString::fromStdString(codecIt->second));
            if (vpFamily && !hintedVpFamily) {
                // VP codecs use tlRender's slice-threaded compatibility path;
                // keep four workers for 4K decode throughput.
                tlOpts.ioOptions["FFmpeg/YUVToRGB"] = "1";
                tlOpts.ioOptions["FFmpeg/ThreadCount"] = "4";
                timeline = tl::Timeline::create(
                    _p->context, nativePlaybackPath(_p->context, mediaPath, tlOpts), tlOpts);
                if (!timeline) {
                    qCritical() << "[PlaybackController] VP RGB fallback failed for:" << mediaPath;
                    return false;
                }
                qInfo() << "[PlaybackController] VP-family RGB compatibility path:" << mediaPath;
            }
            if (av1 && !hintedAv1) {
                tlOpts.ioOptions["FFmpeg/YUVToRGB"] = "1";
                tlOpts.ioOptions["FFmpeg/ThreadCount"] = "4";
                timeline = tl::Timeline::create(
                    _p->context, nativePlaybackPath(_p->context, mediaPath, tlOpts), tlOpts);
                if (!timeline) {
                    qCritical() << "[PlaybackController] AV1 RGB compatibility path failed for:" << mediaPath;
                    return false;
                }
                qInfo() << "[PlaybackController] AV1 RGB compatibility path:" << mediaPath;
            }
        }

        // Normal file opens also need bounded startup queues for large hardware frames.
        const auto& video = timeline->getIOInfo().video;
        const bool largeHardwareVideo = tryHardware && !video.empty() && video.front().size.w > 4096;
        const auto config = playerConfiguration(timeline, _p->cache, preparedForStartup || largeHardwareVideo);
        const auto normalAudioGB = config.normalAudioGB;
        const bool primeCache = config.primeCache;
        auto player = std::exchange(_p->primedPlayer, {});
        if (!player || player->getTimeline() != timeline || !(_p->primedOptions == config.options)) {
            player = tl::Player::create(_p->context, timeline, config.options);
        }

        if (!player) {
            qCritical() << "[PlaybackController] Player::create returned null for:" << mediaPath;
            return false;
        }

        auto& tr = player->getTimeRange();
        const double fps = tr.duration().rate();
        const double duration = tr.duration().value();
        if (!std::isfinite(fps) || fps <= 0.0 || !std::isfinite(duration) ||
            duration < 1.0 || duration > std::numeric_limits<int>::max()) {
            qWarning() << "[PlaybackController] Player opened with invalid time range:"
                       << mediaPath << "fps=" << fps << "frames=" << duration;
            player->stop();
            return false;
        }

        const int total = static_cast<int>(duration);
        player->setVolume(_p->volume);
        player->setMute(_p->muted);
        // An existing file can still be rejected by the native reader or a
        // compatibility conversion. Commit only a fully constructed player.
        _destroyPlayer();
        _p->currentPath = sourcePath;
        _resetMediaState();
        _p->player = player;
        _p->hardwareRequested = tryHardware;
        if (_p->cache) {
            _p->cache->onCacheInfoChanged(0.0f, 0.0f);
        }
        _connectPlayer();
        if (primeCache) {
            auto* growth = new QTimer(this);
            growth->setSingleShot(true);
            const bool largeFrames = timeline->getIOInfo().video.front().size.w > 4096;
            connect(growth, &QTimer::timeout, this, [this, growth, largeFrames, owner = std::weak_ptr<tl::Player>(player),
                normalAudioGB, waitingForRestore = false, expected = _p->player->getCacheOptions()]() mutable {
                if (!_p->player || owner.lock() != _p->player) {
                    growth->deleteLater();
                    return;
                }
                auto options = _p->player->getCacheOptions();
                // Paused HEVC seeks and manual cache changes take ownership of the
                // window. Never grow or overwrite a window we did not install.
                if (!(options == expected)) {
                    auto seekWindow = expected;
                    seekWindow.videoGB *= .75F;
                    seekWindow.readBehind = 0.F;
                    if (largeFrames && expected.readBehind > 0.F && options == seekWindow) {
                        waitingForRestore = true;
                        growth->start(1000);
                    } else {
                        growth->deleteLater();
                    }
                    return;
                }
                if (waitingForRestore) {
                    waitingForRestore = false;
                    growth->start(4500);
                    return;
                }
                options.audioGB = normalAudioGB;
                // A jump to the full review cache can queue several gigabytes
                // of decoding while a second 4K window is opening.
                const float target = static_cast<float>(_p->cache->ramCacheSizeGB());
                const float increment = largeFrames ? 0.125F : 0.25F;
                if (options.videoGB + increment < target) {
                    options.videoGB += increment;
                    expected = options;
                    _p->player->setCacheOptions(options);
                    growth->start(largeFrames ? 1000 : 500);
                    return;
                }
                _p->player->setCacheOptions(options);
                _applyCacheOptions();
                growth->deleteLater();
                if (QCoreApplication::instance()->property("cgplay.overlayDebug").toBool())
                    qInfo() << "[StartupCache] Restored video GB" << _p->player->getCacheOptions().videoGB
                            << "audio GB" << _p->player->getCacheOptions().audioGB;
            });
            growth->start(2000);
        } else {
            _applyCacheOptions();
        }
        _applyPlaybackOptions();

        Q_EMIT fileOpened(sourcePath);
        if (_p->player != player) return true;
        Q_EMIT playerReady(player);
        if (_p->player != player) return true;

        // Restore and OTIO handlers may have sought synchronously. Report
        // their actual playhead instead of briefly publishing frame zero.
        Q_EMIT fpsChanged(fps);
        Q_EMIT currentFrameChanged(currentFrame(), total);
        Q_EMIT playbackOptionsChanged(_p->speedMultiplier, _p->loopMode);
        _p->fpsStub   = fps;
        _p->totalStub = total;
        _updateTimerCadence();
        return true;
    };

    try {
        if (isAv1Codec(codecHint)) {
            const quint64 generation = _p->openGeneration;
            auto* job = JobRunner::start(QStringLiteral("playback.av1-transcode"), this, 30 * 60 * 1000,
                [path](JobContext& context) { return ensureAv1Cache(context, path); });
            _p->transcodeJob = job;
            connect(job, &JobHandle::finished, this,
                [this, job, path, sourcePath, sequenceFpsOverride, generation](const JobOutcome& outcome) {
                    job->deleteLater();
                    if (_p->transcodeJob == job) _p->transcodeJob.clear();
                    if (generation != _p->openGeneration) return;
                    if (!outcome.succeeded()) {
                        Q_EMIT fileOpenFailed(sourcePath, outcome.errorMessage.isEmpty()
                            ? QStringLiteral("AV1 conversion did not complete.") : outcome.errorMessage);
                        return;
                    }
                    const QString cachePath = outcome.value.toString();
                    if (cachePath.isEmpty()) {
                        Q_EMIT fileOpenFailed(sourcePath, QStringLiteral("AV1 conversion returned no playable file."));
                        return;
                    }
                    _createPlayer(cachePath, sequenceFpsOverride, sourcePath, QStringLiteral("h264"));
                });
            return;
        }
        const bool knownPngMov = codecHint.trimmed().compare(QStringLiteral("png"), Qt::CaseInsensitive) == 0 &&
            QFileInfo(path).suffix().compare(QStringLiteral("mov"), Qt::CaseInsensitive) == 0;
        if (knownPngMov) {
            // MainWindow already probed this stream. Route known PNG MOV to
            // its working cache without a failed native open or a second probe.
            qInfo() << "[PlaybackController] Known PNG MOV compatibility path:" << sourcePath;
        }
        if (!knownPngMov && openWithTlRender(path)) {
            return;
        }

        const quint64 generation = _p->openGeneration;
        auto* job = JobRunner::start(
            QStringLiteral("playback.png-mov-transcode"),
            this,
            30 * 60 * 1000,
            [path, knownPngMov](JobContext& context) {
                return ensurePngMovCache(context, path, knownPngMov);
            });
        _p->transcodeJob = job;
        connect(job, &JobHandle::finished, this,
            [this, job, path, sourcePath, sequenceFpsOverride, generation](const JobOutcome& outcome) {
                job->deleteLater();
                if (_p->transcodeJob == job) {
                    _p->transcodeJob.clear();
                }
                if (generation != _p->openGeneration) {
                    return;
                }
                if (!outcome.succeeded()) {
                    if (outcome.state != JobState::Canceled) {
                        qWarning() << "[PlaybackController] Background transcode job failed:"
                                   << outcome.errorCode << outcome.errorMessage;
                    }
                    Q_EMIT fileOpenFailed(sourcePath, outcome.errorMessage.isEmpty()
                        ? QStringLiteral("Media conversion did not complete.") : outcome.errorMessage);
                    return;
                }
                const QString cachePath = outcome.value.toString();
                if (cachePath.isEmpty()) {
                    Q_EMIT fileOpenFailed(sourcePath, QStringLiteral("Media conversion returned no playable file."));
                    return;
                }
                _createPlayer(cachePath, sequenceFpsOverride, sourcePath, QStringLiteral("prores"));
            });
        return;
    } catch (const std::exception& e) {
        qCritical() << "[PlaybackController] Failed to open:" << path << "—" << e.what();
        Q_EMIT fileOpenFailed(sourcePath, QString::fromUtf8(e.what()));
    }
#else
    qWarning() << "[PlaybackController] tlRender not available; stub mode for" << path;
    _destroyPlayer();
    _p->currentPath = sourcePath;
    _resetMediaState();
    Q_EMIT fileOpened(sourcePath);
    _p->frameStub = 0;
    _p->totalStub = 100;
    Q_EMIT currentFrameChanged(0, 100);
    Q_EMIT fpsChanged(24.0);
    _updateTimerCadence();
#endif
}

void PlaybackController::_destroyPlayer()
{
    _p->hardwareRequested = false;
    _p->comparePath.clear();
    _p->compareSequenceFps = 0.;
    _p->lastVideoPercent = _p->lastAudioPercent = -1.F;
#if CGPLAY_HAS_TLRENDER
    _p->cacheInfoObserver.reset();
    if (_p->player) {
        _p->player->stop();
        _p->player.reset();
    }
#endif
    _p->stateStub = 0;
    _updateTimerCadence();
}

void PlaybackController::_applyCacheOptions()
{
#if CGPLAY_HAS_TLRENDER
    if (!_p->player || !_p->cache) return;
    auto options = _p->player->getCacheOptions();
    options.videoGB = static_cast<float>(_p->cache->ramCacheSizeGB());
    const double mediaRate = _p->player->getTimeRange().duration().rate();
    if (std::isfinite(mediaRate) && mediaRate > 0.0) {
        options.readBehind = static_cast<float>(_p->cache->readBehindFrames() / mediaRate);
    }
    // Preserve native audioGB and the current playhead/playback/compare state.
    _p->player->setCacheOptions(options);
#endif
}

void PlaybackController::_connectPlayer()
{
#if CGPLAY_HAS_TLRENDER
    if (!_p->player) return;

    // Get initial total frames from time range
    auto& tr = _p->player->getTimeRange();
    _p->totalStub = static_cast<int>(tr.duration().value());
    _p->fpsStub = tr.duration().rate();

    _p->cacheInfoObserver = ftk::Observer<tl::PlayerCacheInfo>::create(
        _p->player->observeCacheInfo(),
        [this](const tl::PlayerCacheInfo& value)
        {
            const float videoPercent = value.videoPercentage;
            const float audioPercent = value.audioPercentage;
            // The native cache also notifies on range movement. The public
            // percentage signal has no new information in that case.
            if (_p->lastVideoPercent == videoPercent && _p->lastAudioPercent == audioPercent) return;
            _p->lastVideoPercent = videoPercent;
            _p->lastAudioPercent = audioPercent;
            if (_p->cache) {
                _p->cache->onCacheInfoChanged(videoPercent, audioPercent);
            }
            Q_EMIT cacheUsageChanged(videoPercent, audioPercent);
        });
#endif
}

void PlaybackController::_tickTimer()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        const int actualState = playbackStateToInt(_p->player->getPlayback());
        if (actualState != _p->stateStub) {
            _p->stateStub = actualState;
            Q_EMIT playbackStateChanged(_p->stateStub);
            _updateTimerCadence();
        }

        int frame = sourceFrameIndex(*_p->player, _p->totalStub);
        if (frame != _p->frameStub) {
            _p->frameStub = frame;
            _enforceLoopBounds();
            frame = _p->frameStub; // may have been adjusted
            Q_EMIT currentFrameChanged(frame, _p->totalStub);

            // v1.5: 记录播放统计
            if (_p->stats) {
                FrameStat stat;
                stat.frame      = frame;
                stat.decodeMs   = 0.0;  // 无法从 Player API 获取精确值
                stat.renderMs   = 0.0;
                stat.totalMs    = 0.0;
                stat.dropped    = false;
                stat.hwDecoded  = false;
                _p->stats->recordFrame(stat);
            }

            // v1.1: 触发预读缓存
            if (_p->readAheadEnabled && _p->cache && _p->cache->readAheadCache()) {
                if (_p->lastReadAheadFrame != frame || _p->lastReadAheadTotal != _p->totalStub) {
                    _p->lastReadAheadFrame = frame;
                    _p->lastReadAheadTotal = _p->totalStub;
                    _p->cache->readAheadCache()->onPlayheadMove(frame, _p->totalStub);
                }
            }
        }
    }
#else
    if (_p->stateStub == 1) {
        _p->frameStub = (_p->frameStub + 1) % std::max(1, _p->totalStub);
        _enforceLoopBounds();
        Q_EMIT currentFrameChanged(_p->frameStub, _p->totalStub);

        if (_p->readAheadEnabled && _p->cache && _p->cache->readAheadCache()) {
            if (_p->lastReadAheadFrame != _p->frameStub || _p->lastReadAheadTotal != _p->totalStub) {
                _p->lastReadAheadFrame = _p->frameStub;
                _p->lastReadAheadTotal = _p->totalStub;
                _p->cache->readAheadCache()->onPlayheadMove(_p->frameStub, _p->totalStub);
            }
        }
    } else if (_p->stateStub == 2) {
        _p->frameStub = (_p->frameStub - 1 + _p->totalStub) % std::max(1, _p->totalStub);
        _enforceLoopBounds();
        Q_EMIT currentFrameChanged(_p->frameStub, _p->totalStub);

        if (_p->readAheadEnabled && _p->cache && _p->cache->readAheadCache()) {
            if (_p->lastReadAheadFrame != _p->frameStub || _p->lastReadAheadTotal != _p->totalStub) {
                _p->lastReadAheadFrame = _p->frameStub;
                _p->lastReadAheadTotal = _p->totalStub;
                _p->cache->readAheadCache()->onPlayheadMove(_p->frameStub, _p->totalStub);
            }
        }
    }
#endif
}

// ─── Accessors ────────────────────────────────────────────────────────────────
bool PlaybackController::isValid() const
{
#if CGPLAY_HAS_TLRENDER
    return _p->player != nullptr;
#else
    return !_p->currentPath.isEmpty();
#endif
}

int PlaybackController::currentFrame() const
{
#if CGPLAY_HAS_TLRENDER && CGPLAY_HAS_FTK
    // Paused seeks commit in tlRender before the next UI tick. A save or
    // note created in the same event must already see that exact frame.
    if (_p->player && _p->player->getPlayback() == tl::Playback::Stop)
        return sourceFrameIndex(*_p->player, _p->totalStub);
#endif
    return _p->frameStub;
}
int PlaybackController::totalFrames()  const { return _p->totalStub; }
double PlaybackController::fps()       const { return _p->fpsStub;   }
double PlaybackController::speedMultiplier() const { return _p->speedMultiplier; }
int PlaybackController::loopMode() const { return _p->loopMode; }
int PlaybackController::playbackState() const { return _p->stateStub; }

#if CGPLAY_HAS_TLRENDER
std::shared_ptr<tl::Player> PlaybackController::player() const {
    return _p->player;
}
#endif

#if CGPLAY_HAS_FTK
std::shared_ptr<ftk::Context> PlaybackController::context() const { return _p->context; }
std::shared_ptr<ftk::Style>   PlaybackController::style()   const { return _p->style;   }
#endif

// ─── Playback slots ───────────────────────────────────────────────────────────
void PlaybackController::play()    { forward(); }

void PlaybackController::pause()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) _p->player->setPlayback(tl::Playback::Stop);
    _p->stateStub = 0;
    Q_EMIT playbackStateChanged(0);
    _updateTimerCadence();
#else
    _p->stateStub = 0;
    Q_EMIT playbackStateChanged(0);
    _updateTimerCadence();
#endif
}

void PlaybackController::stop()    { pause(); }

void PlaybackController::forward()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        if (_p->player->getSpeedMult() != 1.0) {
            _p->player->setSpeedMult(1.0);
        }
        if (_p->player->getPlayback() != tl::Playback::Forward) {
            _p->player->setPlayback(tl::Playback::Forward);
        }
    }
    _p->stateStub = 1;
    Q_EMIT playbackStateChanged(1);
    _updateTimerCadence();
#else
    _p->stateStub = 1;
    Q_EMIT playbackStateChanged(1);
    _updateTimerCadence();
#endif
}

void PlaybackController::reverse()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        if (_p->player->getSpeedMult() != 1.0) {
            _p->player->setSpeedMult(1.0);
        }
        if (_p->player->getPlayback() != tl::Playback::Reverse) {
            _p->player->setPlayback(tl::Playback::Reverse);
        }
    }
    _p->stateStub = 2;
    Q_EMIT playbackStateChanged(2);
    _updateTimerCadence();
#else
    _p->stateStub = 2;
    Q_EMIT playbackStateChanged(2);
    _updateTimerCadence();
#endif
}

void PlaybackController::togglePlay()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->player->togglePlayback();
        _p->stateStub = playbackStateToInt(_p->player->getPlayback());
        Q_EMIT playbackStateChanged(_p->stateStub);
        _updateTimerCadence();
    }
#else
    if (_p->stateStub == 0) forward(); else stop();
#endif
}

void PlaybackController::nextFrame()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->releaseABRange();
        _p->player->frameNext();
    }
#else
    stop();
    _p->frameStub = std::min(_p->frameStub + 1, _p->totalStub - 1);
    Q_EMIT currentFrameChanged(_p->frameStub, _p->totalStub);
#endif
}

void PlaybackController::prevFrame()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->releaseABRange();
        _p->player->framePrev();
    }
#else
    stop();
    _p->frameStub = std::max(0, _p->frameStub - 1);
    Q_EMIT currentFrameChanged(_p->frameStub, _p->totalStub);
#endif
}

void PlaybackController::seekRelative(int deltaFrames)
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        const auto currentTime = _p->player->getCurrentTime();
        if (_p->loopMode == 0) {
            const auto& range = _p->abRangeActive ? _p->player->getInOutRange() : _p->player->getTimeRange();
            const double rate = range.duration().rate();
            const auto sourceStart = range.start_time().rescaled_to(rate);
            const qint64 totalFrames = std::max<qint64>(1, std::llround(range.duration().value()));
            const qint64 currentFrame = std::llround(currentTime.value_rescaled_to(rate) - sourceStart.value());
            // Normalize before calling the engine. Some native versions snap
            // out-of-range seeks to an endpoint and discard the overshoot.
            const qint64 targetFrame = ((currentFrame + static_cast<qint64>(deltaFrames)) % totalFrames +
                totalFrames) % totalFrames;
            _p->player->seek(sourceStart + OTIO_NS::RationalTime(static_cast<double>(targetFrame), rate));
        } else {
            _p->player->seek(currentTime + OTIO_NS::RationalTime(deltaFrames, currentTime.rate()));
        }
    }
#else
    _p->frameStub = static_cast<int>(std::clamp<qint64>(static_cast<qint64>(_p->frameStub) + deltaFrames,
        0, _p->totalStub - 1));
    Q_EMIT currentFrameChanged(_p->frameStub, _p->totalStub);
#endif
}

void PlaybackController::seekToFrame(int frame)
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        if (_p->abRangeActive)
            frame = _p->boundedFrame(frame, playbackStateToInt(_p->player->getPlayback()));
        const auto& range = _p->player->getTimeRange();
        const double rate = range.duration().rate();
        _p->player->seek(range.start_time().rescaled_to(rate) + OTIO_NS::RationalTime(frame, rate));
    }
#else
    _p->frameStub = std::clamp(frame, 0, _p->totalStub - 1);
    Q_EMIT currentFrameChanged(_p->frameStub, _p->totalStub);
#endif
}

void PlaybackController::gotoStart()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->releaseABRange();
        _p->player->gotoStart();
    }
#else
    stop();
    _p->frameStub = 0;
    Q_EMIT currentFrameChanged(0, _p->totalStub);
#endif
}

void PlaybackController::gotoEnd()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->releaseABRange();
        _p->player->gotoEnd();
    }
#else
    stop();
    _p->frameStub = _p->totalStub - 1;
    Q_EMIT currentFrameChanged(_p->frameStub, _p->totalStub);
#endif
}

void PlaybackController::setSpeed(double spd)
{
    if (!std::isfinite(spd) || spd <= 0.0 || _p->fpsStub <= 0.0) return;
    const double multiplier = spd / _p->fpsStub;
    if (_p->speedMultiplier == multiplier) return;
    _p->speedMultiplier = multiplier;
    _applyPlaybackOptions();
    Q_EMIT playbackOptionsChanged(_p->speedMultiplier, _p->loopMode);
}

void PlaybackController::setLoop(int mode)
{
    if (mode < 0 || mode > 2 || _p->loopMode == mode) return;
    _p->loopMode = mode;
    _applyPlaybackOptions();
    Q_EMIT playbackOptionsChanged(_p->speedMultiplier, _p->loopMode);
}

void PlaybackController::_applyPlaybackOptions()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        tl::Loop l = tl::Loop::Loop;
        if (_p->loopMode == 1) l = tl::Loop::Once;
        else if (_p->loopMode == 2) l = tl::Loop::PingPong;
        _p->player->setLoop(l);
        _p->player->setSpeed(_p->fpsStub * _p->speedMultiplier);
    }
#endif
}

// ─── In/Out Points (A/B Loop) ──────────────────────────────────────────────

void PlaybackController::setInPoint(int frame)
{
    frame = std::clamp(frame, 0, std::max(0, _p->totalStub - 1));
    if (frame == _p->inPoint) return;
    _p->inPoint = frame;
    Q_EMIT inOutPointsChanged(_p->inPoint, _p->outPoint);
}

void PlaybackController::setOutPoint(int frame)
{
    frame = std::clamp(frame, 0, std::max(0, _p->totalStub - 1));
    if (frame == _p->outPoint) return;
    _p->outPoint = frame;
    Q_EMIT inOutPointsChanged(_p->inPoint, _p->outPoint);
}

void PlaybackController::clearInPoint()
{
    if (!hasInPoint()) return;
    _p->inPoint = -1;
    Q_EMIT inOutPointsChanged(_p->inPoint, _p->outPoint);
}

void PlaybackController::clearOutPoint()
{
    if (!hasOutPoint()) return;
    _p->outPoint = -1;
    Q_EMIT inOutPointsChanged(_p->inPoint, _p->outPoint);
}

void PlaybackController::clearInOutPoints()
{
    if (!hasInPoint() && !hasOutPoint()) return;
    _p->inPoint = -1;
    _p->outPoint = -1;
    Q_EMIT inOutPointsChanged(_p->inPoint, _p->outPoint);
}

bool PlaybackController::hasInPoint() const { return _p->inPoint >= 0; }
bool PlaybackController::hasOutPoint() const { return _p->outPoint >= 0; }
int  PlaybackController::inPoint()   const { return _p->inPoint; }
int  PlaybackController::outPoint()  const { return _p->outPoint; }
bool PlaybackController::hasInOutRange() const {
    return _p->inPoint >= 0 && _p->outPoint >= 0 && _p->inPoint < _p->outPoint;
}

void PlaybackController::_enforceLoopBounds()
{
    // A delayed UI tick may see the opposite end of the *whole* source.
    // Validate both edges even when the native clock has already wrapped.
    const int target = _p->boundedFrame(_p->frameStub, _p->stateStub);
    if (target == _p->frameStub) return;
    _p->frameStub = target;
#if CGPLAY_HAS_TLRENDER
    seekToFrame(target);
#endif
}

// ─── Compare ────────────────────────────────────────────────────────────────────
std::function<bool()> PlaybackController::prepareCompare(const QString& path, int timeMode, double sequenceFps)
{
#if CGPLAY_HAS_TLRENDER && CGPLAY_HAS_FTK
    if (path.isEmpty() || !QFileInfo(path).isFile() || !_p->context) return {};
    try {
        tl::Options options;
        if (sequenceFps > 0.) {
            options.ioOptions["SeqIO/DefaultSpeed"] = QString::number(sequenceFps, 'f', 3).toStdString();
#if TLRENDER_VERSION_MAJOR > 0 || TLRENDER_VERSION_MINOR >= 27
            options.ioOptions["SeqIO/SpeedOverride"] = QString::number(sequenceFps, 'g', 17).toStdString();
#endif
        }
        const auto source = nativePlaybackPath(_p->context, path, options);
        auto timeline = tl::Timeline::create(_p->context, source, options);
        if (!timeline || timeline->getIOInfo().video.empty() ||
            timeline->getTimeRange().duration().value() <= 0.) return {};
        const double rate = source.isSeq() ? timeline->getTimeRange().duration().rate() : 0.;
        return [this, owner = QPointer<PlaybackController>(this), timeline, path, timeMode, rate] {
            if (!owner || !_p->player) return false;
            try {
                _p->player->setCompare({timeline});
                setCompareTime(timeMode);
                _p->comparePath = path;
                _p->compareSequenceFps = rate;
                return hasCompare();
            } catch (const std::exception& e) {
                qWarning() << "[PlaybackController] Cannot attach B:" << e.what();
                return false;
            }
        };
    } catch (const std::exception& e) {
        qWarning() << "[PlaybackController] Cannot open B:" << e.what();
    }
#endif
    return {};
}

void PlaybackController::setCompareFile(const QString& path)
{
    if (!isValid()) return;
    if (auto apply = prepareCompare(path)) apply();
}

QString PlaybackController::comparePath() const
{
    return hasCompare() ? _p->comparePath : QString();
}

double PlaybackController::compareSequenceFps() const
{
    return hasCompare() ? _p->compareSequenceFps : 0.;
}

int PlaybackController::compareTimeMode() const
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player && _p->player->getCompareTime() == tl::CompareTime::Absolute) return 1;
#endif
    return 0;
}

void PlaybackController::clearCompare()
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player && hasCompare()) _p->player->setCompare({});
#endif
    _p->comparePath.clear();
    _p->compareSequenceFps = 0.;
}

bool PlaybackController::hasCompare() const
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        return !_p->player->getCompare().empty();
    }
#endif
    return false;
}

void PlaybackController::setCompareTime(int mode)
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->player->setCompareTime(
            mode == 0 ? tl::CompareTime::Relative : tl::CompareTime::Absolute);
    }
#endif
}

// ─── Audio ────────────────────────────────────────────────────────────────────
float PlaybackController::getVolume() const
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) return _p->player->getVolume();
#endif
    return _p->volume;
}

bool PlaybackController::isMuted() const
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) return _p->player->isMuted();
#endif
    return _p->muted;
}

void PlaybackController::setVolume(float v)
{
    _p->volume = std::clamp(v, 0.0f, 1.0f);
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->player->setVolume(_p->volume);
    }
#endif
    Q_EMIT volumeChanged(_p->volume);
}

void PlaybackController::setMute(bool m)
{
    _p->muted = m;
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->player->setMute(m);
    }
#endif
    Q_EMIT muteChanged(m);
}

void PlaybackController::toggleMute()
{
    setMute(!isMuted());
}

// ─── Channel Mute (L/R independent) ────────────────────────────────────────
bool PlaybackController::isChannelMuted(int channel) const
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        const auto& chMute = _p->player->getChannelMute();
        if (channel >= 0 && channel < static_cast<int>(chMute.size()))
            return chMute[channel];
    }
#endif
    Q_UNUSED(channel);
    return false;
}

void PlaybackController::setChannelMute(int channel, bool mute)
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        auto chMute = _p->player->getChannelMute(); // copy
        if (channel >= 0) {
            if (channel >= static_cast<int>(chMute.size()))
                chMute.resize(channel + 1, false);
            chMute[channel] = mute;
        }
        _p->player->setChannelMute(chMute);
        Q_EMIT channelMuteChanged(channel, mute);
    }
#else
    Q_UNUSED(channel);
    Q_UNUSED(mute);
#endif
}

void PlaybackController::toggleChannelMute(int channel)
{
    setChannelMute(channel, !isChannelMuted(channel));
}

// ─── Audio Device ──────────────────────────────────────────────────────────
QString PlaybackController::getAudioDeviceName() const
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) return QString::fromStdString(_p->player->getAudioDevice().name);
#endif
    return {};
}

void PlaybackController::setAudioDevice(const QString& name)
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        tl::AudioDeviceID id;
        id.name = name.toStdString();
        _p->player->setAudioDevice(id);
        Q_EMIT audioDeviceChanged(name);
    }
#else
    Q_UNUSED(name);
#endif
}

QStringList PlaybackController::availableAudioDevices() const
{
    QStringList list;
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        list << QString::fromStdString(_p->player->getAudioDevice().name);
    }
    if (_p->context) {
        if (const auto audio = _p->context->getSystem<tl::AudioSystem>()) {
            for (const auto& device : audio->getDevices()) {
                list << QString::fromStdString(device.id.name);
            }
        }
    }
    list.removeAll(QString());
    list.removeDuplicates();
#endif
    if (list.isEmpty()) list << "Default";
    return list;
}

// ─── Audio Sync Offset ─────────────────────────────────────────────────────
double PlaybackController::getAudioOffset() const
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) return _p->player->getAudioOffset();
#endif
    return 0.0;
}

void PlaybackController::setAudioOffset(double seconds)
{
#if CGPLAY_HAS_TLRENDER
    if (_p->player) {
        _p->player->setAudioOffset(seconds);
        Q_EMIT audioOffsetChanged(seconds);
    }
#else
    Q_UNUSED(seconds);
#endif
}

// ─── v1.1 预读缓存开关 ────────────────────────────────────────────────────────
void PlaybackController::setReadAheadEnabled(bool enabled)
{
    _p->readAheadEnabled = enabled;
    if (!enabled) {
        _p->lastReadAheadFrame = -1;
        _p->lastReadAheadTotal = -1;
    }
    if (!enabled && _p->cache && _p->cache->readAheadCache())
        _p->cache->readAheadCache()->cancelPreload();
}

bool PlaybackController::isReadAheadEnabled() const
{
    return _p->readAheadEnabled;
}

PlaybackStats* PlaybackController::playbackStats() const
{
    return _p->stats;
}

} // namespace cgplay
