#pragma once
// CGPlay SessionManager.h
// v1.4 — .cgsession 工程文件：保存/恢复全部审片状态

#include "session/api/ISessionService.h"

#include <QObject>
#include <QString>
#include <QJsonObject>
#include <QTimer>
#include <memory>
#include <optional>
#include <functional>
#include <QFuture>
#include <QFutureWatcher>
#include <QLockFile>
#include <QQueue>

namespace cgplay {

class PlaylistModel;
class AnnotationManager;
class OcioManager;
class PlaybackController;
class CompareToolbar;
class MainWindow;

// ─── SessionManager ──────────────────────────────────────────────────────────
class SessionManager : public QObject, public ISessionService
{
    Q_OBJECT
public:
    explicit SessionManager(MainWindow* mainWindow,
                            std::shared_ptr<AnnotationManager> annoMgr,
                            std::shared_ptr<OcioManager>       ocioMgr,
                            QObject* parent = nullptr, const QString& recoveryDirectory = {});
    ~SessionManager() override;

    // ── 会话路径 ──────────────────────────────────────────────────────────
    QString sessionPath() const override { return _sessionPath; }
    bool    hasUnsavedChanges() const override { return _dirty; }
    bool    hasSession() const override { return !_sessionPath.isEmpty(); }

    // ── 保存/加载 ─────────────────────────────────────────────────────────
    bool save(const QString& path = {}) override;
    bool load(const QString& path) override;
    bool saveAs() override;
    void requestSave(bool choosePath = false, const QString& path = {});
    void finishPendingSave();
    bool isSaving() const { return _saveWatcher != nullptr; }
    void activateReview(const QString& path);
    double restoreFps(const QString& path) const;
    void playlistEdited();
    bool acceptsMediaRange(int frames);
    bool isRestoring() const { return _pendingRestore.has_value(); }
    void setRestoreCancellation(std::function<void()> cancel);

    // ── 自动保存 ──────────────────────────────────────────────────────────
    void enableAutoSave(int intervalMs = 300000) override;  // 默认 5 分钟
    void disableAutoSave() override;
    bool isAutoSaveEnabled() const override { return _autoSaveTimer != nullptr; }

    // ── 崩溃恢复 ──────────────────────────────────────────────────────────
    QString recoveryPath() const override;         // 崩溃恢复文件路径
    void saveRecovery() override;                  // 保存恢复快照
    bool hasRecoverySession() const override;
    bool loadRecovery() override;
    void clearRecovery() override;

    // ── 新建会话 ──────────────────────────────────────────────────────────
    void newSession() override;

public Q_SLOTS:
    void markDirty() override;                      // 标记为已修改

Q_SIGNALS:
    void sessionSaved(const QString& path);
    void sessionLoaded(const QString& path);
    void sessionLoadFailed(const QString& path, const QString& error);
    void dirtyChanged(bool dirty);

private:
    QString     _chooseSavePath() const;
    void        _startNextSave();
    void        _finishOneSave();
    bool        _completeSave(const QString& path, quint64 revision, const QString& error);
    bool        _canSnapshot() const;
    bool        _claimRecovery(const QString& path) const;
    void        _releaseFailedRecovery();
    QJsonObject _serialize(bool includePlaylist = true) const;
    std::function<QString()> _snapshotWriter(const QString& path, bool recovery) const;
    bool        _deserialize(const QJsonObject& root, QString* error = nullptr);
    bool        _beginRestore(const QJsonObject& root, const QString& path, bool recovery);
    void        _finishRestore(quint64 generation);
    void        _cancelRestore();
    void        _failRestore(const QString& error);
    void        _setDirty(bool dirty);

    struct PendingRestore {
        QJsonObject root;
        QString mediaPath;
        QString sessionPath;
        quint64 generation = 0;
        bool recovery = false;
        bool playerOpening = false;
        std::function<void()> commitColor;
        std::function<bool()> commitCompare;
        std::function<void()> cancelOpen;
    };
    std::optional<PendingRestore> _pendingRestore;
    quint64 _restoreGeneration = 0;
    QFuture<void> _recoveryWrite;
    struct SaveRequest {
        QString path;
        quint64 revision;
        std::function<QString()> write;
    };
    QFutureWatcher<QString>* _saveWatcher = nullptr;
    QQueue<SaveRequest> _saveQueue;
    quint64 _revision = 0;
    QString _recoveryDirectory;
    mutable QString _ownedRecovery;
    mutable std::unique_ptr<QLockFile> _recoveryLock;
    QString _reviewKey;
    QJsonObject _otherReviews;
    bool _switchingReview = false;
    bool _committing = false;
    bool _openingRestoreMedia = false;
    bool _preserveRecovery = false;

    MainWindow*                      _mainWindow;
    std::shared_ptr<AnnotationManager> _annoMgr;
    std::shared_ptr<OcioManager>       _ocioMgr;

    QString  _sessionPath;
    bool     _dirty = false;
    QTimer*  _autoSaveTimer = nullptr;
};

} // namespace cgplay
