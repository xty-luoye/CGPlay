#include "ApplicationInternal.h"
#include "session/SessionManager.h"
#include "session/SessionFile.h"
#include <QCryptographicHash>
#include <QEventLoop>
#include <QSaveFile>
#include <QScopeGuard>
#include <QScopedValueRollback>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace cgplay {
QJsonArray MainWindow::_runSessionRestoreSmokeChecks(const QString& mediaPath)
{
    QJsonArray results;
    const QString evidence = qEnvironmentVariable("CGPLAY_SMOKE_EVIDENCE_DIR");
    const QString other = qEnvironmentVariable("CGPLAY_SMOKE_OTHER_VIDEO");
    const QString exr = qEnvironmentVariable("CGPLAY_SMOKE_EXR");
    const auto add = [&](const QString& name, bool passed, QJsonObject details = {}) {
        int visible = 0;
#ifdef Q_OS_WIN
        EnumWindows([](HWND window, LPARAM data) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid == GetCurrentProcessId() && IsWindowVisible(window)) ++*reinterpret_cast<int*>(data);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&visible));
#endif
        const bool background = qApp->property("cgplay.automationBackground").toBool();
        details.insert("background", background);
        details.insert("nativeVisibleWindows", visible);
        results.append(QJsonObject{{"name", name}, {"status", passed && background && visible == 0 ? "PASS" : "FAIL"},
            {"message", "Real session restoration with asynchronous media readiness"}, {"details", details}});
    };
    if (evidence.isEmpty() || !QFileInfo::exists(mediaPath) || !QFileInfo::exists(other) || !QFileInfo::exists(exr)) {
        add("Session fixture", false);
        return results;
    }
    const auto settle = [](int ms) {
        QEventLoop loop;
        QTimer::singleShot(ms, &loop, &QEventLoop::quit);
        loop.exec();
    };
    const auto waitFor = [&](const std::function<bool()>& ready) {
        QElapsedTimer timer;
        timer.start();
        while (!ready() && timer.elapsed() < 15000) settle(20);
        return ready();
    };
    // Use the production restore implementation and real player. Only the
    // snapshot destination is overridden so tests cannot touch user recovery.
    class TestSession final : public SessionManager {
    public:
        TestSession(MainWindow* window, std::shared_ptr<AnnotationManager> annotations,
            std::shared_ptr<OcioManager> ocio, QString path)
            : SessionManager(window, std::move(annotations), std::move(ocio)), _path(std::move(path)) {}
        QString recoveryPath() const override { return _path; }
    private:
        QString _path;
    } session(this, _annoMgr, _p->ocioManager, QDir(evidence).filePath("_autosave.cgsession"));
    auto* playback = _p->playbackCtrl.get();
    QScopedValueRollback<ISessionService*> testService(_p->sessionMgr, &session);
    int loaded = 0;
    int failed = 0;
    QObject receiver;
    connect(&session, &SessionManager::sessionLoaded, &receiver, [&](const QString&) { ++loaded; });
    connect(&session, &SessionManager::sessionLoadFailed, &receiver, [&](const QString&, const QString&) { ++failed; });
    const auto snapshot = [](const QString& path, int frame, int in, int out) {
        return QJsonObject{{"version", 1}, {"media", QJsonObject{{"current_path", path}, {"current_frame", frame}}},
            {"playback", QJsonObject{{"in_point", in}, {"out_point", out}}}};
    };
    const auto write = [&](const QJsonObject& data, const QString& path = QString()) {
        QSaveFile file(path.isEmpty() ? session.recoveryPath() : path);
        if (!file.open(QIODevice::WriteOnly)) return false;
        const auto bytes = QJsonDocument(data).toJson();
        return file.write(bytes) == bytes.size() && file.commit();
    };
    const auto digest = [&] {
        QFile file(session.recoveryPath());
        if (!file.open(QIODevice::ReadOnly)) return QByteArray{};
        return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
    };
    const auto state = [&] {
        return QJsonObject{{"path", playback->currentPath()}, {"in", playback->inPoint()},
            {"out", playback->outPoint()}, {"frame", playback->currentFrame()}, {"loaded", loaded}, {"failed", failed}};
    };
    const auto restore = [&](const QJsonObject& root) {
        if (!write(root) || !session.loadRecovery()) return false;
        return waitFor([&] { return !session.isRestoring(); });
    };

    _closeCurrentMedia();
    const auto saved = snapshot(mediaPath, 48, 24, 72);
    const bool accepted = write(saved) && session.loadRecovery();
    add("Session recovery waits for media readiness", accepted && session.isRestoring() &&
        QFileInfo::exists(session.recoveryPath()) && loaded == 0);
    const bool completed = waitFor([&] { return !session.isRestoring(); });
    settle(160);
    add("Session A-B and frame restored after open", completed && loaded == 1 && playback->inPoint() == 24 &&
        playback->outPoint() == 72 && playback->currentFrame() == 48 && playback->playbackState() == 0, state());
    add("Session recovery retained until explicit save", QFileInfo::exists(session.recoveryPath()) && session.hasUnsavedChanges());
    add("Session restored range screenshot", _p->timeline->grab().save(QDir(evidence).filePath("restored_range.png")));

    const int beforeStaleReady = loaded;
    const int beforeStaleFailure = failed;
    const bool staleAccepted = write(saved) && session.loadRecovery();
    // Model the completion signals of an older same-path transcode while
    // the current request is still probing; keep the real existing player.
    Q_EMIT playback->signalProxy()->fileOpened(mediaPath);
    Q_EMIT playback->signalProxy()->fileOpenFailed(mediaPath, QStringLiteral("older request failed"));
    add("Session ignores old same-path ready and failure during probe", staleAccepted && session.isRestoring() &&
        loaded == beforeStaleReady && failed == beforeStaleFailure && QFileInfo::exists(session.recoveryPath()));
    const bool freshReady = waitFor([&] { return !session.isRestoring(); });
    settle(160);
    add("Session accepts current readiness after stale signals", freshReady && loaded == beforeStaleReady + 1 &&
        playback->inPoint() == 24 && playback->outPoint() == 72 && playback->currentFrame() == 48, state());

    // A new same-path request must cancel an older restore, not merely match
    // its filename when either asynchronous open finishes.
    const int beforeSamePath = loaded;
    const quint64 beforeSameGeneration = _p->mediaGenerationId;
    const bool sameAccepted = write(saved) && session.loadRecovery();
    openFile(mediaPath);
    const bool sameOpened = waitFor([&] { return _p->mediaGenerationId > beforeSameGeneration && playback->isValid(); });
    settle(180);
    add("Session same-path reopen cancels stale restoration", sameAccepted && sameOpened && !session.isRestoring() &&
        loaded == beforeSamePath && !playback->hasInPoint() && !playback->hasOutPoint(), state());
    add("Session canceled recovery keeps snapshot", QFileInfo::exists(session.recoveryPath()));

    // Supersede the request between native fileOpened and playerReady.
    bool switchOnReady = true;
    QObject switchReceiver;
    connect(playback->signalProxy(), &PlaybackServiceSignals::fileOpened, &switchReceiver, [&](const QString& path) {
        if (switchOnReady && path == mediaPath) {
            switchOnReady = false;
            openFile(other);
        }
    });
    const int beforeSwitch = loaded;
    const bool switchAccepted = write(saved) && session.loadRecovery();
    const bool otherOpened = waitFor([&] { return playback->currentPath() == other && playback->isValid() && !session.isRestoring(); });
    settle(180);
    disconnect(playback->signalProxy(), nullptr, &switchReceiver, nullptr);
    add("Session queued completion cannot affect replacement", switchAccepted && otherOpened && loaded == beforeSwitch &&
        !playback->hasInPoint() && !playback->hasOutPoint(), state());

    const bool closeAccepted = write(saved) && session.loadRecovery();
    _closeCurrentMedia();
    settle(350);
    const auto preservedAfterClose = digest();
    session.clearRecovery(); // Same API called by MainWindow destruction.
    session.saveRecovery();
    add("Session close cancels pending media and preserves recovery", closeAccepted && !session.isRestoring() &&
        !playback->isValid() && !preservedAfterClose.isEmpty() && digest() == preservedAfterClose, state());

    const QString missing = QDir(evidence).filePath("missing_media.mp4");
    auto* list = _p->playlist->model();
    ShotItem sentinel;
    sentinel.path = mediaPath;
    sentinel.name = "keep";
    list->addShot(sentinel);
    list->setCurrentIndex(list->rowCount() - 1);
    const auto previous = list->toJson();
    auto malformed = saved;
    malformed["playlist"] = QJsonObject{{"shots", "invalid"}};
    add("Session invalid list preserves selection", write(malformed) && !session.loadRecovery() &&
        list->toJson() == previous && !session.isRestoring());
    auto missingSaved = snapshot(missing, 48, 24, 72);
    missingSaved["playlist"] = QJsonObject{{"shots", QJsonArray{}}};
    const bool missingWritten = write(missingSaved);
    const auto missingDigest = digest();
    const int beforeFailure = failed;
    const int beforeFailedLoad = loaded;
    const bool missingAccepted = missingWritten && session.loadRecovery();
    const bool failedReady = waitFor([&] { return !session.isRestoring(); });
    session.saveRecovery();
    session.clearRecovery();
    add("Session load failure ends pending state", missingAccepted && failedReady && failed == beforeFailure + 1 &&
        loaded == beforeFailedLoad, state());
    add("Session media failure preserves list", list->toJson() == previous);
    add("Session failed recovery cannot be overwritten or removed", !missingDigest.isEmpty() && digest() == missingDigest);

    const bool retried = restore(saved);
    settle(160);
    add("Session failure can be retried successfully", retried && playback->inPoint() == 24 && playback->outPoint() == 72 &&
        playback->currentFrame() == 48 && QFileInfo::exists(session.recoveryPath()), state());
    const auto noPoints = snapshot(mediaPath, 0, -1, -1);
    const bool cleared = restore(noPoints);
    settle(160);
    add("Session zero frame and empty A-B restored", cleared && playback->currentFrame() == 0 &&
        !playback->hasInPoint() && !playback->hasOutPoint(), state());

    const QString project = QDir(evidence).filePath("saved.cgsession");
    const int beforeProject = loaded;
    const bool projectAccepted = write(saved, project) && session.load(project);
    add("Session normal load signals only after ready", projectAccepted && session.isRestoring() && loaded == beforeProject);
    const bool projectReady = waitFor([&] { return !session.isRestoring(); });
    settle(160);
    add("Session saved project uses readiness contract", projectReady && loaded == beforeProject + 1 &&
        session.sessionPath() == project && !session.hasUnsavedChanges() && playback->inPoint() == 24 &&
        playback->outPoint() == 72 && playback->currentFrame() == 48, state());

    add("Legacy partial session keeps existing playlist", list->rowCount() > 0 && list->shotAt(0).path == mediaPath);
    list->setStatusColor(0, Qt::green);
    add("Session status-only edit marks dirty", session.hasUnsavedChanges());
    const bool savedAgain = session.save(project);
    playback->setInPoint(25);
    add("Session range-only edit marks dirty", savedAgain && session.hasUnsavedChanges());
    auto invalidColor = saved;
    invalidColor["playlist"] = QJsonObject{{"shots", QJsonArray{}}};
    invalidColor["ocio"] = QJsonObject{{"config_path", QDir(evidence).filePath("missing.ocio")}, {"enabled", true}};
    const auto beforeColor = list->toJson();
    const int colorFailures = failed;
    const bool denied = write(invalidColor) && session.loadRecovery() && waitFor([&] { return !session.isRestoring(); });
    add("Session rejected color preserves list and path", denied && failed == colorFailures + 1 &&
        list->toJson() == beforeColor && session.sessionPath() == project);

    // EXR defaults are rebound on a delayed timer. Restored view selections
    // must remain authoritative after that timer's deadline.
    openFile(exr);
    const bool exrReady = waitFor([&] { return playback->isValid() && playback->currentPath() == exr; });
    settle(400);
    const QString display = _p->ocioManager->currentDisplay();
    QString alternateView;
    for (const QString& view : _p->ocioManager->availableViews(display)) {
        if (view != _p->ocioManager->currentView()) { alternateView = view; break; }
    }
    QJsonObject exrSaved = snapshot(exr, 12, 4, 20);
    exrSaved.insert("ocio", QJsonObject{{"config_path", _p->ocioManager->currentConfigPath()},
        {"input", _p->ocioManager->currentInput()}, {"display", display}, {"view", alternateView},
        {"enabled", true}, {"exposure", 0.75}, {"gamma", 1.2}});
    const bool exrRestored = exrReady && !alternateView.isEmpty() && restore(exrSaved);
    settle(450);
    add("Session EXR range uses relative frames", exrRestored && playback->inPoint() == 4 && playback->outPoint() == 20 &&
        playback->currentFrame() == 12, state());
    add("Session restored EXR view survives delayed defaults", exrRestored && _p->ocioManager->currentView() == alternateView &&
        _p->ocioManager->isEnabled() && std::abs(_p->ocioManager->exposure() - .75f) < .001f &&
        std::abs(_p->ocioManager->gamma() - 1.2f) < .001f,
        {{"expectedView", alternateView}, {"actualView", _p->ocioManager->currentView()}});

    const quint64 beforeOrdinary = _p->mediaGenerationId;
    openFile(other);
    const bool ordinaryReady = waitFor([&] { return _p->mediaGenerationId > beforeOrdinary && playback->isValid(); });
    add("Session ordinary media replacement clears range", ordinaryReady && !playback->hasInPoint() && !playback->hasOutPoint());
    ShotItem clip;
    clip.path = mediaPath;
    clip.otioTrack = 0;
    clip.fps = 24;
    clip.firstFrame = 12;
    clip.lastFrame = 35;
    ShotItem second = clip;
    second.firstFrame = 48;
    second.lastFrame = 71;
    list->replaceShots({clip, second});
    for (int row : {0, 1}) {
        const auto generation = _p->mediaGenerationId;
        _openFile(mediaPath, nullptr, list->index(row));
        const bool ready = waitFor([&] {
            return _p->mediaGenerationId > generation && playback->isValid() && list->currentIndex() == row;
        });
        playback->pause();
        const auto& item = list->shotAt(row);
        const double scale = playback->fps() / item.fps;
        const bool positioned = waitFor([&] { return playback->currentFrame() == qRound(item.firstFrame * scale); });
        add(QStringLiteral("OTIO same source clip %1 uses its own range").arg(row),
            ready && positioned && playback->inPoint() == qRound(item.firstFrame * scale) &&
            playback->outPoint() == qRound((item.lastFrame + 1) * scale) - 1, state());
    }
    _closeCurrentMedia();
    session.newSession();
    add("Session new clears playlist and path", list->rowCount() == 0 && !session.hasUnsavedChanges() && !session.hasSession());
    QJsonObject audit;
    auto* ann=resolveAnnotationService(_p->annotationService,_annoMgr.get());
    auto readJson=[](const QString& path){QFile f(path);if(!f.open(QIODevice::ReadOnly))return QJsonObject{};return QJsonDocument::fromJson(f.readAll()).object();};
    auto start=snapshot(mediaPath,20,10,60);
    list->addShot(clip);list->setCurrentIndex(0);list->setStatusColor(0,Qt::red);
    start["playlist"]=list->toJson();
    audit["openA"]=restore(start);
    settle(200);
    if(ann){ann->createNote("unsaved-A");audit["notesBefore"]=ann->count();}
    auto invalid=snapshot(other,0,-1,-1);
    invalid["ocio"]=QJsonObject{{"config_path",QDir(evidence).filePath("does-not-exist.ocio")},{"enabled",true}};
    invalid["playlist"]=QJsonObject{{"shots",QJsonArray{}}};
    audit["before"]=state();
    audit["colorFinished"]=restore(invalid);settle(220);
    audit["after"]=state();audit["afterList"]=list->rowCount();
    if(ann)audit["notesAfter"]=ann->count();
    restore(start);settle(120);
    const auto empty=snapshot(QString(),0,-1,-1);
    auto emptySession=empty;emptySession["playlist"]=QJsonObject{{"shots",QJsonArray{}}};
    audit["emptyOK"]=restore(emptySession);settle(120);
    audit["emptyState"]=state();audit["emptyRows"]=list->rowCount();
    audit["emptyPlayer"]=playback->isValid();
    audit["emptySaved"]=session.save(QDir(evidence).filePath("roundtrip-empty.cgsession"));
    restore(start);settle(140);
    audit["pendingAccepted"]=write(start)&&session.loadRecovery();
    audit["wasPending"]=session.isRestoring();list->setStatusColor(0,Qt::green);
    audit["edited"]=list->statusColorAt(0).name();waitFor([&]{return !session.isRestoring();});
    audit["afterEdit"]=list->statusColorAt(0).name();
    const QString autoPath=QDir(evidence).filePath("auto.cgsession");
    session.save(autoPath);list->setStatusColor(0,Qt::blue);
    audit["beforeAuto"] = session.hasUnsavedChanges();
    session.enableAutoSave(100);
    settle(450);
    session.disableAutoSave();
    const auto recoveredShots = readJson(session.recoveryPath())["playlist"].toObject()["shots"].toArray();
    add("Disabled autosave has committed the last pending edit",
        !recoveredShots.isEmpty() && recoveredShots.first().toObject()["status_color"].toString() == "#ff0000ff");
    audit["afterAuto"]=session.hasUnsavedChanges();
    audit["autoFileColor"]=readJson(autoPath)["playlist"].toObject()["shots"].toArray().at(0).toObject()["status_color"];
    auto outside=snapshot(mediaPath,999999,888888,999999);
    audit["outsideBefore"]=state();audit["outsideAccepted"]=restore(outside);settle(160);audit["outsideAfter"]=state();
    AnnotationItem x;x.color=QColor(1,2,3,32);x.points.append(QPointF(10,10));
    const QString json=QDir(evidence).filePath("review.json");
    audit["export"]=ReviewExport::exportJson({x},json);
    audit["color"]=readJson(json)["annotations"].toArray().at(0).toObject()["color"];
    const QString alt=QDir(evidence).filePath("copy.mov");
    QFile::copy(mediaPath,alt);ShotItem protectedMedia=clip;protectedMedia.path=alt;list->addShot(protectedMedia);
    audit["beforeSize"]=double(QFileInfo(alt).size());audit["saveOverMedia"]=session.save(alt);audit["afterSize"]=double(QFileInfo(alt).size());
    audit["background"]=qApp->property("cgplay.automationBackground").toBool();
    const auto before = audit["before"].toObject();
    const auto after = audit["after"].toObject();
    add("Failed color preflight preserves source, frame, range and notes",
        before["path"] == after["path"] && before["frame"] == after["frame"] &&
        before["in"] == after["in"] && before["out"] == after["out"] &&
        audit["notesBefore"].toInt() == 1 && audit["notesAfter"].toInt() == 1, audit);
    add("Empty restore closes media and saves empty path",
        audit["emptyOK"].toBool() && !audit["emptyPlayer"].toBool() && audit["emptyRows"].toInt() == 0 &&
        audit["emptySaved"].toBool() && readJson(QDir(evidence).filePath("roundtrip-empty.cgsession"))["media"].toObject()["current_path"].toString().isEmpty());
    add("User edit supersedes pending restore", audit["wasPending"].toBool() &&
        audit["afterEdit"].toString() == "#00ff00");
    add("Automatic snapshot does not overwrite saved project",
        audit["beforeAuto"].toBool() && audit["afterAuto"].toBool() && audit["autoFileColor"].toString() == "#ff00ff00");
    add("Out of range session rejected before switching",
        audit["outsideAfter"].toObject()["failed"].toInt() == audit["outsideBefore"].toObject()["failed"].toInt() + 1 &&
        audit["outsideAfter"].toObject()["frame"] == audit["outsideBefore"].toObject()["frame"]);
    add("Export preserves annotation alpha",audit["export"].toBool() && audit["color"].toString()=="#20010203");
    add("Session cannot overwrite playlist source", !audit["saveOverMedia"].toBool() &&
        audit["beforeSize"].toDouble()>0 && audit["beforeSize"]==audit["afterSize"]);
    session.newSession();
    add("New session releases active player", !playback->isValid() && list->rowCount()==0);
    const auto go = [&](const QString& path, bool playlist = false) {
        const auto generation = _p->mediaGenerationId;
        if (playlist) _openPlaylistItem(path);
        else openFile(path);
        const bool ready = waitFor([&] {
            return generation != _p->mediaGenerationId && playback->isValid() &&
                playback->currentPath() == path && !session.isRestoring();
        });
        playback->pause();
        return ready;
    };
    const auto finishLoad = [&](const QString& path) {
        const int prior = loaded;
        openFile(path);
        return waitFor([&] { return !session.isRestoring(); }) && loaded == prior + 1;
    };
    const auto file = [&](const QString& name) { return QDir(evidence).filePath(name); };
    auto* controller = dynamic_cast<PlaybackController*>(playback);
    if (!ann || !controller || !_p->compareBar) {
        add("Session review services available", false);
        return results;
    }
    // Only use copies in this run's directory for sidecars and overwrite tests.
    const auto a = file("review-A.mp4"), b = file("review-B.mp4");
    const bool copies = QFile::copy(mediaPath, a) && QFile::copy(other, b);
    add("Isolated review media ready", copies && go(a));
    if (!copies || playback->currentPath() != a) return results;
    ann->createNote("saved A");
    const auto aId = ann->annotations().value(0).id;
    const auto sidecar = AnnotationStorage::getReviewPath(a);
    const bool stored = AnnotationStorage::save(ann->annotations(), sidecar);
    ann->createNote("unsaved A");
    const auto secondId = ann->annotations().value(1).id;
    const auto notesA = AnnotationCodec::encode(ann->annotations());
    add("Opening B keeps A private and clears selection", stored && notesA.size() == 2 &&
        go(b) && ann->count() == 0 && ann->selectedAnnotationId().isEmpty() && session.hasUnsavedChanges());
    ann->createNote("only B");
    const auto notesB = AnnotationCodec::encode(ann->annotations());
    const auto many = file("multi-media.cgsession");
    const bool savedMulti = session.save(many);
    const auto multi = readJson(many);
    add("Project records real runtime version and original format", savedMulti &&
        multi["version"].toInt() == 1 && multi["cgplay_version"].toString() == QCoreApplication::applicationVersion() &&
        !QCoreApplication::applicationVersion().isEmpty() && multi["cgplay_version"].toString() != "1.35",
        {{"version", multi["cgplay_version"]}});
    add("Project on B retains both unsaved and saved A edits", savedMulti && multi["annotations"] == notesB &&
        multi["annotations_by_media"].toObject()[SessionFile::mediaKey(a)].toArray() == notesA);
    list->setCurrentIndex(0);
    add("Playlist A restores cached edits ahead of the sidecar", go(a, true) &&
        AnnotationCodec::encode(ann->annotations()) == notesA && !ann->undo());
    add("Reopening the same path retains edits", go(a) && AnnotationCodec::encode(ann->annotations()) == notesA);
    const auto beforeMissing = _p->mediaGenerationId;
    openFile(missing);
    add("Missing replacement does not clear the current review", waitFor([&]{ return !_p->mediaProbeJob; }) &&
        _p->mediaGenerationId == beforeMissing && playback->currentPath() == a && AnnotationCodec::encode(ann->annotations()) == notesA);
    const auto invalidVideo = file("damaged.mp4");
    const auto beforeCorrupt = _p->mediaGenerationId;
    const bool writtenBadVideo = write(QJsonObject{{"not", "a video"}}, invalidVideo);
    openFile(invalidVideo);
    add("Unreadable video leaves previous player and review available", writtenBadVideo &&
        waitFor([&] { return !_p->mediaProbeJob; }) && playback->isValid() && playback->currentPath() == a &&
        beforeCorrupt == _p->mediaGenerationId && AnnotationCodec::encode(ann->annotations()) == notesA);
    session.newSession();
    add("Fresh open reads the saved sidecar only", go(a) && ann->count() == 1 &&
        ann->annotations().first().id == aId && !session.hasUnsavedChanges());
    const auto legacyMedia = file("legacy-review.mp4");
    const auto legacyReview = file("legacy-review.review.json");
    const bool legacyPrepared = QFile::copy(a, legacyMedia) && QFile::copy(sidecar, legacyReview);
    session.newSession();
    add("Legacy sidecar loads when its basename is unambiguous", legacyPrepared && go(legacyMedia) &&
        ann->count() == 1 && ann->annotations().first().id == aId);
    session.newSession();
    const bool ambiguous = QFile::copy(b, file("legacy-review.mov"));
    add("Legacy sidecar cannot leak between identical basenames", ambiguous && go(legacyMedia) && ann->count() == 0);
    add("Opening a saved project via the media entry restores B", finishLoad(many) &&
        playback->currentPath() == b && AnnotationCodec::encode(ann->annotations()) == notesB && !session.hasUnsavedChanges());
    add("Reopened project preserves inactive A including unsaved note", go(a) &&
        AnnotationCodec::encode(ann->annotations()) == notesA && ann->annotations().last().id == secondId);
    ann->clearAnnotations();
    const auto clearedProject = file("cleared.cgsession");
    const bool savedEmptyReview = go(b) && session.save(clearedProject);
    session.newSession();
    add("Cleared A cannot be resurrected by an older sidecar", savedEmptyReview && finishLoad(clearedProject) &&
        go(a) && ann->count() == 0);
    auto explicitEmpty = snapshot(a, 1, -1, -1);
    explicitEmpty["annotations"] = QJsonArray{};
    add("Explicit project review takes precedence over disk", restore(explicitEmpty) && ann->count() == 0);
    ann->createNote("keep this review");
    playback->setInPoint(2);
    playback->setOutPoint(66);
    playback->seekToFrame(17);
    waitFor([&] { return playback->currentFrame() == 17; });
    const auto keepState = state();
    const auto keepItems = AnnotationCodec::encode(ann->annotations());
    const auto keepList = list->toJson();
    const auto reject = [&](const QString& name, const QJsonValue& value, bool inactive = false) {
        auto broken = snapshot(b, 0, -1, -1);
        if (inactive) broken["annotations_by_media"] = QJsonObject{{a, value}};
        else broken["annotations"] = value;
        const bool rejected = write(broken) && !session.loadRecovery() && !session.isRestoring();
        add(name, rejected && state() == keepState && list->toJson() == keepList &&
            AnnotationCodec::encode(ann->annotations()) == keepItems, state());
    };
    const auto valid = keepItems.first().toObject();
    reject("Reject string instead of annotations without changing media", "invalid");
    reject("Reject duplicate IDs without partially applying a list", QJsonArray{valid, valid});
    reject("Reject damaged inactive review before switching", "invalid", true);
    const auto badField = [&](const QString& field, const QJsonValue& value, const QString& name) {
        auto bad = valid;
        bad["id"] = "second";
        bad[field] = value;
        reject(name, QJsonArray{valid, bad});
    };
    badField("id", " ", "Reject blank ID");
    badField("frame", -20, "Reject negative frame");
    badField("frame", 2.5, "Reject fractional frame");
    badField("type", 300, "Reject unsupported annotation type");
    badField("status", 3, "Reject unsupported review status");
    badField("color", "#wrong", "Reject malformed annotation color");
    badField("points", QJsonArray{QJsonArray{0, "7"}}, "Reject non-numeric coordinate");
    badField("points", QJsonArray{}, "Reject empty coordinates");
    badField("comments", QJsonArray{QJsonObject{{"text", "a"}, {"status", 10}}}, "Reject malformed comment status");
    badField("comments", QJsonArray{QJsonObject{{"text", 77}}}, "Reject malformed comment text");
    // Verify direct plugin/manager consumers have the same all-or-nothing rule.
    if (auto* contributor = ServiceLocator::getService<ISessionContributor>())
        contributor->deserializeFrom(QJsonObject{{"annotations", QJsonArray{valid, valid}}});
    _annoMgr->deserializeFrom(QJsonObject{{"annotations", "not an array"}});
    add("Contributor and manager reject corrupt replacements", AnnotationCodec::encode(ann->annotations()) == keepItems);
    const auto invalidProject = file("bad-project.cgsession");
    const auto failedBeforeNormal = failed;
    auto badNormal = snapshot(b, 1, -1, -1);
    badNormal["annotations"] = "invalid";
    add("Normal project loader rejects malformed notes without replacing A",
        write(badNormal, invalidProject) && !session.load(invalidProject) && failed == failedBeforeNormal + 1 &&
        playback->currentPath() == a && playback->currentFrame() == 17 && AnnotationCodec::encode(ann->annotations()) == keepItems);
    const auto keptProject = file("preserved.cgsession");
    add("Subsequent valid save preserves the surviving review", session.save(keptProject) &&
        readJson(keptProject)["annotations"].toArray() == keepItems);

    const auto priorGeneration = _p->mediaGenerationId;
    const bool probingNewProject = write(snapshot(b, 0, -1, -1)) && session.loadRecovery() && session.isRestoring();
    ann->createNote("entered while loading");
    add("An edit while probing supersedes the pending project", probingNewProject &&
        !session.isRestoring() && waitFor([&]{ return !_p->mediaProbeJob; }) && ann->count() == 2 &&
        playback->currentPath() == a && _p->mediaGenerationId == priorGeneration && session.hasUnsavedChanges());
    const auto beforeProbeEdits = AnnotationCodec::encode(ann->annotations());
    const bool markerPending = write(snapshot(b, 0, -1, -1)) && session.loadRecovery() && session.isRestoring();
    playback->setInPoint(9);
    const bool markerWon = !session.isRestoring();
    settle(150);
    add("A marker edit during a pending probe survives its completion", markerPending && markerWon &&
        playback->currentPath() == a && playback->inPoint() == 9 && session.hasUnsavedChanges() &&
        AnnotationCodec::encode(ann->annotations()) == beforeProbeEdits,
        {{"canceledAtEdit", markerWon}, {"media", playback->currentPath()}, {"in", playback->inPoint()}});

    // B is deliberately absent from the playlist. The native timeline,
    // actual time mapping and toolbar parameters must all survive reopening.
    session.newSession();
    const bool openedCompareA = go(a);
    for (const bool automatic : {true, false}) {
        const auto label = automatic ? QStringLiteral("auto") : QStringLiteral("keep");
        auto* bar = _p->compareBar;
        bar->setAutoClearB(automatic);
        _selectCompareB(b);
        playback->setCompareTime(automatic ? 0 : 1);
        bar->setWipeCenter(.25F, .75F);
        bar->setWipeRotation(45.F);
        bar->setOverlay(.375F);
        bar->setCompareMode(5);
        const auto target = file("compare-" + label + ".cgsession");
        const bool savedCompare = openedCompareA && playback->hasCompare() && session.save(target);
        const auto compareData = readJson(target);
        const auto co = compareData["compare"].toObject();
        add("Compare B stored outside playlist " + label, savedCompare && co["path"].toString() == b &&
            co["time_mode"].toInt(-1) == (automatic ? 0 : 1) && list->rowCount() == 1);
        const auto beforeSize = QFileInfo(b).size();
        add("Compare B protected against project overwrite " + label, !session.save(b) &&
            beforeSize > 0 && QFileInfo(b).size() == beforeSize && session.sessionPath() == target);
        playback->clearCompare();
        bar->setCompareMode(0);
        bar->setOverlay(.5F);
        const bool reopened = finishLoad(target);
        add("Native B restored with time mapping and options " + label, reopened &&
            playback->hasCompare() && controller->comparePath() == b && bar->compareMode() == 5 &&
            controller->compareTimeMode() == (automatic ? 0 : 1) && bar->isAutoClearB() == automatic &&
            bar->shotBLabel() == QFileInfo(b).completeBaseName() && std::abs(bar->overlayAmount() - .375F) < .002F &&
            std::abs(bar->wipeCenterX() - .25F) < .002F && std::abs(bar->wipeCenterY() - .75F) < .002F &&
            std::abs(bar->wipeRotation() - 45.F) < .11F && !session.hasUnsavedChanges(),
            {{"mode", bar->compareMode()}, {"hasB", playback->hasCompare()}, {"path", controller->comparePath()}});
        if (!automatic) {
            auto badCompare = compareData;
            auto badOptions = co;
            badOptions["path"] = missing;
            badCompare["compare"] = badOptions;
            const auto failCount = failed, doneCount = loaded;
            const auto unchangedGeneration = _p->mediaGenerationId;
            add("Missing B rejected before changing A or previous B", restore(badCompare) &&
                failed == failCount + 1 && loaded == doneCount && unchangedGeneration == _p->mediaGenerationId &&
                playback->currentPath() == a && playback->hasCompare() && controller->comparePath() == b);
            badOptions["path"] = b;
            badOptions["overlay"] = -1;
            badCompare["compare"] = badOptions;
            add("Invalid comparison settings do not mutate live state", write(badCompare) && !session.loadRecovery() &&
                playback->hasCompare() && controller->comparePath() == b && bar->compareMode() == 5);
        }
        add("Ordinary replacement follows auto-clear setting " + label, go(a) &&
            playback->hasCompare() == !automatic && bar->compareMode() == (automatic ? 0 : 5) &&
            (automatic ? controller->comparePath().isEmpty() : controller->comparePath() == b));
    }
    auto legacyCompare = snapshot(a, 0, -1, -1);
    legacyCompare["compare"] = QJsonObject{{"mode", 5}};
    add("Legacy mode lacking B cannot leave a phantom comparison", restore(legacyCompare) &&
        !playback->hasCompare() && _p->compareBar->compareMode() == 0);
    auto sequence = controller->prepareCompare(exr, 1, 30.);
    const auto sequencePath = file("compare-sequence.cgsession");
    const bool sequenceReady = sequence && sequence() && session.save(sequencePath);
    playback->clearCompare();
    const bool sequenceRestored = sequenceReady && finishLoad(sequencePath);
    add("EXR comparison restores source, frame rate and mapping", sequenceRestored &&
        controller->comparePath() == exr && controller->compareTimeMode() == 1 &&
        std::abs(controller->compareSequenceFps() - 30.) < .01, {{"fps", controller->compareSequenceFps()}});
    playback->clearCompare();
    _p->compareBar->setAutoClearB(true);

    const auto deferred = file("background.cgsession");
    ann->createNote("before async write");
    session.saveRecovery();
    const auto checkpoint = digest();
    session.requestSave(false, deferred);
    const bool scheduled = session.isSaving();
    ann->createNote("while writing");
    const bool asyncReady = waitFor([&] { return !session.isSaving(); });
    add("Edit during background save stays dirty and recoverable", scheduled && asyncReady &&
        session.hasUnsavedChanges() && session.sessionPath() == deferred && !checkpoint.isEmpty() &&
        checkpoint == digest() && readJson(deferred)["annotations"].toArray().size() == 1 && ann->count() == 2);
    session.requestSave();
    session.finishPendingSave();
    add("Close barrier commits all later edits before clearing recovery", !session.isSaving() &&
        !session.hasUnsavedChanges() && !session.hasRecoverySession() &&
        readJson(deferred)["annotations"].toArray().size() == 2);
    ann->createNote("cannot overwrite");
    session.saveRecovery();
    const auto onFailure = digest();
    session.requestSave(false, file("absent-directory/save.cgsession"));
    session.finishPendingSave();
    add("Failed background save retains path, recovery and dirty state", session.sessionPath() == deferred &&
        session.hasUnsavedChanges() && !onFailure.isEmpty() && onFailure == digest() &&
        readJson(deferred)["annotations"].toArray().size() == 2);
    int commits = 0;
    QObject commitReceiver;
    connect(&session, &SessionManager::sessionSaved, &commitReceiver, [&](const QString&) { ++commits; });
    const auto one = file("queued-first.cgsession"), two = file("queued-second.cgsession");
    session.requestSave(false, one);
    ann->createNote("queued 2");
    session.requestSave();
    ann->createNote("queued 3");
    session.requestSave();
    ann->createNote("different destination");
    session.requestSave(false, two);
    const bool returnedBeforeCommit = commits == 0 && session.isSaving();
    session.finishPendingSave();
    add("Rapid saves coalesce without blocking or losing Save As", returnedBeforeCommit && commits == 3 &&
        session.sessionPath() == two && !session.hasUnsavedChanges() &&
        readJson(one)["annotations"].toArray().size() == 5 && readJson(two)["annotations"].toArray().size() == 6,
        {{"commits", commits}, {"first", readJson(one)["annotations"].toArray().size()},
         {"second", readJson(two)["annotations"].toArray().size()}});
    session.newSession();

    ShotItem manyShot;
    manyShot.path = a;
    manyShot.name = "Repeated take";
    manyShot.lastFrame = 143;
    manyShot.fps = 24.;
    constexpr int rowCount = 5000;
    const bool filled = list->replaceShots(std::vector<ShotItem>(rowCount, manyShot));
    const auto large = file("large.cgsession");
    const auto syncLarge = file("large-sync.cgsession");
    QElapsedTimer timing;
    timing.start();
    const bool syncOk = session.save(syncLarge);
    const double syncMs = timing.nsecsElapsed() / 1000000.;
    list->setStatusColor(rowCount - 1, Qt::red);
    timing.restart();
    session.requestSave(false, large);
    const double dispatchMs = timing.nsecsElapsed() / 1000000.;
    const bool stillWriting = session.isSaving();
    bool responsive = false;
    QTimer::singleShot(0, &commitReceiver, [&] { responsive = session.isSaving(); });
    const bool finishedLarge = waitFor([&] { return !session.isSaving(); });
    const double endMs = timing.nsecsElapsed() / 1000000.;
    const auto largeRows = readJson(large)["playlist"].toObject()["shots"].toArray();
    add("Large playlist saves immutable rows off the event loop", filled && syncOk && stillWriting && finishedLarge &&
        !session.hasUnsavedChanges() && largeRows.size() == rowCount &&
        largeRows.last().toObject()["status_color"].toString() == "#ffff0000",
        {{"rows", rowCount}, {"syncMs", syncMs}, {"dispatchMs", dispatchMs}, {"finishedMs", endMs},
         {"eventBeforeCompletion", responsive}, {"bytes", QFileInfo(large).size()}});
    session.newSession();
    // A single batch notification keeps restore linear and clears undo
    // history instead of publishing a partial collection per annotation.
    QVector<AnnotationItem> bulk;
    bulk.reserve(1200);
    for (int index = 0; index < 1200; ++index) {
        AnnotationItem item;
        item.id = QString::number(index);
        item.frame = index % 100;
        item.points.append({1., 2.});
        item.addComment("review", "artist", ReviewStatus::Resolved);
        bulk.append(item);
    }
    const auto batch = AnnotationCodec::encode(bulk);
    int updates = 0;
    QObject batchReceiver;
    const auto onBatch = connect(_annoMgr.get(), &AnnotationManager::dataChanged, &batchReceiver, [&]{ ++updates; });
    timing.restart();
    _annoMgr->deserializeFrom(QJsonObject{{"annotations", batch}});
    const double batchMs = timing.nsecsElapsed() / 1000000.;
    disconnect(onBatch);
    add("Bulk restore applies 1200 notes in one notification", updates == 1 && !ann->undo() &&
        AnnotationCodec::encode(ann->annotations()) == batch,
        {{"items", bulk.size()}, {"updates", updates}, {"applyMs", batchMs}});
    session.newSession();
    const auto recoveryRoot = file("shared-recovery");
    auto makeOwner = [&] {
        return std::make_unique<SessionManager>(this, _annoMgr, _p->ocioManager, nullptr, recoveryRoot);
    };
    auto first = makeOwner();
    const bool clean = !first->hasRecoverySession();
    first->saveRecovery();
    const auto firstPath = first->recoveryPath();
    auto secondOwner = makeOwner();
    const bool notStolen = !secondOwner->hasRecoverySession();
    secondOwner->saveRecovery();
    const auto secondPath = secondOwner->recoveryPath();
    add("Concurrent windows have distinct locked recovery files", clean && notStolen &&
        firstPath != secondPath && QFileInfo::exists(firstPath) && QFileInfo::exists(secondPath));
    add("Manual save cannot overwrite another window recovery", !secondOwner->save(firstPath) &&
        !secondOwner->hasSession() && QFileInfo::exists(firstPath));
    secondOwner->clearRecovery();
    add("Discard in one window leaves the other recovery intact", !QFileInfo::exists(secondPath) &&
        QFileInfo::exists(firstPath));
    first.reset();
    auto restarted = makeOwner();
    auto concurrent = makeOwner();
    const bool claimed = restarted->hasRecoverySession() && restarted->recoveryPath() == firstPath;
    add("Only one restart can claim an abandoned recovery", claimed && !concurrent->hasRecoverySession() &&
        restarted->loadRecovery() && !restarted->isRestoring() && restarted->hasUnsavedChanges());
    restarted->clearRecovery();
    add("Explicit discard removes claimed orphan only", !QFileInfo::exists(firstPath));
    const auto legacy = QDir(recoveryRoot).filePath("_autosave.cgsession");
    const auto oldSnapshot = snapshot({}, 0, -1, -1);
    auto legacyOwner = makeOwner();
    const bool adopted = write(oldSnapshot, legacy) && legacyOwner->hasRecoverySession() &&
        legacyOwner->recoveryPath() == legacy && legacyOwner->loadRecovery();
    add("Legacy single recovery remains discoverable", adopted && legacyOwner->hasUnsavedChanges());
    legacyOwner->clearRecovery();
    legacyOwner.reset();
    const auto invalidRecovery = QJsonObject{{"version", 1}, {"media", 44}};
    auto brokenOwner = makeOwner();
    const bool claimBroken = write(invalidRecovery, legacy) && brokenOwner->hasRecoverySession() &&
        !brokenOwner->loadRecovery();
    brokenOwner->clearRecovery();
    brokenOwner->markDirty();
    brokenOwner->enableAutoSave(40);
    const bool freshSlot = waitFor([&] { return brokenOwner->recoveryPath() != legacy &&
        QFileInfo::exists(brokenOwner->recoveryPath()); });
    brokenOwner->disableAutoSave();
    add("Damaged orphan survives while new edits get a fresh recovery", claimBroken && freshSlot &&
        readJson(legacy) == invalidRecovery && readJson(brokenOwner->recoveryPath())["version"].toInt() == 1);
    brokenOwner->clearRecovery();
    session.newSession();
    // Route plugin events to the same isolated session as the window. A
    // manually constructed service alone would miss duplicate dirty signals.
    const auto originalService = ServiceLocator::getSharedService<ISessionService>();
    ServiceLocator::registerService<ISessionService>(&session);
    const auto resetService = qScopeGuard([originalService] {
        ServiceLocator::registerService<ISessionService>(originalService);
    });
    const auto followup = file("followup.cgsession");
    const bool readyForEdits = go(mediaPath);
    playback->seekToFrame(37);
    const bool frameReady = playback->currentFrame() == 37;
    const auto firstNote = ann->createNote("layer one");
    const auto middleNote = ann->createNote("layer two");
    const auto lastNote = ann->createNote("layer three");
    const auto layers = AnnotationCodec::encode(ann->annotations());
    add("Notes use the paused frame on both review paths", readyForEdits && frameReady &&
        layers.size() == 3 && layers.last().toObject()["frame"].toInt(-1) == 37,
        {{"frame", layers.last().toObject()["frame"]}, {"player", playback->currentFrame()}});
    const bool savedLayers = session.save(followup);
    int editSignals = 0;
    QObject selectionReceiver;
    const auto countEdits = connect(_annoMgr.get(), &AnnotationManager::dataChanged, &selectionReceiver,
        [&] { ++editSignals; });
    ann->selectAnnotation(middleNote);
    const bool selectionClean = !session.hasUnsavedChanges();
    ann->setTool(ann->currentTool() == 1 ? 2 : 1);
    ann->setToolColor(QColor(37, 104, 201));
    add("Inspecting a note and changing brushes never edits a project", savedLayers &&
        selectionClean && !session.hasUnsavedChanges() && editSignals == 0 &&
        ann->selectedAnnotationId() == middleNote && AnnotationCodec::encode(ann->annotations()) == layers,
        {{"signals", editSignals}, {"selectionClean", selectionClean}, {"dirty", session.hasUnsavedChanges()}});
    disconnect(countEdits);
    const bool removedMiddle = ann->removeSelectedAnnotation();
    add("Undo restores exact annotation drawing order", removedMiddle && ann->count() == 2 &&
        ann->selectedAnnotationId().isEmpty() && ann->undo() && AnnotationCodec::encode(ann->annotations()) == layers);
    const bool redone = ann->redo();
    const bool orderedRedo = redone && ann->count() == 2 && ann->annotations().first().id == firstNote &&
        ann->annotations().last().id == lastNote;
    add("Redo and repeated undo keep layer identity", orderedRedo && ann->undo() &&
        AnnotationCodec::encode(ann->annotations()) == layers);
    const auto tempId = ann->createNote("undo-active");
    ann->selectAnnotation(tempId);
    add("Undo never leaves a deleted note selected", ann->undo() && ann->selectedAnnotationId().isEmpty() &&
        ann->count() == 3, {{"idBeforeUndo", tempId}});
    const auto stacked = AnnotationCodec::encode(ann->annotations());
    const int sharedFrame = stacked.first().toObject()["frame"].toInt();
    const bool removedFrame = _annoMgr->removeAtFrame(sharedFrame);
    add("Clear frame is one undoable edit", removedFrame && ann->count() == 0 && ann->undo() &&
        AnnotationCodec::encode(ann->annotations()) == stacked && ann->redo() && ann->count() == 0 &&
        ann->undo() && AnnotationCodec::encode(ann->annotations()) == stacked);
    ann->replaceAnnotations(bulk.mid(0, 3));
    ann->selectAnnotation(ann->annotations().at(1).id);
    const auto ordered = AnnotationCodec::encode(ann->annotations());
    const bool partial = _annoMgr->removeAtFrame(1);
    add("Clear one frame leaves other frames in order and clears stale selection", partial &&
        ann->count() == 2 && ann->selectedAnnotationId().isEmpty() && ann->undo() &&
        AnnotationCodec::encode(ann->annotations()) == ordered);
    auto mixed = bulk.mid(0, 240);
    for (int i = 0; i < mixed.size(); ++i) mixed[i].frame = i % 3;
    ann->replaceAnnotations(mixed);
    const auto mixedLayers = AnnotationCodec::encode(mixed);
    const bool mixedCleared = _annoMgr->removeAtFrame(1) && ann->count() == 160;
    const auto remainingLayers = AnnotationCodec::encode(ann->annotations());
    add("One undo restores 80 interleaved notes beyond the history depth", mixedCleared &&
        ann->undo() && AnnotationCodec::encode(ann->annotations()) == mixedLayers &&
        !ann->undo() && ann->redo() && AnnotationCodec::encode(ann->annotations()) == remainingLayers &&
        ann->undo() && AnnotationCodec::encode(ann->annotations()) == mixedLayers);
    const QString editedId = mixed[91].id;
    const bool edited = ann->updateAnnotationComment(editedId, "edited layer");
    const auto afterEdit = AnnotationCodec::encode(ann->annotations());
    add("Comment then removal replays both content and order", edited && afterEdit != mixedLayers &&
        ann->removeAnnotation(editedId) && ann->undo() && AnnotationCodec::encode(ann->annotations()) == afterEdit &&
        ann->undo() && AnnotationCodec::encode(ann->annotations()) == mixedLayers &&
        ann->redo() && AnnotationCodec::encode(ann->annotations()) == afterEdit &&
        ann->redo() && ann->count() == 239 && !_annoMgr->get(editedId));
    ann->replaceAnnotations(bulk.mid(0, 3));
    const bool beforeNoop = session.save(followup);
    list->setStatusColor(0, list->statusColorAt(0));
    add("Reapplying a shot status does not dirty the project", beforeNoop && !session.hasUnsavedChanges());
    auto* colors = _p->ocioManager.get();
    if (colors) {
        const float initialExposure = colors->exposure(), initialGamma = colors->gamma();
        const bool beforeColorEdit = session.save(followup);
        colors->setGamma(initialGamma);
        colors->setExposure(initialExposure);
        add("Reapplying color settings is not a project edit", beforeColorEdit && !session.hasUnsavedChanges());
        const float nextGamma = initialGamma == 1.5F ? 1.25F : 1.5F;
        session.requestSave(false, followup);
        colors->setGamma(nextGamma);
        session.finishPendingSave();
        const bool pendingColor = session.hasUnsavedChanges();
        session.saveRecovery();
        add("Gamma edited during save remains dirty and recoverable", pendingColor &&
            readJson(followup)["ocio"].toObject()["gamma"].toDouble() == initialGamma &&
            readJson(session.recoveryPath())["ocio"].toObject()["gamma"].toDouble() == nextGamma);
        colors->setGamma(initialGamma);
        const bool resetColors = session.save(followup);
        colors->setExposure(initialExposure < 5.F ? 6.F : 0.F);
        add("Exposure alone marks a session changed", resetColors && session.hasUnsavedChanges());
        colors->setExposure(initialExposure);
    }
    const auto intact = session.save(followup) ? readJson(followup) : QJsonObject{};
    const auto crossed = file("crossed-markers.cgsession");
    playback->setInPoint(50);
    playback->setOutPoint(14);
    const bool savedCrossed = session.save(crossed);
    playback->clearInOutPoints();
    const bool restoredCrossed = savedCrossed && finishLoad(crossed);
    add("Independently edited crossed markers reopen without activating a loop", restoredCrossed &&
        playback->inPoint() == 50 && playback->outPoint() == 14 &&
        !playback->hasInOutRange() && !session.hasUnsavedChanges(), state());
    playback->setInPoint(50);
    playback->setOutPoint(14);
    add("Repeated marker commands do not mark the project dirty", !session.hasUnsavedChanges());
    add("Unchanged project still loads after marker edits", finishLoad(followup));
    const auto testBadState = [&](const QString& section, const QString& key, const QJsonValue& value) {
        auto broken = intact;
        auto field = broken[section].toObject();
        if (section == "playlist") {
            auto rows = field["shots"].toArray();
            auto entry = rows.at(0).toObject();
            entry[key] = value;
            rows[0] = entry;
            field["shots"] = rows;
        } else field[key] = value;
        broken[section] = field;
        const auto gen = _p->mediaGenerationId;
        const auto beforeNotes = AnnotationCodec::encode(ann->annotations());
        const auto oldPath = session.sessionPath();
        const bool rejected = !intact.isEmpty() && write(broken) && !session.loadRecovery();
        if (session.isRestoring()) waitFor([&]{ return !session.isRestoring(); });
        add("Reject damaged " + section + "." + key + " before replacement", rejected &&
            gen == _p->mediaGenerationId && oldPath == session.sessionPath() &&
            AnnotationCodec::encode(ann->annotations()) == beforeNotes);
    };
    testBadState("ocio", "enabled", "false");
    testBadState("ocio", "gamma", "1.2");
    testBadState("ocio", "exposure", 10000.);
    testBadState("ocio", "input", 24);
    testBadState("playlist", "status_color", "broken-color");
    testBadState("playlist", "width", -1);
    testBadState("playlist", "metadata_ready", "yes");
    testBadState("playlist", "otio_track", 0.25);
    testBadState("playlist", "otio_sequence", "no");
    testBadState("playlist", "track_name", false);
    const auto brokenStill = file("broken-image.png");
    const bool prevMedia = finishLoad(followup);
    const auto originalNotes = AnnotationCodec::encode(ann->annotations());
    const auto startGeneration = _p->mediaGenerationId;
    const auto originalFrame = playback->currentFrame();
    add("Session ready exposes the saved playhead before the next timer tick", prevMedia &&
        originalFrame == intact["media"].toObject()["current_frame"].toInt(-1) && originalFrame == 37,
        {{"immediateFrame", originalFrame}});
    const bool badStillWritten = write(QJsonObject{{"invalid", "png"}}, brokenStill);
    openFile(brokenStill);
    const bool endedProbe = waitFor([&]{ return !_p->mediaProbeJob; });
    settle(200);
    add("Damaged image preserves live media, frame and ability to save", prevMedia && badStillWritten &&
        endedProbe && playback->isValid() && playback->currentPath() == mediaPath &&
        _p->mediaGenerationId == startGeneration && playback->currentFrame() == originalFrame &&
        AnnotationCodec::encode(ann->annotations()) == originalNotes && session.save(followup),
        {{"ready", playback->isValid()}, {"path", playback->currentPath()}, {"frame", playback->currentFrame()},
         {"beforeFrame", originalFrame}, {"sameGeneration", _p->mediaGenerationId == startGeneration},
         {"sameNotes", AnnotationCodec::encode(ann->annotations()) == originalNotes}, {"restored", prevMedia}});
    _selectCompareB(other);
    const auto rejectedProject = file("native-reject.cgsession");
    auto unreadable = snapshot(brokenStill, 0, -1, -1);
    const int beforeNativeFailure = failed;
    const auto beforeNativePlayer = playback->currentPath();
    const bool refused = write(unreadable, rejectedProject) && session.load(rejectedProject) &&
        waitFor([&]{ return !session.isRestoring(); }) && failed == beforeNativeFailure + 1;
    const auto preservedProject = file("preserved-comparison.cgsession");
    const bool keptPair = session.save(preservedProject);
    const auto pairData = readJson(preservedProject);
    add("Native restore failure keeps playing A and the saved comparison B", refused && keptPair &&
        playback->isValid() && playback->currentPath() == beforeNativePlayer &&
        playback->hasCompare() && controller->comparePath() == other &&
        pairData["media"].toObject()["current_path"].toString() == mediaPath &&
        pairData["compare"].toObject()["path"].toString() == other &&
        pairData["annotations"].toArray() == originalNotes && playback->currentFrame() == originalFrame);
    playback->play();
    const bool resumed = waitFor([&] { return playback->currentFrame() > originalFrame; });
    playback->pause();
    add("Playback advances after a failed project open", resumed && playback->isValid());
    const auto malformedMovie = qEnvironmentVariable("CGPLAY_SMOKE_REJECT_VIDEO");
    if (!malformedMovie.isEmpty()) {
        QObject rejected;
        int rejections = 0;
        connect(this, &MainWindow::mediaOpenFailed, &rejected, [&](const QString& item, const QString& message) {
            if (item == malformedMovie && !message.isEmpty()) ++rejections;
        });
        const auto before = _p->mediaGenerationId;
        const auto priorFrame = playback->currentFrame();
        openFile(malformedMovie);
        // Finish asynchronous work before constructing either the assertion
        // or its evidence. Function argument evaluation order is unspecified.
        const bool probeFinished = waitFor([&]{ return !_p->mediaProbeJob; });
        add("Invalid video emits failure and preserves the existing A/B pair", QFileInfo(malformedMovie).isFile() &&
            probeFinished && rejections == 1 && _p->mediaGenerationId == before &&
            playback->currentPath() == mediaPath && playback->currentFrame() == priorFrame &&
            controller->comparePath() == other && AnnotationCodec::encode(ann->annotations()) == originalNotes &&
            !_p->autoPlayPending && _p->pendingComparePath.isEmpty(), {{"rejections", rejections}});
    }
    const auto conversion = qEnvironmentVariable("CGPLAY_SMOKE_TRANSCODE_VIDEO");
    if (!conversion.isEmpty()) {
        const QString input = file("cancel-conversion.mov");
        const bool prepared = QFile::copy(conversion, input);
        QObject duringOpen;
        bool sawPending = false;
        QString editId;
        connect(this, &MainWindow::mediaPlayerOpening, &duringOpen, [&](const QString& path) {
            if (path != input) return;
            QTimer::singleShot(0, &duringOpen, [&] {
                sawPending = session.isRestoring() && _p->autoPlayPending;
                _selectCompareB(b);
                editId = ann->createNote("cancel conversion without losing a note");
            });
        });
        const bool underway = prepared && write(snapshot(input, 0, -1, -1)) && session.loadRecovery();
        const bool stopped = waitFor([&]{ return !session.isRestoring(); });
        settle(250);
        const bool queueClear = !_p->autoPlayPending && _p->pendingComparePath.isEmpty();
        _selectCompareB(b);
        add("Editing during compatibility conversion releases queued comparison requests", underway && stopped &&
            sawPending && queueClear && !editId.isEmpty() && _annoMgr->get(editId) &&
            playback->currentPath() == mediaPath && controller->comparePath() == b &&
            _p->pendingComparePath.isEmpty() && session.hasUnsavedChanges() && session.save(preservedProject),
            {{"pendingObserved", sawPending}, {"queueCleared", queueClear}, {"b", controller->comparePath()},
             {"playPending", _p->autoPlayPending}, {"queuedB", _p->pendingComparePath}});
        disconnect(this, nullptr, &duringOpen, nullptr);
        bool markerDuringConversion = false;
        connect(this, &MainWindow::mediaPlayerOpening, &duringOpen, [&](const QString& path) {
            if (path != input) return;
            QTimer::singleShot(0, &duringOpen, [&] {
                markerDuringConversion = session.isRestoring() && _p->autoPlayPending;
                playback->setOutPoint(91);
            });
        });
        const bool loadingAgain = write(snapshot(input, 0, -1, -1)) && session.loadRecovery();
        const bool markerReady = waitFor([&]{ return !session.isRestoring(); });
        settle(180);
        add("A marker edit cancels a pending compatibility conversion", loadingAgain && markerReady &&
            markerDuringConversion && playback->currentPath() == mediaPath && playback->outPoint() == 91 &&
            controller->comparePath() == b && !_p->autoPlayPending && session.hasUnsavedChanges());
        disconnect(this, nullptr, &duringOpen, nullptr);

        // Two rows may refer to one file. Removing the requested row while
        // the converter is running must not open its surviving sibling.
        ShotItem duplicate;
        duplicate.path = input;
        duplicate.name = QStringLiteral("conversion sibling");
        list->addShot(duplicate);
        duplicate.name = QStringLiteral("conversion target");
        list->addShot(duplicate);
        const QPersistentModelIndex target(list->index(list->rowCount() - 1));
        const QPersistentModelIndex sibling(list->index(list->rowCount() - 2));
        const auto beforeRemoval = _p->mediaGenerationId;
        bool removedDuringOpen = false;
        connect(this, &MainWindow::mediaPlayerOpening, &duringOpen, [&](const QString& path) {
            if (path != input) return;
            QTimer::singleShot(0, &duringOpen, [&] {
                removedDuringOpen = controller->pendingConversion() && target.isValid();
                _selectCompareB(other);
                list->removeShotAt(target.row());
            });
        });
        _openFile(input, nullptr, target);
        const bool removedReady = waitFor([&] {
            return !target.isValid() && !_p->mediaProbeJob && !controller->pendingConversion();
        });
        settle(120);
        add("Removing a converting playlist row keeps the active review even with duplicate paths",
            removedReady && removedDuringOpen && sibling.isValid() &&
            _p->mediaGenerationId == beforeRemoval && playback->currentPath() == mediaPath &&
            controller->comparePath() == b && playback->outPoint() == 91 && _annoMgr->get(editId) &&
            !_p->autoPlayPending && _p->pendingComparePath.isEmpty(),
            {{"removalDuringConversion", removedDuringOpen}, {"survivingSibling", sibling.isValid()},
             {"active", playback->currentPath()}, {"compare", controller->comparePath()}});
        disconnect(this, nullptr, &duringOpen, nullptr);
        bool resetDuringOpen = false;
        connect(this, &MainWindow::mediaPlayerOpening, &duringOpen, [&](const QString& path) {
            if (path != input) return;
            QTimer::singleShot(0, &duringOpen, [&] {
                resetDuringOpen = controller->pendingConversion() && sibling.isValid();
                list->fromJson(list->toJson());
            });
        });
        _openFile(input, nullptr, sibling);
        const bool resetReady = waitFor([&] {
            return !sibling.isValid() && !_p->mediaProbeJob && !controller->pendingConversion();
        });
        add("Replacing the list cancels the original converting row even when the path remains",
            resetReady && resetDuringOpen && _p->mediaGenerationId == beforeRemoval &&
            playback->currentPath() == mediaPath && controller->comparePath() == b &&
            !_p->autoPlayPending && _p->pendingComparePath.isEmpty() && _annoMgr->get(editId));
        disconnect(this, nullptr, &duringOpen, nullptr);
        list->addShot(duplicate);
        const QPersistentModelIndex toMove(list->index(list->rowCount() - 1));
        bool movedDuringOpen = false;
        connect(this, &MainWindow::mediaPlayerOpening, &duringOpen, [&](const QString& path) {
            if (path != input) return;
            QTimer::singleShot(0, &duringOpen, [&] {
                const int row = toMove.row();
                list->moveUp(row);
                list->removeShotAt(row);
                movedDuringOpen = controller->pendingConversion() && toMove.isValid() && toMove.row() == row - 1;
            });
        });
        _openFile(input, nullptr, toMove);
        const bool moveReady = waitFor([&] {
            return !_p->mediaProbeJob && !controller->pendingConversion() && movedDuringOpen;
        });
        playback->pause();
        add("Moving a converting row and removing its sibling still opens the requested row",
            moveReady && toMove.isValid() && list->currentIndex() == toMove.row() &&
            playback->currentPath() == input && playback->isValid() && !_p->autoPlayPending &&
            _p->mediaGenerationId == beforeRemoval + 1);
    }
    // A user event already queued when the native player becomes ready must
    // see the matching project, never the previous source's review.
    {
        QObject immediatelyAfterOpen;
        QString queuedEdit;
        bool pendingAtEdit = false;
        connect(this, &MainWindow::mediaPlayerOpening, &immediatelyAfterOpen, [&](const QString& path) {
            if (path != other) return;
            QTimer::singleShot(0, &immediatelyAfterOpen, [&] {
                pendingAtEdit = session.isRestoring();
                queuedEdit = ann->createNote("first input after the replacement");
            });
        });
        auto next = snapshot(other, 12, -1, -1);
        next["annotations"] = QJsonArray{layers.first()};
        const int beforeLoad = loaded;
        const bool acceptedNext = write(next) && session.loadRecovery();
        const bool editReady = waitFor([&] { return !session.isRestoring() && !queuedEdit.isEmpty(); });
        const bool canSave = session.save(file("first-input.cgsession"));
        add("First queued edit after native open belongs to the newly restored source", acceptedNext &&
            editReady && !pendingAtEdit && loaded == beforeLoad + 1 && playback->currentPath() == other &&
            canSave && ann->count() == 2 && ann->annotations().first().id == firstNote &&
            ann->annotations().last().id == queuedEdit && ann->annotations().last().frame == 12,
            {{"pendingAtEdit", pendingAtEdit}, {"saveSucceeded", canSave}, {"notes", ann->count()},
             {"loaded", loaded - beforeLoad}, {"path", playback->currentPath()}});
    }
    session.newSession();
    return results;
}
} // namespace cgplay
