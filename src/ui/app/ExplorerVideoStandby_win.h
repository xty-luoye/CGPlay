#pragma once

#include <QCoreApplication>
#include "common/core/ExplorerVideoNames_win.h"
#include <QDir>
#include <QEventLoop>
#include <QProcess>
#include <QOpenGLWidget>
#include <QFontMetrics>
#include <QOpenGLContext>
#include <QTimer>
#include <QWinEventNotifier>
#include <qt_windows.h>

namespace cgplay::explorer_video {

inline QString imagePath()
{
    wchar_t image[32768];
    const DWORD size = GetModuleFileNameW(nullptr, image, 32768);
    return QDir::fromNativeSeparators(QString::fromWCharArray(image, size));
}

inline QString objectName(const char* suffix)
{
    static const QString prefix = objectPrefix(imagePath());
    return prefix + QString::fromLatin1(suffix);
}

class Handle {
public:
    explicit Handle(HANDLE h) : value(h) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
    HANDLE value;
};

// Kernel mutex ownership is released even when a launcher exits midway through
// copying a path. Another double-click can then use the same waiting process.
class RequestLock {
public:
    RequestLock() : handle(CreateMutexW(nullptr, FALSE, objectName("lock").toStdWString().c_str()))
    {
        const DWORD result = handle.value ? WaitForSingleObject(handle.value, 0) : WAIT_FAILED;
        acquired = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
    }
    ~RequestLock() { if (acquired) ReleaseMutex(handle.value); }
    Handle handle;
    bool acquired = false;
};

struct Request {
    LONG state; // 0 preparing or retired, 1 accepting, 2 published
    DWORD worker;
    wchar_t path[32768];
};

class Slot {
public:
    explicit Slot(bool create) : mapping(nullptr)
    {
        const auto name = objectName("slot").toStdWString();
        if (create) {
            mapping.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                0, sizeof(Request), name.c_str());
            existed = GetLastError() == ERROR_ALREADY_EXISTS;
        } else {
            mapping.value = OpenFileMappingW(FILE_MAP_WRITE, FALSE, name.c_str());
        }
        if (mapping.value)
            data = static_cast<Request*>(MapViewOfFile(mapping.value, FILE_MAP_WRITE, 0, 0, sizeof(Request)));
    }
    ~Slot() { if (data) UnmapViewOfFile(data); }
    Handle mapping;
    bool existed = false;
    Request* data = nullptr;
};

inline bool forward(Slot& slot, const QString& path)
{
    RequestLock lock;
    if (!lock.acquired || InterlockedCompareExchange(&slot.data->state, 0, 0) != 1) return false;
    Handle wake(OpenEventW(EVENT_MODIFY_STATE, FALSE, objectName("wake").toStdWString().c_str()));
    Handle peer(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, slot.data->worker));
    wchar_t image[32768];
    DWORD size = 32768;
    if (!wake.value || !peer.value || !QueryFullProcessImageNameW(peer.value, 0, image, &size)
        || QDir::fromNativeSeparators(QString::fromWCharArray(image, size)).compare(
            imagePath(), Qt::CaseInsensitive) != 0 || path.size() >= 32768) {
        return false;
    }
    AllowSetForegroundWindow(slot.data->worker);
    path.toWCharArray(slot.data->path);
    slot.data->path[path.size()] = 0;
    InterlockedExchange(&slot.data->state, 2);
    if (SetEvent(wake.value)) return true;
    InterlockedExchange(&slot.data->state, 1);
    return false;
}

inline bool hasPlayer()
{
    Handle active(OpenEventW(SYNCHRONIZE, FALSE, objectName("active").toStdWString().c_str()));
    return active.value != nullptr;
}

inline bool claimPlayerWindow()
{
    static Handle owner(nullptr);
    static const bool first = [] {
        const auto name = objectName("windowOwner").toStdWString();
        owner.value = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
        return owner.value && GetLastError() != ERROR_ALREADY_EXISTS;
    }();
    return first;
}

inline QString awaitOpen()
{
    Slot slot(true);
    if (!slot.data || slot.existed || !hasPlayer()) return {};
    Handle wake(CreateEventW(nullptr, FALSE, FALSE, objectName("wake").toStdWString().c_str()));
    if (!wake.value) return {};
    slot.data->worker = GetCurrentProcessId();
    InterlockedExchange(&slot.data->state, 1);
    QEventLoop loop;
    QWinEventNotifier notify(wake.value);
    QObject::connect(&notify, &QWinEventNotifier::activated, &loop, &QEventLoop::quit);
    QTimer lifetime;
    QObject::connect(&lifetime, &QTimer::timeout, &loop, [&] {
        if (hasPlayer()) return;
        RequestLock lock;
        if (lock.acquired && InterlockedCompareExchange(&slot.data->state, 0, 1) == 1) loop.quit();
    });
    lifetime.start(500);
    QOpenGLContext::openGLModuleType();
    QFontMetrics(QFont(QStringList{QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")}, 10))
        .horizontalAdvance(QStringLiteral("CGPlay 播放列表"));
    if (InterlockedCompareExchange(&slot.data->state, 0, 0) == 1) {
        // Release the scratch surface while idle. A pending open will create
        // the real viewport immediately and does not need this extra surface.
        QOpenGLWidget warmWidget;
        warmWidget.setAttribute(Qt::WA_DontShowOnScreen);
        warmWidget.setAttribute(Qt::WA_ShowWithoutActivating);
        warmWidget.resize(32, 32);
        warmWidget.grabFramebuffer();
    }
#ifdef CGPLAY_STANDBY_AVFORMAT_DLL
    if (InterlockedCompareExchange(&slot.data->state, 0, 0) == 1) {
        // The delay import stays untouched in short-lived forwarding processes.
        // Keep the bundled demuxer and its codec dependencies mapped for playback.
        const auto path = QDir(QCoreApplication::applicationDirPath())
            .absoluteFilePath(QStringLiteral(CGPLAY_STANDBY_AVFORMAT_DLL)).toStdWString();
        static const HMODULE demuxer = LoadLibraryExW(path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        Q_UNUSED(demuxer);
    }
#endif
    if (InterlockedCompareExchange(&slot.data->state, 0, 0) != 2) loop.exec();
    if (InterlockedCompareExchange(&slot.data->state, 0, 2) != 2) return {};
    slot.data->path[32767] = 0;
    return QString::fromWCharArray(slot.data->path);
}

inline void prepareNext()
{
    static Handle active(CreateEventW(nullptr, TRUE, FALSE, objectName("active").toStdWString().c_str()));
    if (active.value && !Slot(false).data)
        QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--prepare-next-window")});
}
}
