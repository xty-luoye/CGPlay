#include "QuickLookApp.h"
#include "component/ComponentManager.h"
#include "common/jobs/JobSystem.h"

#include <QApplication>
#include <QIcon>
#include <QScopeGuard>
#include <QSharedMemory>
#include <QSurfaceFormat>
#include <QtConcurrent/QtConcurrentRun>

#include <windows.h>

int main(int argc, char* argv[])
{
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto releaseCom = qScopeGuard([comResult] {
        if (SUCCEEDED(comResult)) CoUninitialize();
    });

    QApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);

    QSurfaceFormat fmt;
    fmt.setVersion(4, 1);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
    fmt.setDepthBufferSize(24);
    fmt.setStencilBufferSize(8);
    fmt.setSwapInterval(1);
    QSurfaceFormat::setDefaultFormat(fmt);

    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    app.setApplicationName("CGPlayQuickLook");
    app.setWindowIcon(QIcon(QStringLiteral(":/cgplay/CGPlay.png")));

    QSharedMemory sharedMemory(QStringLiteral("CGPlayQuickLookSingleton"));
    if (!sharedMemory.create(1)) return 0;

    cgplay::ComponentManager& componentManager = cgplay::ComponentManager::instance();
    const QString envManifest = QString::fromLocal8Bit(
        qgetenv("CGPLAY_MANIFEST_URL")).trimmed();
    if (!envManifest.isEmpty()) {
        componentManager.setManifestUrl(envManifest);
    }
    cgplay::quicklook::QuickLookApp quickLook;
    if (!quickLook.start()) return 1;

    // The tray and its standby player can use the bundled or cached manifest.
    cgplay::JobContext refreshContext;
    auto refresh = QtConcurrent::run([&componentManager, &refreshContext] {
        componentManager.refreshRemoteManifest(refreshContext);
    });
    const int result = app.exec();
    refreshContext.cancel();
    refresh.waitForFinished();
    return result;
}
