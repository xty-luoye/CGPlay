#include "media/MediaProbe.h"
// CGPlay SessionManager.cpp
// v1.4 — .cgsession 工程文件序列化/反序列化

#include "SessionManager.h"

#include "common/core/ServiceLocator.h"
#include "common/events/api/EventTypes.h"
#include "common/events/api/IEventBus.h"
#include "app/Application.h"
#include "annotation/AnnotationManager.h"
#include "annotation/AnnotationStorage.h"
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
#include <QSaveFile>
#include <QFileInfo>
#include <QDir>
#include <QDateTime>
#include <QMessageBox>
#include <QFileDialog>
#include <QSettings>
#include <QStandardPaths>
#include <QApplication>
#include <QTimer>
#include <QtConcurrentRun>
#include <QScopedValueRollback>
#include "common/MediaOutputGuard.h"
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
                               QObject* parent)
    : QObject(parent)
    , _mainWindow(mainWindow)
    , _annoMgr(std::move(annoMgr))
    , _ocioMgr(std::move(ocioMgr))
{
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
        connect(playback->signalProxy(), &PlaybackServiceSignals::fileOpened, this,
            [this](const QString& path) {
                if (!_pendingRestore || !_pendingRestore->playerOpening || _pendingRestore->mediaPath != path) return;
                const quint64 generation = _pendingRestore->generation;
                // Finish after the media-open stack has applied source defaults,
                // installed the viewer, and decided whether to auto-play.
                QTimer::singleShot(0, this, [this, generation] { _finishRestore(generation); });
            });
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
    disableAutoSave();
}

// ─── 保存 ──────────────────────────────────────────────────────────────────
bool SessionManager::save(const QString& path)
{
    if (_pendingRestore) return false;
    QString filePath = path.isEmpty() ? _sessionPath : path;
    if (filePath.isEmpty()) return saveAs();
    MediaOutputGuard guard(filePath);
    auto* pb = _mainWindow->playbackController();
    bool conflict = pb && guard.matches(pb->currentPath());
    if (auto* panel = _mainWindow->playlistPanel()) {
        auto* list = panel->model();
        for (int i = 0; !conflict && i < list->rowCount(); ++i) {
            const auto& item = list->shotAt(i);
            conflict = guard.conflicts(item.path, item.otioClip, item.otioSequence ||
                (item.lastFrame > item.firstFrame && MediaProbe::isStillImagePath(item.path)));
        }
    }
    if (conflict) {
        _mainWindow->statusBar()->showMessage(tr("保存目标与源素材冲突，请选择其他位置。"), 10000);
        return false;
    }

    QJsonObject root = _serialize();

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(_mainWindow, tr("Save Failed"),
            tr("Could not write file:\n%1").arg(filePath));
        return false;
    }

    QJsonDocument doc(root);
    const QByteArray data = doc.toJson(QJsonDocument::Indented);
    if (file.write(data) != data.size() || !file.commit()) {
        QMessageBox::warning(_mainWindow, tr("Save Failed"),
            tr("Could not save file:\n%1\n%2").arg(filePath, file.errorString()));
        return false;
    }

    _sessionPath = filePath;
    _setDirty(false);
    _preserveRecovery = false;
    clearRecovery();  // 手动保存后清除恢复文件

    Q_EMIT sessionSaved(filePath);
    return true;
}

bool SessionManager::saveAs()
{
    QString path = QFileDialog::getSaveFileName(
        _mainWindow,
        tr("Save Project"),
        _sessionPath.isEmpty()
            ? QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)
              + "/untitled" + kSessionExt
            : _sessionPath,
        tr("CGPlay Project (*%1)").arg(kSessionExt));

    if (path.isEmpty()) return false;
    if (!path.endsWith(kSessionExt)) path += kSessionExt;
    return save(path);
}

// ─── 加载 ──────────────────────────────────────────────────────────────────
bool SessionManager::load(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(_mainWindow, tr("Load Failed"),
            tr("Could not read file:\n%1").arg(path));
        return false;
    }

    QByteArray data = file.readAll();
    file.close();

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (err.error != QJsonParseError::NoError) {
        QMessageBox::warning(_mainWindow, tr("Load Failed"),
            tr("JSON parse error:\n%1").arg(err.errorString()));
        return false;
    }

    if (!_beginRestore(doc.object(), path, false)) {
        QMessageBox::warning(_mainWindow, tr("Load Failed"),
            tr("The project file version is incompatible or the format is invalid."));
        return false;
    }

    return true;
}

// ─── 自动保存 ──────────────────────────────────────────────────────────────
void SessionManager::enableAutoSave(int intervalMs)
{
    if (_autoSaveTimer) return;
    _autoSaveTimer = new QTimer(this);
    _autoSaveTimer->setInterval(intervalMs);
    connect(_autoSaveTimer, &QTimer::timeout, this, [this] {
        if (_pendingRestore || _preserveRecovery) return;
        if (_dirty && !_recoveryWrite.isRunning()) {
            const auto snapshot = _serialize();
            const auto path = recoveryPath();
            _recoveryWrite = QtConcurrent::run([snapshot, path] {
                QDir().mkpath(QFileInfo(path).absolutePath());
                QSaveFile file(path);
                const auto data = QJsonDocument(snapshot).toJson(QJsonDocument::Compact);
                if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
                    qWarning() << "[Session] Recovery write failed" << path;
            });
        }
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
QString SessionManager::recoveryPath() const
{
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
           + "/" + kRecoveryFile;
}

void SessionManager::saveRecovery()
{
    if (_pendingRestore || _preserveRecovery) return;
    _recoveryWrite.waitForFinished();
    QJsonObject root = _serialize();

    const QString path = recoveryPath();
    QDir().mkpath(QFileInfo(path).absolutePath());

    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Compact);
        if (file.write(data) != data.size() || !file.commit())
            qWarning() << "[SessionManager] Cannot commit recovery:" << path << file.errorString();
    }
}

bool SessionManager::hasRecoverySession() const
{
    return QFile::exists(recoveryPath());
}

bool SessionManager::loadRecovery()
{
    _recoveryWrite.waitForFinished();
    const QString path = recoveryPath();
    if (!QFile::exists(path)) return false;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;

    QJsonParseError error;
    QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    file.close();
    // A failed or interrupted recovery must survive both auto-save and the
    // window's unconditional clearRecovery() during shutdown.
    _preserveRecovery = true;
    if (error.error != QJsonParseError::NoError || !doc.isObject()) return false;
    return _beginRestore(doc.object(), {}, true);
}

void SessionManager::clearRecovery()
{
    if (_preserveRecovery || _pendingRestore) return;
    _recoveryWrite.waitForFinished();
    const QString path = recoveryPath();
    if (QFile::exists(path)) QFile::remove(path);
}

// ─── 新建会话 ──────────────────────────────────────────────────────────────
void SessionManager::newSession()
{
    _cancelRestore();
    _preserveRecovery = false;
    _mainWindow->_closeCurrentMedia();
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
    if (!_pendingRestore) _setDirty(true);
}

// ─── Private: 序列化 ───────────────────────────────────────────────────────
QJsonObject SessionManager::_serialize() const
{
    QJsonObject root;
    root["version"]         = kSessionVersion;
    root["cgplay_version"]  = "1.35";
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
        if (pl && pl->model()) {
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
    } else if (_annoMgr && _annoMgr->count() > 0) {
        // TODO(Phase13-remove): Transitional annotation session fallback until plugin session contribution is the only supported path.
        _annoMgr->serializeInto(root);
    }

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
        (root.contains("ocio") && !root["ocio"].isObject()) ||
        (root.contains("playback") && !root["playback"].isObject())) return false;
    const auto playback = root["playback"].toObject();
    const int in = playback["in_point"].toInt(-1), out = playback["out_point"].toInt(-1);
    const auto frame = root["media"].toObject().value("current_frame");
    if ((!frame.isUndefined() && frame.toInt(-1) < 0) ||
        (playback.contains("in_point") && playback["in_point"] != QJsonValue(in)) ||
        (playback.contains("out_point") && playback["out_point"] != QJsonValue(out)) ||
        in < -1 || out < -1 || (in >= 0 && out >= 0 && out < in)) return false;
    _cancelRestore();
    const QString mediaPath = root["media"].toObject()["current_path"].toString();
    _pendingRestore = PendingRestore{root, mediaPath, path, ++_restoreGeneration, recovery};
    if (recovery) _preserveRecovery = true;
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
        _mainWindow->openFile(mediaPath);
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

void SessionManager::_cancelRestore()
{
    ++_restoreGeneration;
    _pendingRestore.reset();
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
    if (compareBar && root.contains("compare")) {
        QJsonObject co = root["compare"].toObject();
        compareBar->setCompareMode(co["mode"].toInt(0));
        compareBar->setWipeCenter(
            static_cast<float>(co["wipe_center_x"].toDouble(0.5)),
            static_cast<float>(co["wipe_center_y"].toDouble(0.5)));
        compareBar->setWipeRotation(static_cast<float>(co["wipe_rotation"].toDouble(0.0)));
        compareBar->setOverlay(static_cast<float>(co["overlay"].toDouble(0.5)));
        compareBar->setAutoClearB(co["auto_clear_b"].toBool(true));
    }

    // ── Annotations ──────────────────────────────────────────────────────
    if (auto* contributor = resolveSessionContributor()) {
        contributor->deserializeFrom(root);
    } else if (_annoMgr && root.contains(QStringLiteral("annotations"))) {
        // TODO(Phase13-remove): Transitional annotation session fallback until plugin session contribution is the only supported path.
        _annoMgr->deserializeFrom(root);
    }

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
