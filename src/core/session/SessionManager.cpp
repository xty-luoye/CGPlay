// CGPlay SessionManager.cpp
// v1.4 — .cgsession 工程文件序列化/反序列化

#include "SessionManager.h"
#include "SessionFile.h"

#include "common/core/ServiceLocator.h"
#include "common/events/api/EventTypes.h"
#include "common/events/api/IEventBus.h"
#include "app/Application.h"
#include "annotation/AnnotationManager.h"
#include "session/api/ISessionContributor.h"
#include "playback/PlaybackController.h"
#include "playlist/PlaylistPanel.h"
#include "playlist/PlaylistModel.h"
#include "viewer/CompareToolbar.h"
#include "ocio/OcioManager.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDateTime>
#include <QMessageBox>
#include <QFileDialog>
#include <QStandardPaths>
#include <QApplication>
#include <QTimer>
#include <QtConcurrentRun>
#include <QScopedValueRollback>
#include <QUuid>
#include <utility>
#include <QStatusBar>
#include <QDebug>
#include <algorithm>

namespace cgplay {

namespace {

ISessionContributor* resolveSessionContributor()
{
    return ServiceLocator::getService<ISessionContributor>();
}

} // namespace

// ─── Constants ──────────────────────────────────────────────────────────────
static constexpr int    kSessionVersion = 1;
static const QString    kSessionExt     = ".cgsession";
static const QString    kRecoveryFile   = "_autosave.cgsession";

SessionManager::SessionManager(MainWindow* mainWindow,
                               std::shared_ptr<AnnotationManager> annoMgr,
                               std::shared_ptr<OcioManager>       ocioMgr,
                               QObject* parent, const QString& recoveryDirectory)
    : QObject(parent)
    , _recoveryDirectory(recoveryDirectory.isEmpty() && !qApp->property("cgplay.automationBackground").toBool()
          ? QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) : recoveryDirectory)
    , _mainWindow(mainWindow)
    , _annoMgr(std::move(annoMgr))
    , _ocioMgr(std::move(ocioMgr))
{
    if (_annoMgr) {
        connect(_annoMgr.get(), &AnnotationManager::dataChanged, this, [this] {
            // A note made while a different project is still being probed
            // must not be replaced by its queued completion.
            if (_pendingRestore && !_committing && !_switchingReview)
                _cancelRestore();
            markDirty();
        });
    }
    if (auto* bar = _mainWindow->compareToolbar()) {
        connect(bar, &CompareToolbar::compareModeChanged, this, [this](int mode) {
            if (mode || hasSession() || _mainWindow->playbackController()->hasCompare()) markDirty();
        });
        connect(bar, &CompareToolbar::wipeCenterChanged, this, &SessionManager::markDirty);
        connect(bar, &CompareToolbar::wipeRotationChanged, this, &SessionManager::markDirty);
        connect(bar, &CompareToolbar::overlayChanged, this, &SessionManager::markDirty);
        connect(bar, &CompareToolbar::autoClearBToggled, this, &SessionManager::markDirty);
    }
    connect(_mainWindow, &MainWindow::mediaOpenRequested, this, [this](const QString&) {
        if (!_openingRestoreMedia) _cancelRestore();
    });
    connect(_mainWindow, &MainWindow::mediaOpenFailed, this,
        [this](const QString& path, const QString& error) {
            if (_pendingRestore && _pendingRestore->mediaPath == path) _failRestore(error);
        });
    connect(_mainWindow, &MainWindow::mediaPlayerOpening, this, [this](const QString& path) {
        if (!_pendingRestore) return;
        if (_pendingRestore->mediaPath != path) {
            _cancelRestore();
            return;
        }
        _pendingRestore->playerOpening = true;
    });
    if (auto* playback = _mainWindow->playbackController()) {
#if CGPLAY_HAS_TLRENDER
        // The window installs the viewer and source defaults before this
        // notification. Commit before the next input event can edit the new
        // player while the review still belongs to the previous project.
        connect(playback->signalProxy(), &PlaybackServiceSignals::playerReady, this,
            [this, playback](const std::shared_ptr<tl::Player>& player) {
                if (!player || !_pendingRestore || !_pendingRestore->playerOpening ||
                    playback->player() != player || playback->currentPath() != _pendingRestore->mediaPath) return;
                _finishRestore(_pendingRestore->generation);
            });
#else
        connect(playback->signalProxy(), &PlaybackServiceSignals::fileOpened, this,
            [this](const QString& path) {
                if (!_pendingRestore || !_pendingRestore->playerOpening || _pendingRestore->mediaPath != path) return;
                const quint64 generation = _pendingRestore->generation;
                QTimer::singleShot(0, this, [this, generation] { _finishRestore(generation); });
            });
#endif
        connect(playback->signalProxy(), &PlaybackServiceSignals::fileOpenFailed, this,
            [this](const QString& path, const QString& error) {
                if (_pendingRestore && _pendingRestore->playerOpening && _pendingRestore->mediaPath == path) _failRestore(error);
            });
    }
    if (auto* eventBus = ServiceLocator::getService<IEventBus>()) {
        connect(this, &SessionManager::sessionLoaded, this, [eventBus](const QString& path) {
            eventBus->publish(SessionLoadedEvent{ path });
        });
    }
}

SessionManager::~SessionManager()
{
    // The parent window may already be tearing down. Do not run UI callbacks.
    if (_saveWatcher) {
        _saveWatcher->waitForFinished();
        _saveQueue.dequeue();
    }
    // Normally drained by the close barrier. On direct destruction finish
    // queued snapshots without calling into a half-destroyed window.
    for (const auto& request : std::as_const(_saveQueue)) {
        const auto error = request.write();
        if (!error.isEmpty()) qWarning() << "[Session] Final write failed:" << error;
    }
    disableAutoSave();
}

// ─── 保存 ──────────────────────────────────────────────────────────────────
bool SessionManager::_canSnapshot() const
{
    if (_pendingRestore || _switchingReview) return false;
    auto* pb = _mainWindow->playbackController();
    // During an async conversion the requested path already belongs to B
    // but the editor still holds A. Never serialize that mixed state.
    return !pb || ((pb->currentPath().isEmpty() || pb->isValid()) &&
        SessionFile::mediaKey(pb->currentPath()) == _reviewKey);
}

bool SessionManager::save(const QString& path)
{
    finishPendingSave();
    if (!_canSnapshot()) return false;
    const QString filePath = path.isEmpty() ? _sessionPath : path;
    if (filePath.isEmpty()) return saveAs();
    const auto revision = _revision;
    return _completeSave(filePath, revision, SessionFile::write(filePath, _serialize(), _recoveryDirectory));
}

QString SessionManager::_chooseSavePath() const
{
    QString path = QFileDialog::getSaveFileName(
        _mainWindow, tr("Save Project"),
        _sessionPath.isEmpty()
            ? QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation) + "/untitled" + kSessionExt
            : _sessionPath, tr("CGPlay Project (*%1)").arg(kSessionExt));
    if (!path.isEmpty() && !path.endsWith(kSessionExt, Qt::CaseInsensitive)) path += kSessionExt;
    return path;
}

bool SessionManager::saveAs()
{
    const QString path = _chooseSavePath();
    return !path.isEmpty() && save(path);
}

void SessionManager::requestSave(bool choosePath, const QString& path)
{
    if (!_canSnapshot()) {
        _mainWindow->statusBar()->showMessage(tr("请等待素材加载完成后再保存。"), 6000);
        return;
    }
    QString target = path.isEmpty() ? (_saveQueue.isEmpty() ? _sessionPath : _saveQueue.last().path) : path;
    if (choosePath || target.isEmpty()) target = _chooseSavePath();
    if (target.isEmpty() || !_canSnapshot()) return;

    // The head is already being written. Coalesce repeated saves to the
    // same destination behind it, but preserve distinct Save As requests.
    if (_saveQueue.size() > 1 && _saveQueue.last().path == target) _saveQueue.removeLast();
    _saveQueue.enqueue({target, _revision, _snapshotWriter(target, false)});
    _startNextSave();
}

void SessionManager::_startNextSave()
{
    if (_saveWatcher || _saveQueue.isEmpty()) return;
    auto* watcher = new QFutureWatcher<QString>(this);
    _saveWatcher = watcher;
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        if (_saveWatcher == watcher) _finishOneSave();
    });
    watcher->setFuture(QtConcurrent::run(_saveQueue.head().write));
}

void SessionManager::_finishOneSave()
{
    auto* watcher = _saveWatcher;
    const auto error = watcher->result();
    _saveWatcher = nullptr;
    watcher->deleteLater();
    const auto request = _saveQueue.dequeue();
    _startNextSave();
    _completeSave(request.path, request.revision, error);
}

void SessionManager::finishPendingSave()
{
    while (_saveWatcher) {
        _saveWatcher->waitForFinished();
        _finishOneSave();
    }
}

bool SessionManager::_completeSave(const QString& path, quint64 revision, const QString& error)
{
    if (!error.isEmpty()) {
        _mainWindow->statusBar()->showMessage(tr("保存会话失败。%1").arg(error), 10000);
        qWarning() << "[Session] Cannot save project:" << path << error;
        return false;
    }
    _sessionPath = path;
    if (_revision == revision) {
        _setDirty(false);
        _releaseFailedRecovery();
        _preserveRecovery = false;
        clearRecovery();
    }
    Q_EMIT sessionSaved(path);
    return true;
}

// ─── 加载 ──────────────────────────────────────────────────────────────────
bool SessionManager::load(const QString& path)
{
    finishPendingSave();
    const auto fail = [this, &path](const QString& message) {
        Q_EMIT sessionLoadFailed(path, message);
        if (qApp->property("cgplay.automationBackground").toBool())
            qWarning() << "[Session] Cannot open" << path << message;
        else
            QMessageBox::warning(_mainWindow, tr("Load Failed"), message);
        return false;
    };
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return fail(tr("Could not read file:\n%1").arg(path));
    const auto data = file.readAll();
    if (file.error() != QFileDevice::NoError) return fail(file.errorString());
    file.close();
    QJsonParseError err;
    const auto doc = QJsonDocument::fromJson(data, &err);
    if (err.error != QJsonParseError::NoError) return fail(tr("JSON parse error:\n%1").arg(err.errorString()));
    if (!doc.isObject() || !_beginRestore(doc.object(), path, false))
        return fail(tr("The project file version is incompatible or the format is invalid."));
    return true;
}

// ─── 自动保存 ──────────────────────────────────────────────────────────────
void SessionManager::enableAutoSave(int intervalMs)
{
    if (_autoSaveTimer) return;
    _autoSaveTimer = new QTimer(this);
    _autoSaveTimer->setInterval(intervalMs);
    connect(_autoSaveTimer, &QTimer::timeout, this, [this] {
        if (!_canSnapshot() || !_dirty || _recoveryWrite.isRunning()) return;
        _releaseFailedRecovery();
        if (_preserveRecovery) return;
        const auto path = recoveryPath();
        if (path.isEmpty()) return;
        _recoveryWrite = QtConcurrent::run([write = _snapshotWriter(path, true), path] {
            const auto error = write();
            if (!error.isEmpty()) qWarning() << "[Session] Recovery write failed" << path << error;
        });
    });
    _autoSaveTimer->start();
}

void SessionManager::disableAutoSave()
{
    if (_autoSaveTimer) {
        _autoSaveTimer->stop();
        delete _autoSaveTimer;
        _autoSaveTimer = nullptr;
    }
    // Once disabled, no previous snapshot may replace a newer recovery file.
    _recoveryWrite.waitForFinished();
}

// ─── 崩溃恢复 ──────────────────────────────────────────────────────────────
bool SessionManager::_claimRecovery(const QString& path) const
{
    auto lock = std::make_unique<QLockFile>(path + ".lock");
    // A review can last for hours. Reclaim only a dead owner, never a live
    // process whose lock happens to be older than a timeout.
    lock->setStaleLockTime(0);
    if (!lock->tryLock(0)) return false;
    _ownedRecovery = path;
    _recoveryLock = std::move(lock);
    return true;
}

QString SessionManager::recoveryPath() const
{
    if (_recoveryLock) return _ownedRecovery;
    if (_recoveryDirectory.isEmpty() || !QDir().mkpath(_recoveryDirectory)) return {};
    const auto name = "_autosave_" + QUuid::createUuid().toString(QUuid::WithoutBraces) + kSessionExt;
    const auto path = QDir(_recoveryDirectory).filePath(name);
    return _claimRecovery(path) ? path : QString();
}

void SessionManager::_releaseFailedRecovery()
{
    if (!_preserveRecovery || !_recoveryLock) return;
    // Keep an unreadable/interrupted snapshot intact. Subsequent edits get
    // a fresh slot instead of disabling crash protection for this window.
    _recoveryWrite.waitForFinished();
    _recoveryLock.reset();
    _ownedRecovery.clear();
    _preserveRecovery = false;
}

void SessionManager::saveRecovery()
{
    if (!_canSnapshot() || _preserveRecovery) return;
    _recoveryWrite.waitForFinished();
    const auto path = recoveryPath();
    if (path.isEmpty()) return;
    const auto error = SessionFile::write(path, _serialize());
    if (!error.isEmpty()) qWarning() << "[Session] Cannot commit recovery:" << path << error;
}

bool SessionManager::hasRecoverySession() const
{
    if (_recoveryLock) return QFile::exists(_ownedRecovery);
    // A subclass may provide an explicit isolated file. Never discover
    // user snapshots on behalf of that test/service.
    const auto own = recoveryPath();
    if (!_recoveryLock || own.isEmpty()) return !own.isEmpty() && QFile::exists(own);
    const QDir dir(_recoveryDirectory);
    const auto files = dir.entryInfoList({kRecoveryFile, "_autosave_*.cgsession"},
        QDir::Files | QDir::NoSymLinks, QDir::Time);
    for (const auto& file : files) {
        if (!SessionFile::isRecoveryName(file.fileName())) continue;
        if (file.absoluteFilePath() == own || !_claimRecovery(file.absoluteFilePath())) continue;
        if (QFileInfo::exists(_ownedRecovery)) return true;
        // Another owner discarded it between enumeration and lock acquisition.
        _recoveryLock.reset();
        _ownedRecovery.clear();
    }
    return false;
}

bool SessionManager::loadRecovery()
{
    finishPendingSave();
    _recoveryWrite.waitForFinished();
    const QString path = recoveryPath();
    if (path.isEmpty() || !QFile::exists(path)) return false;
    _preserveRecovery = true;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (file.error() != QFileDevice::NoError || error.error != QJsonParseError::NoError || !doc.isObject())
        return false;
    return _beginRestore(doc.object(), {}, true);
}

void SessionManager::clearRecovery()
{
    if (_preserveRecovery || _pendingRestore) return;
    _recoveryWrite.waitForFinished();
    const QString path = recoveryPath();
    if (!path.isEmpty() && QFile::exists(path) && !QFile::remove(path))
        qWarning() << "[Session] Cannot remove owned recovery:" << path;
}

// ─── 新建会话 ──────────────────────────────────────────────────────────────
void SessionManager::newSession()
{
    finishPendingSave();
    _cancelRestore();
    _releaseFailedRecovery();
    _preserveRecovery = false;
    _mainWindow->_closeCurrentMedia();
    _otherReviews = {};
    _reviewKey.clear();
    _sessionPath.clear();
    if (auto* panel = _mainWindow->playlistPanel()) panel->model()->clear();
    _setDirty(false);
    clearRecovery();  // 新建工程后清除旧恢复文件
}

// ─── 标记已修改 ────────────────────────────────────────────────────────────
void SessionManager::playlistEdited()
{
    if (_pendingRestore && !_committing) _cancelRestore();
    markDirty();
}

void SessionManager::markDirty()
{
    if (_switchingReview) return;
    if (_pendingRestore) {
        // Ignore notifications from the synchronous player swap and the
        // restore itself. While a probe or transcode is outstanding the old
        // project is still editable, including its range and color controls.
        if (_committing) return;
        const auto* controller = dynamic_cast<PlaybackController*>(_mainWindow->playbackController());
        if (_pendingRestore->playerOpening && !(controller && controller->pendingConversion())) return;
        _cancelRestore();
    }
    ++_revision;
    _setDirty(true);
}

void SessionManager::activateReview(const QString& path)
{
    const auto key = SessionFile::mediaKey(path);
    if (_reviewKey == key && !key.isEmpty()) return;
    if (!_reviewKey.isEmpty() || hasSession()) markDirty();
    QScopedValueRollback<bool> switching(_switchingReview, true);
    if (!_reviewKey.isEmpty() && _annoMgr) {
        // An empty array is intentional. Otherwise clearing a review would
        // resurrect its older sidecar on the next visit.
        _otherReviews.insert(_reviewKey, AnnotationCodec::encode(_annoMgr->all()));
    }
    _reviewKey = key;
    if (!_annoMgr) return;
    if (!key.isEmpty() && _otherReviews.contains(key)) {
        const auto rows = _otherReviews.take(key);
        _annoMgr->deserializeFrom(QJsonObject{{"annotations", rows}});
    } else {
        _annoMgr->clear();
        if (!key.isEmpty()) _mainWindow->_autoLoadReview();
    }
}

// ─── Private: 序列化 ───────────────────────────────────────────────────────
std::function<QString()> SessionManager::_snapshotWriter(const QString& path, bool recovery) const
{
    std::function<QJsonObject()> playlist;
    if (auto* panel = _mainWindow->playlistPanel(); panel && panel->model())
        playlist = panel->model()->jsonSnapshot();
    // Both manual and recovery writes use the same frozen data. No QObject
    // or mutable model can be accessed from this closure.
    return [path, directory = recovery ? QString() : _recoveryDirectory,
            snapshot = _serialize(false), playlist = std::move(playlist)] {
        auto root = snapshot;
        if (playlist) root["playlist"] = playlist();
        return SessionFile::write(path, root, directory);
    };
}

QJsonObject SessionManager::_serialize(bool includePlaylist) const
{
    QJsonObject root;
    root["version"]         = kSessionVersion;
    root["cgplay_version"]  = QCoreApplication::applicationVersion();
    root["timestamp"]       = QDateTime::currentDateTime().toString(Qt::ISODate);

    // ── Media ────────────────────────────────────────────────────────────
    QJsonObject media;
    {
        auto* pb = _mainWindow->playbackController();
        if (pb) {
            media["current_path"]  = pb->currentPath();
            media["current_frame"] = pb->currentFrame();
        }
    }
    root["media"] = media;

    // ── Playlist ─────────────────────────────────────────────────────────
    {
        auto* pl = _mainWindow->playlistPanel();
        if (includePlaylist && pl && pl->model()) {
            root["playlist"] = pl->model()->toJson();
        }
    }

    // ── Playback ─────────────────────────────────────────────────────────
    QJsonObject playback;
    {
        auto* pb = _mainWindow->playbackController();
        if (pb) {
            playback["in_point"]  = pb->hasInPoint()  ? pb->inPoint()  : -1;
            playback["out_point"] = pb->hasOutPoint() ? pb->outPoint() : -1;
        }
    }
    root["playback"] = playback;

    // ── Compare ──────────────────────────────────────────────────────────
    QJsonObject compare;
    auto* compareBar = _mainWindow->compareToolbar();
    if (compareBar) {
        compare["mode"]          = compareBar->compareMode();
        compare["wipe_center_x"] = compareBar->wipeCenterX();
        compare["wipe_center_y"] = compareBar->wipeCenterY();
        compare["wipe_rotation"] = compareBar->wipeRotation();
        compare["overlay"]       = compareBar->overlayAmount();
        compare["auto_clear_b"]  = compareBar->isAutoClearB();
    }
    if (auto* controller = dynamic_cast<PlaybackController*>(_mainWindow->playbackController());
        controller && controller->hasCompare()) {
        compare["path"] = controller->comparePath();
        compare["time_mode"] = controller->compareTimeMode();
        compare["sequence_fps"] = controller->compareSequenceFps();
    }
    root["compare"] = compare;

    // ── OCIO ─────────────────────────────────────────────────────────────
    QJsonObject ocio;
    if (_ocioMgr) {
        ocio["config_path"] = _ocioMgr->currentConfigPath();
        ocio["input"]       = _ocioMgr->currentInput();
        ocio["display"]     = _ocioMgr->currentDisplay();
        ocio["view"]        = _ocioMgr->currentView();
        ocio["exposure"]    = _ocioMgr->exposure();
        ocio["gamma"]       = _ocioMgr->gamma();
        ocio["enabled"]     = _ocioMgr->isEnabled();
    }
    root["ocio"] = ocio;

    // ── Annotations ──────────────────────────────────────────────────────
    if (auto* contributor = resolveSessionContributor()) {
        contributor->serializeInto(root);
    } else if (_annoMgr) {
        // TODO(Phase13-remove): Transitional annotation session fallback until plugin session contribution is the only supported path.
        _annoMgr->serializeInto(root);
    }

    if (!_otherReviews.isEmpty()) root["annotations_by_media"] = _otherReviews;

    // ── Layout ───────────────────────────────────────────────────────────
    QJsonObject layout;
    layout["geometry_b64"]     = QString::fromLatin1(_mainWindow->saveGeometry().toBase64());
    layout["window_state_b64"] = QString::fromLatin1(_mainWindow->saveState().toBase64());
    root["layout"] = layout;

    return root;
}

bool SessionManager::_beginRestore(const QJsonObject& root, const QString& path, bool recovery)
{
    if (root["version"].toInt(-1) != kSessionVersion || !root["media"].isObject() ||
        !root["media"].toObject()["current_path"].isString() ||
        (root.contains("playlist") && !PlaylistModel::validJson(root["playlist"].toObject())) ||
        !SessionFile::validReviews(root) ||
        (root.contains("compare") && !root["compare"].isObject()) ||
        (root.contains("ocio") && !root["ocio"].isObject()) ||
        (root.contains("playback") && !root["playback"].isObject())) return false;
    const auto playback = root["playback"].toObject();
    const int in = playback["in_point"].toInt(-1), out = playback["out_point"].toInt(-1);
    const auto frame = root["media"].toObject().value("current_frame");
    if ((!frame.isUndefined() && frame.toInt(-1) < 0) ||
        (playback.contains("in_point") && playback["in_point"] != QJsonValue(in)) ||
        (playback.contains("out_point") && playback["out_point"] != QJsonValue(out)) ||
        in < -1 || out < -1) return false;
    // Both markers can be edited independently. A crossed pair is displayed
    // as inactive by PlaybackController and is still a recoverable edit.
    const auto ocio = root["ocio"].toObject();
    for (const auto* key : {"config_path", "input", "display", "view"})
        if (ocio.contains(key) && !ocio[key].isString()) return false;
    if (ocio.contains("enabled") && !ocio["enabled"].isBool()) return false;
    const auto validFloat = [&](const QString& key, double low, double high) {
        if (!ocio.contains(key)) return true;
        const auto value = ocio[key];
        return value.isDouble() && value.toDouble() >= low && value.toDouble() <= high;
    };
    if (!validFloat("exposure", -10., 10.) || !validFloat("gamma", double(.01F), 4.)) return false;
    const QString mediaPath = root["media"].toObject()["current_path"].toString();
    const auto compare = root["compare"].toObject();
    const QString sourceB = compare["path"].toString();
    const auto numberInRange = [&](const QString& name, double minimum, double maximum) {
        if (!compare.contains(name)) return true;
        const auto value = compare[name];
        return value.isDouble() && value.toDouble() >= minimum && value.toDouble() <= maximum;
    };
    if ((compare.contains("path") && (!compare["path"].isString() ||
            (!sourceB.isEmpty() && (sourceB.trimmed().isEmpty() || mediaPath.isEmpty())))) ||
        (compare.contains("mode") && (compare["mode"].toInt(-1) < 0 || compare["mode"].toInt() > 7)) ||
        (compare.contains("time_mode") && (compare["time_mode"].toInt(-1) < 0 || compare["time_mode"].toInt() > 1)) ||
        (compare.contains("auto_clear_b") && !compare["auto_clear_b"].isBool()) ||
        !numberInRange("wipe_center_x", 0., 1.) || !numberInRange("wipe_center_y", 0., 1.) ||
        !numberInRange("wipe_rotation", -180., 180.) || !numberInRange("overlay", 0., 1.) ||
        !numberInRange("sequence_fps", 0., 1000000.)) return false;
    _cancelRestore();
    _pendingRestore = PendingRestore{root, mediaPath, path, ++_restoreGeneration, recovery};
    if (recovery) _preserveRecovery = true;
    if (!sourceB.isEmpty()) {
        if (auto* controller = dynamic_cast<PlaybackController*>(_mainWindow->playbackController()))
            _pendingRestore->commitCompare = controller->prepareCompare(sourceB,
                compare["time_mode"].toInt(), compare["sequence_fps"].toDouble());
        if (!_pendingRestore->commitCompare) {
            _failRestore(tr("无法打开对比素材 B，请检查文件位置。%1").arg(sourceB));
            return true;
        }
    }
    if (_ocioMgr && root.contains("ocio")) {
        const auto oo = root["ocio"].toObject();
        OcioManager::PreviewTransformSettings settings;
        settings.configPath = oo["config_path"].toString();
        settings.input = oo["input"].toString();
        settings.display = oo["display"].toString();
        settings.view = oo["view"].toString();
        settings.enabled = oo["enabled"].toBool(true);
        QString error;
        _pendingRestore->commitColor = _ocioMgr->prepareConfiguration(settings, &error);
        if (!_pendingRestore->commitColor) {
            _failRestore(tr("Cannot restore OCIO settings: %1").arg(error));
            return true; // Valid request, failure signalled without disturbing live media.
        }
    }
    if (mediaPath.isEmpty()) {
        _finishRestore(_pendingRestore->generation);
    } else {
        _openingRestoreMedia = true;
        _mainWindow->_openFile(mediaPath, nullptr);
        _openingRestoreMedia = false;
    }
    return true; // Accepted; sessionLoaded is emitted only after media readiness.
}

bool SessionManager::acceptsMediaRange(int frames)
{
    if (!_pendingRestore || frames <= 0) return true;
    const auto range = _pendingRestore->root["playback"].toObject();
    if (range["in_point"].toInt(-1) >= frames || range["out_point"].toInt(-1) >= frames ||
        _pendingRestore->root["media"].toObject()["current_frame"].toInt() >= frames) {
        _failRestore(tr("保存的播放范围超出了素材长度。"));
        return false;
    }
    return true;
}

double SessionManager::restoreFps(const QString& path) const
{
    if (!_pendingRestore) return 0.0;
    const auto playlist = _pendingRestore->root["playlist"].toObject();
    const auto rows = playlist["shots"].toArray();
    const auto selected = rows.at(playlist["current_index"].toInt(-1)).toObject();
    if (selected["path"].toString() == path && selected["fps"].toDouble() > 0)
        return selected["fps"].toDouble();
    for (const auto& v : rows) {
        const auto row = v.toObject();
        if (row["path"].toString() == path && row["fps"].toDouble() > 0) return row["fps"].toDouble();
    }
    return 0.0;
}

void SessionManager::setRestoreCancellation(std::function<void()> cancel)
{
    if (_pendingRestore) _pendingRestore->cancelOpen = std::move(cancel);
}

void SessionManager::_cancelRestore()
{
    ++_restoreGeneration;
    if (!_pendingRestore) return;
    auto cancel = std::move(_pendingRestore->cancelOpen);
    _pendingRestore.reset();
    if (cancel) cancel();
}

void SessionManager::_failRestore(const QString& error)
{
    if (!_pendingRestore) return;
    const QString path = _pendingRestore->sessionPath;
    _cancelRestore();
    qWarning() << "[Session] Restore failed; recovery snapshot retained:" << error;
    if (_mainWindow->statusBar()) {
        _mainWindow->statusBar()->showMessage(tr("Session restore failed: %1").arg(error), 10000);
    }
    Q_EMIT sessionLoadFailed(path, error);
}

void SessionManager::_finishRestore(quint64 generation)
{
    if (!_pendingRestore || _pendingRestore->generation != generation) return;
    auto* playback = _mainWindow->playbackController();
    if (!_pendingRestore->mediaPath.isEmpty() && (!playback || !playback->isValid() ||
        playback->currentPath() != _pendingRestore->mediaPath)) {
        _failRestore(tr("The requested media is not ready."));
        return;
    }
    QScopedValueRollback<bool> committing(_committing, true);
    const PendingRestore restored = *_pendingRestore;
    if (restored.mediaPath.isEmpty()) {
        QScopedValueRollback<bool> opening(_openingRestoreMedia, true);
        _mainWindow->_closeCurrentMedia();
    }
    QString restoreError;
    if (!_deserialize(restored.root, &restoreError)) {
        _failRestore(restoreError.isEmpty() ? tr("Invalid session data.") : restoreError);
        return;
    }
    if (!_pendingRestore || _pendingRestore->generation != generation) return;
    _pendingRestore.reset();
    if (!restored.recovery) {
        _releaseFailedRecovery();
        _preserveRecovery = false;
        clearRecovery();
    }
    _sessionPath = restored.sessionPath;
    _setDirty(restored.recovery);
    _preserveRecovery = false;
    // Retain the last good snapshot until explicit save or discard.
    Q_EMIT sessionLoaded(restored.sessionPath);
}

// ─── Private: apply state only after the requested media is ready ─────────
bool SessionManager::_deserialize(const QJsonObject& root, QString* error)
{
    if (root["version"].toInt(-1) < 1) return false;
    const int currentFrame = root["media"].toObject()["current_frame"].toInt(0);

    if (_pendingRestore && _pendingRestore->commitCompare && !_pendingRestore->commitCompare()) {
        if (error) *error = tr("无法恢复对比素材 B。");
        return false;
    }

    // Validate color state before applying other session state. An unknown
    // config or saved selection must leave the last valid transform intact.
    if (_ocioMgr && root.contains("ocio")) {
        const QJsonObject oo = root["ocio"].toObject();
        if (!_pendingRestore || !_pendingRestore->commitColor) return false;
        _pendingRestore->commitColor();
        _ocioMgr->setExposure(static_cast<float>(oo["exposure"].toDouble(0.0)));
        _ocioMgr->setGamma(static_cast<float>(oo["gamma"].toDouble(1.0)));
    }

    // ── Playback ─────────────────────────────────────────────────────────
    auto* pb = _mainWindow->playbackController();
    // Legacy partial snapshots leave the existing playlist untouched.
    if (auto* panel = _mainWindow->playlistPanel(); panel && root.contains("playlist"))
        panel->model()->fromJson(root["playlist"].toObject());
    if (pb && !root["media"].toObject()["current_path"].toString().isEmpty()) {
        pb->pause();
        pb->clearInOutPoints();
        QJsonObject pbo = root["playback"].toObject();
        int inPt  = pbo["in_point"].toInt(-1);
        int outPt = pbo["out_point"].toInt(-1);
        if (inPt >= 0)  pb->setInPoint(inPt);
        if (outPt >= 0) pb->setOutPoint(outPt);
        pb->seekToFrame(std::clamp(currentFrame, 0, std::max(0, pb->totalFrames() - 1)));
    }

    // ── Compare ──────────────────────────────────────────────────────────
    auto* compareBar = _mainWindow->compareToolbar();
    if (compareBar) {
        const auto co = root["compare"].toObject();
        const auto primary = root["media"].toObject()["current_path"].toString();
        const auto secondary = co["path"].toString();
        compareBar->setShotALabel(primary.isEmpty() ? QStringLiteral("--") : QFileInfo(primary).completeBaseName());
        compareBar->setShotBLabel(secondary.isEmpty() ? QStringLiteral("--") : QFileInfo(secondary).completeBaseName());
        compareBar->setWipeCenter(
            static_cast<float>(co["wipe_center_x"].toDouble(0.5)),
            static_cast<float>(co["wipe_center_y"].toDouble(0.5)));
        compareBar->setWipeRotation(static_cast<float>(co["wipe_rotation"].toDouble(0.0)));
        compareBar->setOverlay(static_cast<float>(co["overlay"].toDouble(0.5)));
        if (co.contains("auto_clear_b")) compareBar->setAutoClearB(co["auto_clear_b"].toBool());
        // Blocked slider updates do not publish options. Dispatch once, last.
        compareBar->setCompareMode(pb && pb->hasCompare() ? co["mode"].toInt(0) : 0);
    }

    // ── Annotations ──────────────────────────────────────────────────────
    _reviewKey = SessionFile::mediaKey(root["media"].toObject()["current_path"].toString());
    _otherReviews = {};
    const auto reviews = root["annotations_by_media"].toObject();
    for (auto it = reviews.begin(); it != reviews.end(); ++it)
        _otherReviews.insert(SessionFile::mediaKey(it.key()), it.value());
    // Legacy projects that omit annotations represent an empty review.
    const QJsonObject review{{"annotations", root["annotations"].toArray()}};
    if (auto* contributor = resolveSessionContributor()) contributor->deserializeFrom(review);
    else if (_annoMgr) _annoMgr->deserializeFrom(review);

    // ── Layout ───────────────────────────────────────────────────────────
    if (root.contains("layout")) {
        QJsonObject lo = root["layout"].toObject();
        QString geomB64 = lo["geometry_b64"].toString();
        QString stateB64 = lo["window_state_b64"].toString();
        if (!geomB64.isEmpty()) {
            _mainWindow->restoreGeometry(
                QByteArray::fromBase64(geomB64.toLatin1()));
        }
        if (!stateB64.isEmpty()) {
            _mainWindow->restoreState(
                QByteArray::fromBase64(stateB64.toLatin1()));
        }
    }

    return true;
}

// ─── Private: 标记已修改 ──────────────────────────────────────────────────
void SessionManager::_setDirty(bool dirty)
{
    if (_dirty != dirty) {
        _dirty = dirty;
        Q_EMIT dirtyChanged(_dirty);
    }
}

} // namespace cgplay
