#pragma once

#include "common/core/ExplorerVideoNames_win.h"

#include <QAction>
#include <QFileInfo>
#include <QMenu>
#include <QProcess>
#include <QSettings>
#include <QSignalBlocker>
#include <QTimer>
#include <qt_windows.h>

namespace cgplay::quicklook {

class QuickLookFastStart final : public QObject {
public:
    QuickLookFastStart(const QString& player, QSettings& settings, QMenu& menu, QObject* owner)
        : QObject(owner), _player(player), _prefix(explorer_video::objectPrefix(player))
    {
        auto* action = menu.addAction(QStringLiteral("快速启动播放器"));
        action->setObjectName(QStringLiteral("QuickLookFastStart"));
        action->setCheckable(true);
        action->setToolTip(QStringLiteral("关闭播放窗口后保留一个预热进程，加快下次打开视频"));
        _check.setInterval(5000);
        connect(&_check, &QTimer::timeout, this, [this] { ensureWorker(); });
        connect(action, &QAction::toggled, this, [this, action, &settings](bool enabled) {
            if (enabled) {
                const auto name = (_prefix + QStringLiteral("active")).toStdWString();
                _lease = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
                if (_lease && QFileInfo(_player).isFile()) {
                    ensureWorker();
                    _check.start();
                } else {
                    release();
                    const QSignalBlocker blocker(action);
                    action->setChecked(false);
                }
            } else {
                release();
            }
            settings.setValue(QStringLiteral("FastStart"), action->isChecked());
        });
        action->setChecked(settings.value(QStringLiteral("FastStart"), false).toBool());
    }

    ~QuickLookFastStart() override { release(); }

private:
    void ensureWorker()
    {
        const auto name = (_prefix + QStringLiteral("slot")).toStdWString();
        if (HANDLE slot = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str())) {
            CloseHandle(slot);
        } else if (GetLastError() == ERROR_FILE_NOT_FOUND) {
            QProcess::startDetached(_player, {QStringLiteral("--prepare-next-window")});
        }
    }

    void release()
    {
        _check.stop();
        if (_lease) {
            CloseHandle(_lease);
            _lease = nullptr;
        }
    }

    QString _player;
    QString _prefix;
    QTimer _check;
    HANDLE _lease = nullptr;
};

}
