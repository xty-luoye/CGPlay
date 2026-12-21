#include "ApplicationInternal.h"
#ifdef CGPLAY_SHOT_IO
#include "ShotWorkspace.h"
#endif

#include "common/jobs/JobSystem.h"

#if CGPLAY_HAS_TLRENDER
#include <tlRender/Timeline/Player.h>
#include <ftk/Core/Observable.h>
#endif

#include <numeric>


namespace cgplay {

#if CGPLAY_HAS_TLRENDER
namespace {

// Paused seeks can enqueue a missing block *behind* the target after the
// forward block. On long-GOP HEVC this seeks the reader back to a keyframe
// and can leave the clock running for seconds without an updated image.
class PausedHevcSeekCache final : public QObject
{
public:
    explicit PausedHevcSeekCache(const std::shared_ptr<tl::Player>& player)
        : _player(player)
    {
        _seek = ftk::Observer<OTIO_NS::RationalTime>::create(player->observeSeek(),
            [this](const OTIO_NS::RationalTime& target) {
                const auto player = _player.lock();
                if (!player || player->getPlayback() != tl::Playback::Stop ||
                    !player->getCompare().empty()) return;
                const auto& options = player->getCacheOptions();
                if (options.readBehind <= 0.F || options.videoGB <= 0.F) return;
                const auto& frames = player->getCurrentVideo();
                if (!frames.empty() && std::abs((target - frames.front().time)
                    .value_rescaled_to(target.rate())) <= 1.) return;
                for (const auto& range : player->observeCacheInfo()->get().video)
                    if (range.contains(target)) return;

                _saved = options;
                _forward = options;
                // tlRender reserves at most one quarter of the cache for
                // earlier frames. Keep that space free while stopped so
                // restoring the original window cannot evict its leading edge.
                _forward.videoGB *= .75F;
                _forward.readBehind = 0.F;
                _pending = true;
                player->setCacheOptions(_forward);
            }, ftk::ObserverAction::Suppress);
        _playback = ftk::Observer<tl::Playback>::create(player->observePlayback(),
            [this](tl::Playback mode) {
                if (!_pending || mode == tl::Playback::Stop) return;
                // The notification precedes the native playback state commit.
                QTimer::singleShot(0, this, [this] {
                    const auto player = _player.lock();
                    if (player && player->getPlayback() != tl::Playback::Stop) restore();
                });
            }, ftk::ObserverAction::Suppress);
    }

    ~PausedHevcSeekCache() override { restore(); }

private:
    void restore()
    {
        if (!_pending) return;
        _pending = false;
        // An explicit cache change made while paused takes precedence.
        if (const auto player = _player.lock(); player && player->getCacheOptions() == _forward)
            player->setCacheOptions(_saved);
    }

    std::weak_ptr<tl::Player> _player;
    std::shared_ptr<ftk::Observer<OTIO_NS::RationalTime>> _seek;
    std::shared_ptr<ftk::Observer<tl::Playback>> _playback;
    tl::PlayerCacheOptions _saved, _forward;
    bool _pending = false;
};

} // namespace
#endif


void MainWindow::openFile(const QString& path)
{
    if (_p->sessionMgr && path.endsWith(QStringLiteral(".cgsession"), Qt::CaseInsensitive)) {
        if (_confirmSessionChange()) _p->sessionMgr->load(path);
        return;
    }
    _openFile(path, nullptr);
}

void MainWindow::_openPlaylistItem(const QString& path)
{
    auto* model = _p->playlist->model();
    const int row = _p->playlist->currentShotIndex();
    // The selection may change while the probe is running. Keep the source
    // row, not a filtered position or the first file with a matching path.
    if (row >= 0 && model->shotAt(row).path == path)
        _openFile(path, nullptr, model->index(row));
    else
        openFile(path);
}

MainWindow::MediaOpenProbe MainWindow::_startMediaProbe(QObject* owner, const QString& path, double sequenceFpsOverride)
{
    const auto mediaInfo = std::make_shared<MediaInfo>();
    auto* job = JobRunner::start(
        QStringLiteral("media.probe"),
        owner,
        8000,
        [path, sequenceFpsOverride, mediaInfo](JobContext& context) {
            *mediaInfo = MediaProbe::probe(path, sequenceFpsOverride, &context);
            return JobOutcome::success();
        });
    return {job, mediaInfo};
}

void MainWindow::_openFile(const QString& path, const MediaOpenProbe* prepared,
                           const QPersistentModelIndex& playlistItem)
{
    if (path.isEmpty()) return;
#ifdef CGPLAY_SHOT_IO
    if (shot::isScenePath(path)) {
        shot::showWorkspace(this, path, _p->playbackCtrl);
        return;
    }
#endif
    const bool fromPlaylist = playlistItem.isValid();
    // Supersede a slow AV1/PNG conversion immediately, including while the
    // replacement is still being probed or will ultimately be rejected.
    if (auto* controller = dynamic_cast<PlaybackController*>(_p->playbackCtrl.get()))
        controller->cancelPendingOpen();

    _p->pendingComparePath.clear();
    disconnect(_p->playlistOpenConnection);
    Q_EMIT mediaOpenRequested(path);

    _p->autoPlayPending = false;

    const QFileInfo incomingInfo(path);
    const QString incomingSuffix = incomingInfo.suffix().toLower();
    const bool isSequenceLikeStill = ReviewExport::isStillImage(path) &&
        (incomingSuffix == "exr" || incomingSuffix == "dpx");
    double sequenceFpsOverride = 0.0;
    if (isSequenceLikeStill && _p->playlist && _p->playlist->model()) {
        auto* playlistModel = _p->playlist->model();
        if (auto* session = dynamic_cast<SessionManager*>(_p->sessionMgr); session && session->isRestoring())
            sequenceFpsOverride = session->restoreFps(path);
        if (fromPlaylist) sequenceFpsOverride = playlistModel->shotAt(playlistItem.row()).fps;
        for (int i = 0; !fromPlaylist && sequenceFpsOverride <= 0 && i < playlistModel->shotCount(); ++i) {
            const auto& shot = playlistModel->shotAt(i);
            if (shot.path == path && shot.fps > 0.0) {
                sequenceFpsOverride = shot.fps;
                break;
            }
        }
        if (sequenceFpsOverride <= 0.0) {
            sequenceFpsOverride = _promptSequenceFps(path);
        }
    }

    if (_p->mediaProbeJob) {
        _p->mediaProbeJob->cancel();
        _p->mediaProbeJob.clear();
    }
    const quint64 generation = ++_p->mediaProbeGeneration;
    const auto probe = prepared ? *prepared : _startMediaProbe(this, path, sequenceFpsOverride);
    auto* job = probe.job;
    _p->mediaProbeJob = job;
    auto* session = dynamic_cast<SessionManager*>(_p->sessionMgr);
    const bool restoring = session && session->isRestoring();
    if (restoring) {
        // A review edit can supersede a restore during either the probe or
        // a compatibility conversion. Release only that request's state.
        session->setRestoreCancellation([this, generation] {
            if (generation != _p->mediaProbeGeneration) return;
            ++_p->mediaProbeGeneration;
            if (_p->mediaProbeJob) {
                _p->mediaProbeJob->cancel();
                _p->mediaProbeJob.clear();
            }
            if (auto* controller = dynamic_cast<PlaybackController*>(_p->playbackCtrl.get()))
                controller->cancelPendingOpen();
            disconnect(_p->playlistOpenConnection);
            _p->autoPlayPending = false;
            _p->pendingComparePath.clear();
        });
    }
    const auto finish = [this, job, path, restoring, sequenceFpsOverride, generation, mediaInfo = probe.info,
                         playlistItem, fromPlaylist](const JobOutcome& outcome) {
        job->deleteLater();
        if (_p->mediaProbeJob == job) {
            _p->mediaProbeJob.clear();
        }
        if (generation != _p->mediaProbeGeneration) {
            return;
        }
        if (fromPlaylist && !playlistItem.isValid()) {
            _p->pendingComparePath.clear();
            return;
        }
        if (mediaInfo->error == QStringLiteral("Media probe canceled")) {
            _p->pendingComparePath.clear();
            Q_EMIT mediaOpenFailed(path, mediaInfo->error);
            return;
        }
        if (!outcome.succeeded()) {
            _p->pendingComparePath.clear();
            Q_EMIT mediaOpenFailed(path, outcome.errorMessage.isEmpty()
                ? QStringLiteral("Media probing failed or was canceled.") : outcome.errorMessage);
            return;
        }
        // A rejected video must not tear down a working player, timeline,
        // or review. Missing probe tools and timeouts still allow native I/O.
        const bool invalidVideo = mediaInfo->isVideo && !mediaInfo->error.isEmpty() &&
            mediaInfo->error != QStringLiteral("ffprobe not found") &&
            !mediaInfo->error.contains(QStringLiteral("timed out"), Qt::CaseInsensitive);
        if (!mediaInfo->exists || invalidVideo) {
            _p->pendingComparePath.clear();
            Q_EMIT mediaOpenFailed(path, mediaInfo->error);
            return;
        }
        const int frames = mediaInfo->effectiveFrameCount();
        if (restoring) {
            auto* session = dynamic_cast<SessionManager*>(_p->sessionMgr);
            if (!session || !session->isRestoring() ||
                !session->acceptsMediaRange(mediaInfo->hasRealFrameCount || mediaInfo->isSequence ? frames : 0)) return;
        }
        if (fromPlaylist && playlistItem.isValid()) {
            const auto& item = _p->playlist->model()->shotAt(playlistItem.row());
            const double offset = item.otioSequence ? mediaInfo->firstFrame : 0;
            const double scale = item.fps > 0 && mediaInfo->fps > 0 ? mediaInfo->fps / item.fps : 1.;
            if (item.otioTrack >= 0 && frames > 0 && (mediaInfo->hasRealFrameCount || mediaInfo->isSequence) &&
                ((item.firstFrame - offset) * scale >= frames || item.lastFrame < offset)) {
                const auto reason = tr("剪辑范围超出源素材长度，已保留当前画面。");
                statusBar()->showMessage(reason, 8000);
                Q_EMIT mediaOpenFailed(path, reason);
                return;
            }
        }
        _openFileWithMediaInfo(path, sequenceFpsOverride, *mediaInfo, playlistItem);
    };
    if (prepared) {
        // Begin decoding immediately if the metadata arrived during window construction.
        if (const auto result = job->readyOutcome()) {
            finish(*result);
            return;
        }
    }
    connect(job, &JobHandle::finished, this, finish);
}

void MainWindow::_selectCompareB(const QString& path)
{
    if (path.isEmpty() || !_p->playbackCtrl || !_p->compareBar) return;
    _p->compareBar->show();
    if (_p->mediaProbeJob || _p->autoPlayPending) {
        // The A player may still belong to the previous media. Apply only the
        // latest B selection after its replacement player is ready.
        _p->pendingComparePath = path;
        return;
    }
    _p->pendingComparePath.clear();
    if (!_p->playbackCtrl->isValid()) return;
    if (auto* controller = dynamic_cast<PlaybackController*>(_p->playbackCtrl.get())) {
        double fps = 0.;
        if (MediaProbe::isStillImagePath(path) && _p->playlist) {
            auto* list = _p->playlist->model();
            for (int row = 0; row < list->shotCount(); ++row) {
                const auto& shot = list->shotAt(row);
                if (shot.path == path && shot.fps > 0.) { fps = shot.fps; break; }
            }
        }
        auto attach = controller->prepareCompare(path, 0, fps);
        if (!attach || !attach()) {
            statusBar()->showMessage(tr("无法打开对比素材 B。%1").arg(path), 8000);
            return;
        }
    } else {
        _p->playbackCtrl->setCompareFile(path);
        if (!_p->playbackCtrl->hasCompare()) return;
    }
    _p->compareBar->setShotBLabel(QFileInfo(path).completeBaseName());
    _p->compareBar->setCompareMode(5);
}

void MainWindow::_openFileWithMediaInfo(
    const QString& path,
    double sequenceFpsOverride,
    const MediaInfo& mediaInfo,
    const QPersistentModelIndex& playlistItem)
{
    // File existence and a successful metadata probe do not guarantee a
    // playable native timeline. Keep the review, subtitle workers, cache and
    // displayed media tied to the old player until the new one is ready.
    const auto commitMedia = [this, path, mediaInfo] {
        _resetMediaSession(path, SubtitleGenerationService::mediaFingerprint(path, mediaInfo.durationSeconds));
        _p->cacheManager->clear();
        if (auto* stats = _p->playbackCtrl->playbackStats()) stats->reset();
        if (_p->timeline) _p->timeline->setMediaPath(path);
        if (_p->timeline && _annoMgr) {
            _p->timeline->setReviewMarkers(review::index(_annoMgr->all()));
            _p->timeline->setActiveReview(_annoMgr->selectedAnnotationId());
        }
        // Apply after the timeline/player exists so tlRender's GPU viewport
        // receives the ACES options for the newly opened EXR item.
        const QString incomingSuffix = mediaInfo.extension.isEmpty() ? QFileInfo(path).suffix().toLower() : mediaInfo.extension;
        if (incomingSuffix == QStringLiteral("exr") && _p->ocioManager && _p->playbackCtrl->isValid()) {
            _p->ocioManager->applyExrSceneLinearDefaults();
            // Playback creates the tlRender video item asynchronously. Rebind
            // once after that item exists so its GPU display shader receives the
            // exact ACES 1.2 options instead of retaining the pre-open defaults.
            const quint64 generation = _p->mediaGenerationId;
            const auto initialColorOptions = _p->ocioManager->currentOptions();
            QTimer::singleShot(250, this, [this, generation, path, initialColorOptions] {
                if (generation != _p->mediaGenerationId || _p->currentPath != path ||
                    !_p->playbackCtrl->isValid()) return;
                // A loaded session or a user adjustment owns its selected transform;
                // this delayed GPU rebind must not replace it with EXR defaults.
                if (_p->ocioManager->currentOptions() != initialColorOptions) return;
                _p->ocioManager->applyExrSceneLinearDefaults();
            });
        }
        const QString codecText = formatCodecText(mediaInfo);
        const QString resText = mediaInfo.resolutionText();
        const QString session = _p->sessionMgr ? _p->sessionMgr->sessionPath() : QString{};
        const QFileInfo file(path);
        _p->topBar->setDocumentPaths(path, session);
        const QString bitrateUnit = _p->performanceService
            ? _p->performanceService->bitrateDisplayUnit()
            : QStringLiteral("auto");
        const QString bitrateText = QStringLiteral("码率: %1").arg(mediaInfo.bitrateText(bitrateUnit));
        if (_p->reviewPanel) {
            _p->reviewPanel->resetComposer();
            _p->reviewPanel->setMediaDetails(QStringLiteral("媒体信息\n\n%1\n\n分辨率   %2\n帧率   %3 FPS\n总帧数   %4\n编码   %5\n%6")
                .arg(file.fileName(),resText).arg(_p->playbackCtrl->fps(),0,'g',6)
                .arg(_p->playbackCtrl->totalFrames()).arg(codecText,bitrateText));
        }
        const QString fpsText = PerformanceService::formatFpsText(_p->playbackCtrl->fps() > 0.0 ? _p->playbackCtrl->fps() : mediaInfo.fps);
        _p->lblCodec->setText(codecText);
        _p->lblRes->setText(resText);
        _p->lblBitrate->setText(bitrateText);
        _p->lblFPS->setText(fpsText);
        if (_p->performanceService) {
            _p->performanceService->applyMediaInfo(mediaInfo, _p->playbackCtrl.get());
        } else if (_p->topBar) {
            _p->topBar->codecLabel()->setText(codecText);
            _p->topBar->resolutionLabel()->setText(resText);
            _p->topBar->fpsLabel()->setText(PerformanceService::formatFpsText(_p->playbackCtrl->fps() > 0.0 ? _p->playbackCtrl->fps() : mediaInfo.fps, 0));
        }
        CGPLAY_LOG().fileOpened(path, _p->playbackCtrl->totalFrames(), _p->playbackCtrl->fps(), 0, 0, codecText);
        if (_p->viewer && _p->playbackCtrl->isValid()) {
            _p->viewer->setFocus(Qt::OtherFocusReason);
        }
    };
    const auto* controller = dynamic_cast<PlaybackController*>(_p->playbackCtrl.get());
    const auto* manager = dynamic_cast<SessionManager*>(_p->sessionMgr);
    const bool keepB = controller && controller->hasCompare() && _p->compareBar &&
        !_p->compareBar->isAutoClearB() && !(manager && manager->isRestoring());
    const QString previousB = keepB ? controller->comparePath() : QString();
    const int previousTime = keepB ? controller->compareTimeMode() : 0;
    const double previousRate = keepB ? controller->compareSequenceFps() : 0.;
    const int previousMode = keepB ? _p->compareBar->compareMode() : 0;
    if (auto* events = _p->playbackCtrl->signalProxy()) {
        _p->playlistOpenConnection = connect(events, &PlaybackServiceSignals::fileOpened, this,
            [this, path, mediaInfo, sequenceFpsOverride, playlistItem, previousB, previousTime, commitMedia,
             previousRate, previousMode, fromPlaylist = playlistItem.isValid()](const QString& openedPath) {
                if (openedPath != path || _p->playbackCtrl->currentPath() != path) return;
                disconnect(_p->playlistOpenConnection);
                commitMedia();
#if CGPLAY_HAS_TLRENDER
                if (std::max(mediaInfo.width, mediaInfo.height) > 4096 &&
                    mediaInfo.codecName.compare(QStringLiteral("hevc"), Qt::CaseInsensitive) == 0) {
                    if (auto player = _p->playbackCtrl->player())
                        _pausedSeekCache = std::make_unique<PausedHevcSeekCache>(player);
                }
#endif
                if (auto* session = dynamic_cast<SessionManager*>(_p->sessionMgr)) {
                    if (session->isRestoring()) return;
                    session->activateReview(path);
                } else if (auto* service = resolveAnnotationService(_p->annotationService, _annoMgr.get())) {
                    service->clearAnnotations();
                    _autoLoadReview();
                }
                if (_p->compareBar) {
                    _p->compareBar->setShotALabel(QFileInfo(path).completeBaseName());
                    bool attached = false;
                    if (!previousB.isEmpty() && _p->pendingComparePath.isEmpty()) {
                        if (auto* ctrl = dynamic_cast<PlaybackController*>(_p->playbackCtrl.get())) {
                            auto commit = ctrl->prepareCompare(previousB, previousTime, previousRate);
                            attached = commit && commit();
                        }
                    }
                    _p->compareBar->setShotBLabel(attached ? QFileInfo(previousB).completeBaseName() : QStringLiteral("--"));
                    if (attached) _p->compareBar->setCompareMode(previousMode);
                    else if (_p->pendingComparePath.isEmpty() && _p->compareBar->compareMode() != 0)
                        _p->compareBar->setCompareMode(0);
                }
                if (fromPlaylist && !playlistItem.isValid()) return;
                if (_p->playlist && _p->playlist->model()) {
                    auto* playlistModel = _p->playlist->model();
                    int existingIndex = playlistItem.row();
                    for (int i = 0; existingIndex < 0 && i < playlistModel->shotCount(); ++i) {
                        if (playlistModel->shotAt(i).path == path) {
                            existingIndex = i;
                            break;
                        }
                    }
                    if (existingIndex < 0) {
                        playlistModel->addPath(path, mediaInfo, sequenceFpsOverride);
                        existingIndex = playlistModel->shotCount() - 1;
                    } else if (existingIndex >= 0) {
                        // Confirmed open metadata supersedes any older playlist probe for
                        // this row, including a sequence FPS chosen by the user.
                        playlistModel->updateMetadata(existingIndex, mediaInfo, sequenceFpsOverride);
                    }
                    if (existingIndex >= 0) {
                        playlistModel->setCurrentIndex(existingIndex);
                        const auto& item = playlistModel->shotAt(existingIndex);
                        if (fromPlaylist && item.otioTrack >= 0) {
                            const auto pb = _p->playbackCtrl;
                            const double offset = item.otioSequence ? mediaInfo.firstFrame : 0;
                            const double scale = item.fps > 0 && pb->fps() > 0 ? pb->fps() / item.fps : 1.0;
                            const int last = std::max(0, pb->totalFrames() - 1);
                            const int first = qRound(std::clamp((item.firstFrame - offset) * scale, 0., double(last)));
                            const int end = qRound(std::clamp((item.lastFrame - offset + 1.) * scale - 1., double(first), double(last)));
                            pb->setInPoint(first);
                            pb->setOutPoint(end);
                            pb->seekToFrame(first);
                        }
                    }
                }
            });
    }
    _p->autoPlayPending = mediaInfo.isVideo;
    const auto generation = _p->mediaProbeGeneration;
    const auto* sourceModel = playlistItem.model();
    Q_EMIT mediaPlayerOpening(path);
    if (generation != _p->mediaProbeGeneration) return;
    if (sourceModel && !playlistItem.isValid()) {
        disconnect(_p->playlistOpenConnection);
        _p->autoPlayPending = false;
        _p->pendingComparePath.clear();
        return;
    }
    if (auto* playback = dynamic_cast<PlaybackController*>(_p->playbackCtrl.get())) {
        auto* app = qobject_cast<Application*>(qApp);
        const auto hw = app ? app->hwDecodeManager() : nullptr;
        const bool tryHardware = hw && hw->shouldTryHardware(
            mediaInfo.codecName, mediaInfo.pixelFormat, mediaInfo.width, mediaInfo.height);
        playback->openFile(path, sequenceFpsOverride, mediaInfo.codecName, tryHardware);
        // An AV1 or PNG MOV conversion outlives the metadata probe. Follow
        // the original persistent index through sorts, moves and duplicates.
        // Bind the listeners to this job so completed opens leave none behind.
        if (const auto* conversion = playback->pendingConversion(); sourceModel && conversion &&
            generation == _p->mediaProbeGeneration) {
            const auto cancelRemoved = [this, playlistItem, generation, playback, conversion] {
                if (playlistItem.isValid() || generation != _p->mediaProbeGeneration ||
                    playback->pendingConversion() != conversion) return;
                playback->cancelPendingOpen();
                disconnect(_p->playlistOpenConnection);
                _p->autoPlayPending = false;
                _p->pendingComparePath.clear();
            };
            connect(sourceModel, &QAbstractItemModel::rowsRemoved, conversion, cancelRemoved);
            connect(sourceModel, &QAbstractItemModel::modelReset, conversion, cancelRemoved);
        }
    } else {
        _p->playbackCtrl->openFile(path, sequenceFpsOverride);
    }
}

void MainWindow::_resetMediaSession(const QString& path, const QString& fingerprint)
{
    _pausedSeekCache.reset();
    // Commit a new media identity before touching callbacks or progress UI.
    ++_p->mediaGenerationId;
    _p->currentPath = path;
    _p->currentMediaFingerprint = fingerprint;
    _p->subtitleSession.cancelTasks();
    if (_p->generatedSubtitleRefreshTimer) _p->generatedSubtitleRefreshTimer->stop();
    if (_p->translationPrePlaybackWaitTimer) _p->translationPrePlaybackWaitTimer->stop();
    for (const auto& progress : {_p->subtitleGenerationProgress, _p->translationPrePlaybackWaitProgress}) {
        if (progress) {
            const QSignalBlocker blocker(progress);
            progress->close();
        }
    }
    _p->subtitleGenerationProgress.clear();
    _p->translationPrePlaybackWaitProgress.clear();
    _p->subtitleSession.reset();
    if (!path.isEmpty()) {
        _p->subtitleSession.state().highQualityEnhancementLastDiagnostics = QJsonObject{
            {QStringLiteral("clearedForMediaSwitch"), true},
            {QStringLiteral("mediaFingerprint"), fingerprint},
            {QStringLiteral("mediaPath"), QFileInfo(path).absoluteFilePath()}};
    }
    if (_p->generatedSubtitleLabel) {
        _p->generatedSubtitleLabel->hide();
        _p->generatedSubtitleLabel->clear();
    }
    if (qApp) qApp->setProperty("cgplay.currentMediaHighQualityEnhancement", QString());
    // Also resets a previous EXR's manual-override suppression when switching
    // to another EXR, and restores color state on close, not only video open.
    if (_p->ocioManager) _p->ocioManager->clearExrSceneLinearDefaults();
}

void MainWindow::_closeCurrentMedia()
{
    disconnect(_p->playlistOpenConnection);
    Q_EMIT mediaOpenRequested({});
    _p->autoPlayPending = false;
    _p->pendingComparePath.clear();
    ++_p->mediaProbeGeneration;
    if (_p->mediaProbeJob) {
        _p->mediaProbeJob->cancel();
        _p->mediaProbeJob.clear();
    }
    _resetMediaSession({}, {});
    if (_p->topBar)
        _p->topBar->setDocumentPaths({}, _p->sessionMgr ? _p->sessionMgr->sessionPath() : QString{});
    if (auto* session = dynamic_cast<SessionManager*>(_p->sessionMgr)) {
        session->activateReview({});
    } else if (auto* annotationService = resolveAnnotationService(_p->annotationService, _annoMgr.get())) {
        annotationService->clearAnnotations();
        annotationService->selectAnnotation(QString());
    }
    _p->cacheManager->clear();
    if (auto* stats = _p->playbackCtrl->playbackStats()) {
        stats->reset();
    }
    _p->playbackCtrl->closeFile();
    if (_p->timeline) {
        _p->timeline->setMediaPath({});
        _p->timeline->setInOutPoints(-1, -1);
    }
    if (_p->reviewPanel) {
        _p->reviewPanel->refresh({}, 0);
        _p->reviewPanel->resetComposer();
        _p->reviewPanel->setMediaDetails({});
        _p->reviewPanel->selectById({});
    }
    if (_p->compareBar) {
        _p->compareBar->setShotALabel(QStringLiteral("--"));
        _p->compareBar->setShotBLabel(QStringLiteral("--"));
        _p->compareBar->setCompareMode(0);
    }
    if (_p->performanceService) {
        _p->performanceService->resetMediaInfo();
    } else {
        if (_p->lblCodec) {
            _p->lblCodec->setText("--");
        }
        if (_p->lblRes) {
            _p->lblRes->setText("--");
        }
        if (_p->lblBitrate) {
            _p->lblBitrate->setText("码率: --");
        }
        if (_p->lblFPS) {
            _p->lblFPS->setText("-- FPS");
        }
        if (_p->lblDropped) {
            _p->lblDropped->setText("Dropped:0");
        }
        if (_p->lblCache) {
            _p->lblCache->setText("Cache:0.0%");
        }
        if (_p->topBar) {
            _p->topBar->codecLabel()->setText("--");
            _p->topBar->resolutionLabel()->setText("--");
            _p->topBar->fpsLabel()->setText("-- FPS");
        }
    }
    if (_p->sessionMgr) {
        _p->sessionMgr->markDirty();
    }
}

double MainWindow::_promptSequenceFps(const QString& path) const
{
    static const QList<double> presets = {
        23.976, 24.0, 25.0, 29.97, 30.0, 48.0, 50.0, 59.94, 60.0
    };

    double defaultFps = 24.0;
    if (_p->playlist && _p->playlist->model()) {
        auto* playlistModel = _p->playlist->model();
        for (int i = 0; i < playlistModel->shotCount(); ++i) {
            const auto& shot = playlistModel->shotAt(i);
            if (shot.path == path && shot.fps > 0.0) {
                defaultFps = shot.fps;
                break;
            }
        }
    }

    // Background automation must never block on a modal FPS picker. The
    // deterministic default is also the same value used when a user cancels.
    if (qApp && qApp->property("cgplay.automationBackground").toBool()) {
        return defaultFps;
    }

    QStringList items;
    int defaultIndex = 0;
    for (int i = 0; i < presets.size(); ++i) {
        const QString text = QString::number(presets[i], 'f', presets[i] == std::floor(presets[i]) ? 0 : 3);
        items << text;
        if (std::abs(presets[i] - defaultFps) < 0.0005) {
            defaultIndex = i;
        }
    }

    bool ok = false;
    const QString selected = QInputDialog::getItem(
        const_cast<MainWindow*>(this),
        QStringLiteral("选择帧速率"),
        QStringLiteral("为当前 EXR/序列选择播放帧速率："),
        items,
        defaultIndex,
        true,
        &ok);
    if (!ok) {
        return defaultFps;
    }

    bool valueOk = false;
    const double value = selected.toDouble(&valueOk);
    return valueOk && value > 0.0 ? value : defaultFps;
}

void MainWindow::_autoLoadReview()
{
    if (_p->currentPath.isEmpty()) return;
    QString rp = AnnotationStorage::getReviewPath(_p->currentPath);
    if (!QFileInfo::exists(rp)) {
        const QFileInfo media(_p->currentPath);
        rp = media.absoluteDir().filePath(media.completeBaseName() + ".review.json");
        if (!QFileInfo::exists(rp)) return;
        for (const auto& other : media.absoluteDir().entryInfoList(QDir::Files | QDir::Hidden)) {
            if (!other.completeBaseName().compare(media.completeBaseName(), Qt::CaseInsensitive) &&
                other != media) return;
        }
    }
    QVector<AnnotationItem> anns;
    QString error;
    if (!AnnotationStorage::load(rp, &anns, &error)) {
        statusBar()->showMessage(tr("无法读取已保存的批注。%1").arg(error), 8000);
        return;
    }
    if (anns.isEmpty()) return;
    if (auto* annotationService = resolveAnnotationService(_p->annotationService, _annoMgr.get())) {
        annotationService->replaceAnnotations(anns);
    }
    if (_p->reviewPanel) {
        _p->reviewPanel->refresh(anns, _p->playbackCtrl->currentFrame(), _p->playbackCtrl->isValid() ? _p->playbackCtrl->fps() : 0.0);
    }
}

void MainWindow::_onAnnotationModeToggled(bool active) { _annoMode = active; }

void MainWindow::_toggleFullScreen()
{
    if (_p->fullscreen) _p->fullscreen->toggle();
}

void MainWindow::_showFullScreenChromeTemporarily()
{
    if (_p->fullscreen) _p->fullscreen->showChromeTemporarily();
}

void MainWindow::_hideFullScreenChrome()
{
    if (_p->fullscreen) _p->fullscreen->hideChrome();
}

void MainWindow::_layoutFullScreenOverlay()
{
    if (_p->fullscreen) _p->fullscreen->layoutOverlay();
}

void MainWindow::_setFullScreenChromeVisible(bool visible, bool forceApply)
{
    if (_p->fullscreen) _p->fullscreen->setChromeVisible(visible, forceApply);
}

void MainWindow::_setFullScreenCursorHidden(bool hidden)
{
    if (_p->fullscreen) _p->fullscreen->setCursorHidden(hidden);
}

void MainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    _layoutGeneratedSubtitleOverlay();
    _restoreAuxDocksAfterShow();
    if (!_p->splitterLayoutRestoredAfterShow) {
        _p->splitterLayoutRestoredAfterShow = true;
        QTimer::singleShot(0, this, [this]() {
            _restoreSplitterLayoutIfNeeded();
        });
    }
}

void MainWindow::resizeEvent(QResizeEvent* event)
{
    QMainWindow::resizeEvent(event);
    _queueGeneratedSubtitleOverlayLayout();
    _layoutFullScreenOverlay();
    if (!_p->sidePanelLayoutQueued) {
        _p->sidePanelLayoutQueued = true;
        QTimer::singleShot(0, this, [this] {
            _p->sidePanelLayoutQueued = false;
            _applyAdaptiveSidePanelLayout(false);
        });
    }
}

void MainWindow::_restoreAuxDocksAfterShow()
{
    if (_p->auxDocksRestoredAfterShow) {
        return;
    }
    _p->auxDocksRestoredAfterShow = true;
    // AI docks start closed. Their explicit menu actions own visibility;
    // neither persisted state nor a delayed show may reopen them at startup.
}

void MainWindow::_restoreSplitterLayoutIfNeeded()
{
    if (!_p->horzSplitter || !_p->playlist || !_p->centerSplitter) {
        return;
    }
    const auto constrainedSizes = [this](QList<int> sizes) {
        if (sizes.size() != _p->horzSplitter->count() || sizes.size() < 3) return sizes;
        sizes[0] = 0;
        const int leftIndex = 1;
        const int centerIndex = 2;
        const int rightIndex = sizes.size() > 3 ? sizes.size() - 1 : -1;
        const bool leftVisible = _p->leftVisible;
        const bool rightVisible = rightIndex >= 0 && _p->reviewPanel && _p->rightVisible;
        int left = leftVisible ? qBound(1, sizes[leftIndex], 520) : 0;
        int right = rightVisible ? qBound(1, sizes[rightIndex], 520) : 0;
        const int total = qMax(_p->horzSplitter->width(), 0);
        constexpr int minimumViewerWidth = 280;
        int sideBudget = qMax(0, total - minimumViewerWidth);
        while (left + right > sideBudget && (left > 1 || right > 1)) {
            if (left >= right && left > 1) --left;
            else if (right > 1) --right;
            else break;
        }
        sizes[leftIndex] = left;
        if (rightIndex >= 0) sizes[rightIndex] = right;
        sizes[centerIndex] = qMax(minimumViewerWidth, total - left - right);
        return sizes;
    };
    _applyAdaptiveSidePanelLayout(true);
    if (_p->userSettings) {
        const QString preset = safeWorkspaceName(_p->userSettings->value(QStringLiteral("workspace/preset"), QStringLiteral("默认审片")).toString());
        const QString workspacePath = _p->settingsProfileService
            ? _p->settingsProfileService->workspacePath(preset)
            : QString{};
        const bool hasSavedWorkspace = QFileInfo::exists(workspacePath) || QFileInfo::exists(workspacePath + QStringLiteral(".bak"));
        bool recovered = false;
        QString workspaceError;
        const bool workspaceLoaded = hasSavedWorkspace && _p->workspaceController &&
            _p->workspaceController->load(preset, &recovered, &workspaceError);
        if (!workspaceError.isEmpty()) {
            qWarning() << "[Workspace]" << workspaceError;
        }
        if (workspaceLoaded) {
                const WorkspaceProfile& workspace = _p->workspaceController->currentProfile();
                const auto playlist = workspace.panels.value(QStringLiteral("playlist"));
                const auto review = workspace.panels.value(QStringLiteral("review"));
                _p->sideWidthsCustom = playlist.size > 0 || review.size > 0;
                _p->leftVisible = workspace.panels.contains(QStringLiteral("playlist")) ? playlist.visible : true;
                _p->rightVisible = workspace.panels.contains(QStringLiteral("review")) ? review.visible : true;
                if (playlist.size > 0) _p->lastLeftPanelWidth = playlist.size;
                if (review.size > 0) _p->lastRightPanelWidth = review.size;
                // Startup workspace restoration must not open the AI dock.
                // Preserve any explicit open/close made in this session.
                if (_p->translationToggleAction) {
                    _p->translationToggleAction->setChecked(workspace.translationEnabled);
                }
                {
                    const bool requested = workspace.secondaryWindow;
                    const bool automationMode = qobject_cast<Application*>(qApp) && qobject_cast<Application*>(qApp)->isAutomationMode();
                    if (!automationMode) QTimer::singleShot(0, this, [requested] {
                        QList<QPointer<SecondaryWindow>> windows;
                        for (QWidget* window : qApp->topLevelWidgets()) {
                            if (auto* secondary = qobject_cast<SecondaryWindow*>(window)) windows.push_back(secondary);
                        }
                        if (requested && windows.isEmpty()) {
                            if (auto* app = qobject_cast<Application*>(qApp)) app->openNewWindow(true);
                        } else if (!requested) {
                            for (const auto& secondary : windows) if (secondary) secondary->close();
                        }
                    });
                }
                // The built-in default审片 preset is a recovery baseline, not a
                // user-customizable hidden-panel preset.  Keep both side panels
                // available when an older acceptance run wrote a partial file.
                if (preset == QStringLiteral("默认审片")) {
                    _p->leftVisible = true;
                    _p->rightVisible = true;
                }
                _applyAdaptiveSidePanelLayout(true);
                if (workspace.splitterSizes.size() == _p->horzSplitter->count()) {
                    QList<int> restored;
                    for (const int value : workspace.splitterSizes) restored.push_back(std::max(0, value));
                    _p->horzSplitter->setSizes(constrainedSizes(restored));
                }
                return;
        }
    }
    if (_p->windowSettings && _p->windowSettings->contains(QStringLiteral("layout/sidePanelSizes"))) {
        const QVariantList stored = _p->windowSettings
            ->value(QStringLiteral("layout/sidePanelSizes"))
            .toList();
        if (stored.size() == _p->horzSplitter->count()) {
            // Pre-design installations saved 160/160 as implicit defaults.
            // Migrate only that pair. Never replace deliberate manual widths.
            const bool custom = _p->windowSettings->value(QStringLiteral("layout/customSideWidths"),
                stored.value(1).toInt() != 160 || stored.value(3).toInt() != 160).toBool();
            if (!custom) return;
            _p->sideWidthsCustom = true;
            if (stored.value(1).toInt() > 0) _p->lastLeftPanelWidth = stored[1].toInt();
            if (stored.value(3).toInt() > 0) _p->lastRightPanelWidth = stored[3].toInt();
            QList<int> sizes;
            sizes.reserve(stored.size());
            for (const QVariant& value : stored) {
                sizes.push_back(std::max(0, value.toInt()));
            }
            sizes[0] = 0;
            if (!_p->leftVisible) sizes[1] = 0;
            if (_p->reviewPanel && !_p->rightVisible) sizes[sizes.size() - 1] = 0;
            _p->horzSplitter->setSizes(constrainedSizes(sizes));
        }
    }
}

void MainWindow::_applyAdaptiveSidePanelLayout(bool force)
{
    if (!_p->horzSplitter || !_p->playlist || !_p->centerSplitter || isFullScreen()) {
        return;
    }

    const int totalWidth = _p->horzSplitter->width();
    if (totalWidth <= 0) {
        return;
    }

    const int mode = totalWidth < 760 ? 0 : (totalWidth < 1220 ? 1 : 2);
    if (!force && mode == _p->sidePanelLayoutMode && totalWidth == _p->lastLayoutWidth)
        return;
    _p->sidePanelLayoutMode = mode;
    _p->lastLayoutWidth = totalWidth;
    const bool focus = _p->topBar->focusButton()->isChecked();
    bool showLeft = _p->leftVisible && !focus;
    bool showRight = _p->rightVisible && _p->reviewPanel && !focus;
    if (mode == 0 && showLeft && showRight) {
        showLeft = _p->activeSidePanel == 1;
        showRight = !showLeft;
    }
    // Keep side widgets alive at width 0 so the native splitter handle remains
    // available for dragging them back out after a full collapse.
    _p->playlist->setVisible(true);
    if (_p->reviewPanel) {
        _p->reviewPanel->setVisible(true);
    }

    if (_p->leftPanelAction) {
        const QSignalBlocker blocker(_p->leftPanelAction);
        _p->leftPanelAction->setChecked(_p->leftVisible);
    }
    if (_p->rightPanelAction) {
        const QSignalBlocker blocker(_p->rightPanelAction);
        _p->rightPanelAction->setChecked(_p->rightVisible);
    }

    const int defaultLeft = qBound(178, qRound(totalWidth * 321. / 1920.), 410);
    const int defaultRight = qBound(210, qRound(totalWidth * 373. / 1920.), 460);
    if (!_p->sideWidthsCustom) {
        _p->lastLeftPanelWidth = defaultLeft;
        _p->lastRightPanelWidth = defaultRight;
    }
    int leftWidth = showLeft ? qBound(1, _p->lastLeftPanelWidth, 520) : 0;
    int rightWidth = showRight ? qBound(1, _p->lastRightPanelWidth, 520) : 0;
    const int room = qMax(0, totalWidth - 320 - 2);
    if (leftWidth + rightWidth > room) {
        leftWidth = qRound(double(leftWidth) * room / qMax(1, leftWidth + rightWidth));
        rightWidth = room - leftWidth;
    }
    const int centerWidth = qMax(260, totalWidth - leftWidth - rightWidth - (_p->reviewPanel ? 2 : 1));
    _p->topBar->leftButton()->setChecked(showLeft);
    _p->topBar->rightButton()->setEnabled(_p->reviewPanel != nullptr);
    _p->topBar->rightButton()->setChecked(showRight);
    _p->sidePanelLayoutApplying = true;
    if (_p->reviewPanel) {
        _p->horzSplitter->setSizes({0, leftWidth, centerWidth, rightWidth});
    } else {
        _p->horzSplitter->setSizes({0, leftWidth, centerWidth});
    }
    _p->sidePanelLayoutApplying = false;
}

void MainWindow::_layoutTranslationStrip()
{
    // Legacy realtime translation strip was removed; generated subtitle overlay is the active UI.
}

void MainWindow::_setTranslationStripVisible(bool visible, bool refreshRuntime)
{
    Q_UNUSED(refreshRuntime);
    _p->translationStripVisible = visible;
    if (_p->generatedSubtitleLabel) {
        if (visible) {
            _p->generatedSubtitleLabel->hide();
        } else if (!_p->subtitleSession.state().generatedSubtitleCues.isEmpty()) {
            _updateGeneratedSubtitleForFrame(_p->playbackCtrl ? _p->playbackCtrl->currentFrame() : 0);
        }
    }
    if (_p->viewerShellLayout) {
        _p->viewerShellLayout->invalidate();
        _p->viewerShellLayout->activate();
    }
    if (_p->viewerShell) {
        _p->viewerShell->updateGeometry();
        _p->viewerShell->update();
    }
    if (_p->viewer) {
        _p->viewer->updateGeometry();
        _p->viewer->update();
    }
    if (_p->translationToggleAction) {
        const QSignalBlocker blocker(_p->translationToggleAction);
        _p->translationToggleAction->setChecked(visible);
    }
    if (_p->playbackBar) {
        _p->playbackBar->setTranslationVisible(visible);
    }
}

void MainWindow::_setupGeneratedSubtitleOverlay()
{
    if (_p->generatedSubtitleLabel || !_p->viewer) {
        return;
    }

    QWidget* host = _p->viewer->overlayParentWidget();
    if (!host) {
        host = _p->viewer;
    }

    auto* label = new QLabel(host);
    label->setObjectName(QStringLiteral("GeneratedSubtitleOverlayLabel"));
    label->setWordWrap(true);
    label->setAlignment(Qt::AlignCenter);
    label->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    label->setStyleSheet(QStringLiteral(
        "QLabel#GeneratedSubtitleOverlayLabel{"
        "color:#FFFFFF;background:transparent;"
        "border:none;"
        "font-size:22px;font-weight:800;padding:0px 8px;}"));
    auto* shadow = new QGraphicsDropShadowEffect(label);
    shadow->setBlurRadius(16);
    shadow->setOffset(0, 2);
    shadow->setColor(QColor(0, 0, 0, 210));
    label->setGraphicsEffect(shadow);
    label->hide();
    _p->generatedSubtitleLabel = label;
    _layoutGeneratedSubtitleOverlay();
}

void MainWindow::_queueGeneratedSubtitleOverlayLayout()
{
    if (_p->generatedSubtitleLayoutQueued) {
        return;
    }
    _p->generatedSubtitleLayoutQueued = true;
    QTimer::singleShot(16, this, [this]() {
        _p->generatedSubtitleLayoutQueued = false;
        _layoutGeneratedSubtitleOverlay();
    });
}

void MainWindow::_layoutGeneratedSubtitleOverlay()
{
    if (!_p->generatedSubtitleLabel || !_p->viewer) {
        return;
    }

    QWidget* host = _p->viewer->overlayParentWidget();
    if (!host) {
        host = _p->viewer;
    }
    if (_p->generatedSubtitleLabel->parentWidget() != host) {
        _p->generatedSubtitleLabel->setParent(host);
    }

    const QRect viewerRect = host->rect();
    const int margin = 22;
    const int maxWidth = std::max(80, viewerRect.width() - margin * 2);
    int width = maxWidth;
    int height = 82;
    const QString labelText = _p->generatedSubtitleLabel->text().trimmed();
    if (!labelText.isEmpty()) {
        const QFontMetrics metrics(_p->generatedSubtitleLabel->font());
        const int maxHeight = std::max(96, viewerRect.height() / 3);
        const QRect measured = metrics.boundingRect(
            QRect(0, 0, maxWidth, maxHeight),
            Qt::AlignCenter | Qt::TextWordWrap,
            labelText);
        width = std::clamp(measured.width() + 20, 80, maxWidth);
        height = std::clamp(measured.height() + 18, 36, maxHeight);
    }
    const int x = std::max(margin, (viewerRect.width() - width) / 2);
    // Keep generated translations above the common burned-in subtitle band so
    // hard-subbed videos do not make the translated overlay look invisible.
    const int bottomOffset = 124;
    const int y = std::clamp(
        viewerRect.height() - height - bottomOffset,
        margin,
        std::max(margin, viewerRect.height() - height - margin));
    _p->generatedSubtitleLabel->setGeometry(x, y, width, height);
    _p->generatedSubtitleLabel->raise();
}

} // namespace cgplay
