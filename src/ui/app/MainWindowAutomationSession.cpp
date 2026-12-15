#include "ApplicationInternal.h"
#include "session/SessionManager.h"
#include <QCryptographicHash>
#include <QEventLoop>
#include <QSaveFile>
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

    // Cancel after fileOpened has already queued restore completion, before
    // that completion runs. This exercises the generation guard itself.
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
    return results;
}
} // namespace cgplay
