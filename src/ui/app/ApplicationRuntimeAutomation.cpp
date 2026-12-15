#include "Application.h"

#include "SecondaryWindow.h"

#include "common/core/OverlayRuntimeDebug.h"
#include "common/core/ServiceLocator.h"
#include "common/events/EventBus.h"
#include "common/events/api/IEventBus.h"
#include "common/events/api/EventTypes.h"
#include "common/theme/ThemeService.h"
#include "ai/AIContextBuilder.h"
#include "ai/AIProviderManager.h"
#include "ai/AIWorkflowService.h"
#include "ai/MediaFrameSnapshotService.h"
#include "ai/OpenAIResponsesProvider.h"
#include "ai/SubtitleGenerationService.h"
#include "ai/TranslationPlaybackStrategy.h"
#include "ai/WindowsDpapiCredentialStore.h"
#include "ai/discovery/AIProviderDetector.h"
#include "plugins/PluginManager.h"
#include "plugins/annotation/AnnotationPlugin.h"
#include "plugins/ocio/OcioPlugin.h"
#include "plugins/quicklook/QuickLookPlugin.h"
#include "annotation/AnnotationManager.h"
#include "annotation/AnnotationOverlayProvider.h"
#include "annotation/api/IAnnotationService.h"
#include "cache/CacheManager.h"
#include "component/ComponentManager.h"
#include "core/session/api/ISessionContributor.h"
#include "hwdecode/HardwareDecodeManager.h"
#include "media/MediaProbe.h"
#include "media/MediaService.h"
#include "ocio/OcioManager.h"
#include "playback/PlaybackController.h"
#include "playback/api/IPlaybackService.h"
#include "playback/PlaybackStats.h"
#include "settings/api/ISettingsService.h"
#include "settings/SettingsService.h"
#include "viewer/TlViewport.h"
#include "viewer/ViewerWidget.h"
#include "features/annotation/api/IAnnotationViewBridge.h"
#include "viewer/api/IActivePlaybackView.h"
#include "viewer/api/IOverlayHost.h"
#include "viewer/api/IOverlayProvider.h"

#if CGPLAY_HAS_TLRENDER
#include <ftk/Core/Context.h>
#include <ftk/Core/Image.h>
#include <ftk/Core/LogSystem.h>
#endif
#include "viewer/api/IViewerCoordinateMapper.h"

#include <QAction>
#include <QAbstractButton>
#include <QComboBox>
#include <QDateTime>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QDockWidget>
#include <QStatusBar>
#include <QFrame>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QImage>
#include <QIcon>
#include <QLineEdit>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMetaObject>
#include <QPalette>
#include <QPixmap>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QScreen>
#include <QStandardPaths>
#include <QSet>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QWidget>
#include <QToolButton>
#include <QGraphicsDropShadowEffect>
#include <QVector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#include <cstdlib>

#include "ApplicationRuntimeSupport.h"

namespace cgplay {

using namespace application_runtime;

namespace {

QJsonArray providerSummaryArray(const QVector<ProviderCountSummary>& summaries)
{
    QJsonArray array;
    for (const auto& summary : summaries) {
        QJsonObject item;
        item.insert(QStringLiteral("plugin"), summary.plugin);
        item.insert(QStringLiteral("count"), summary.count);
        array.append(item);
    }
    return array;
}

} // namespace

int Application::_runComponentCheck()
{
    ComponentManager& manager = ComponentManager::instance();
    QString error;
    const bool refreshed = manager.refreshRemoteManifest(&error);
    const QStringList missing = manager.missingRequiredComponents();

    QJsonObject result;
    result.insert(QStringLiteral("manifestRefreshed"), refreshed);
    result.insert(QStringLiteral("manifestError"), error);
    result.insert(QStringLiteral("currentVersion"), applicationVersion());
    result.insert(QStringLiteral("remoteVersion"), manager.remoteAppVersion());
    result.insert(QStringLiteral("updateAvailable"), manager.isAppUpdateAvailable(applicationVersion()));

    QJsonArray pluginArray;
    if (_pluginManager) {
        const QStringList pluginIds = _pluginManager->loadedPluginIds();
        for (const QString& id : pluginIds) {
            pluginArray.append(id);
        }
    }
    result.insert(QStringLiteral("loadedPlugins"), pluginArray);

    QJsonArray dynamicPluginArray;
    if (_pluginManager) {
        const QStringList pluginIds = _pluginManager->loadedDynamicPluginIds();
        for (const QString& id : pluginIds) {
            dynamicPluginArray.append(id);
        }
    }
    result.insert(QStringLiteral("loadedDynamicPlugins"), dynamicPluginArray);

    if (_pluginManager) {
        result.insert(QStringLiteral("menuProviders"),
                      providerSummaryArray(_pluginManager->menuProviderSummaries()));
        result.insert(QStringLiteral("toolbarProviders"),
                      providerSummaryArray(_pluginManager->toolbarProviderSummaries()));
        result.insert(QStringLiteral("panelProviders"),
                      providerSummaryArray(_pluginManager->panelProviderSummaries()));
    } else {
        result.insert(QStringLiteral("menuProviders"), QJsonArray());
        result.insert(QStringLiteral("toolbarProviders"), QJsonArray());
        result.insert(QStringLiteral("panelProviders"), QJsonArray());
    }

    QJsonArray missingArray;
    for (const QString& id : missing) {
        missingArray.append(id);
    }
    result.insert(QStringLiteral("missingComponents"), missingArray);

    const QByteArray json = QJsonDocument(result).toJson(QJsonDocument::Indented);
    if (!_componentCheckOutput.isEmpty()) {
        QFile file(_componentCheckOutput);
        QDir().mkpath(QFileInfo(file).absolutePath());
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            file.write(json);
        }
    }
    QTextStream out(stdout);
    out.setEncoding(QStringConverter::Utf8);
    out << json << Qt::endl;
    return 0;
}

QJsonObject Application::_captureRuntimeDump() const
{
    QJsonObject dump;
    dump.insert(QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    dump.insert(QStringLiteral("version"), applicationVersion());
    dump.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());
    dump.insert(QStringLiteral("overlayDebugEnabled"), _overlayDebugMode);
    dump.insert(QStringLiteral("fallbackEnabled"), !_disablePluginFallback);
    dump.insert(QStringLiteral("activeViewId"), _activeViewId);
    dump.insert(QStringLiteral("hasActiveView"), hasActiveView());

    QJsonArray windows;
    if (_mainWindow && _mainWindow->viewerWidget()) {
        windows.append(QJsonObject{
            { QStringLiteral("window"), QStringLiteral("main") },
            { QStringLiteral("viewId"), _mainWindow->viewerWidget()->viewId() },
            { QStringLiteral("active"), _mainWindow->viewerWidget()->viewId() == _activeViewId }
        });
    }
    for (int index = 0; index < static_cast<int>(_secondaryWindows.size()); ++index) {
        auto* secondary = _secondaryWindows[index];
        if (!secondary || !secondary->viewerWidget()) {
            continue;
        }
        windows.append(QJsonObject{
            { QStringLiteral("window"), QStringLiteral("secondary") },
            { QStringLiteral("index"), index },
            { QStringLiteral("viewId"), secondary->viewerWidget()->viewId() },
            { QStringLiteral("active"), secondary->viewerWidget()->viewId() == _activeViewId }
        });
    }
    dump.insert(QStringLiteral("windows"), windows);

    // Keep the effective appearance contract observable for automated smoke
    // tests and profile migration checks.  These are resolved runtime tokens,
    // not raw settings, so the dump reflects what Qt widgets actually use.
    if (qApp) {
        const auto appProperty = [](const char* name) -> QJsonValue {
            const QVariant value = qApp->property(name);
            return value.isValid() ? QJsonValue::fromVariant(value) : QJsonValue();
        };
        QJsonObject appearance{
            { QStringLiteral("mode"), appProperty("cgplay.themeMode") },
            { QStringLiteral("backgroundColor"), appProperty("cgplay.backgroundColor") },
            { QStringLiteral("backgroundSecondary"), appProperty("cgplay.backgroundSecondary") },
            { QStringLiteral("backgroundType"), appProperty("cgplay.backgroundType") },
            { QStringLiteral("backgroundImage"), appProperty("cgplay.backgroundImage") },
            { QStringLiteral("backgroundImageConfigured"), appProperty("cgplay.backgroundImageConfigured") },
            { QStringLiteral("backgroundImageValid"), appProperty("cgplay.backgroundImageValid") },
            { QStringLiteral("fillMode"), appProperty("cgplay.backgroundFillMode") },
            { QStringLiteral("backgroundOpacity"), appProperty("cgplay.backgroundOpacity") },
            { QStringLiteral("panelColor"), appProperty("cgplay.panelColor") },
            { QStringLiteral("panelOpacity"), appProperty("cgplay.panelOpacity") },
            { QStringLiteral("toolbarColor"), appProperty("cgplay.toolbarColor") },
            { QStringLiteral("toolbarOpacity"), appProperty("cgplay.toolbarOpacity") },
            { QStringLiteral("timelineColor"), appProperty("cgplay.timelineColor") },
            { QStringLiteral("timelineOpacity"), appProperty("cgplay.timelineOpacity") },
            { QStringLiteral("viewerColor"), appProperty("cgplay.viewerColor") },
            { QStringLiteral("dialogColor"), appProperty("cgplay.dialogColor") },
            { QStringLiteral("textColor"), appProperty("cgplay.textColor") },
            { QStringLiteral("borderColor"), appProperty("cgplay.borderColor") },
            { QStringLiteral("accentColor"), appProperty("cgplay.accentColor") },
            { QStringLiteral("subtitleOpacity"), appProperty("cgplay.subtitleOpacity") },
            { QStringLiteral("viewerOpacity"), appProperty("cgplay.viewerOpacity") },
            { QStringLiteral("brightness"), appProperty("cgplay.backgroundBrightness") },
            { QStringLiteral("saturation"), appProperty("cgplay.backgroundSaturation") },
            { QStringLiteral("blurRadius"), appProperty("cgplay.backgroundBlurRadius") },
            { QStringLiteral("vignette"), appProperty("cgplay.backgroundVignette") },
            { QStringLiteral("shadowStrength"), appProperty("cgplay.shadowStrength") },
            { QStringLiteral("dynamicBackground"), appProperty("cgplay.dynamicBackground") }
            ,{ QStringLiteral("buttonOpacity"), appProperty("cgplay.buttonOpacity") }
        };
        dump.insert(QStringLiteral("appearance"), appearance);
    }

    if (_mainWindow) {
        QJsonObject customization;
        customization.insert(
            QStringLiteral("workspacePreset"),
            _userSettings
                ? _userSettings->value(QStringLiteral("workspace/preset"), QStringLiteral("\u9ed8\u8ba4\u5ba1\u7247")).toString()
                : QString());
        customization.insert(
            QStringLiteral("mouseWheel"),
            _userSettings
                ? _userSettings->value(QStringLiteral("input/mouseWheel"), QStringLiteral("zoom")).toString()
                : QStringLiteral("zoom"));
        const auto readBindingObject = [](const QString& fileName) {
            QFile file(QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).filePath(fileName));
            if (!file.open(QIODevice::ReadOnly)) return QJsonObject{};
            QJsonParseError error{};
            const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
            return error.error == QJsonParseError::NoError && document.isObject()
                ? document.object() : QJsonObject{};
        };
        customization.insert(QStringLiteral("mouseBindings"), readBindingObject(QStringLiteral("mouse_bindings.json")));
        customization.insert(QStringLiteral("gamepadBindings"), readBindingObject(QStringLiteral("gamepad_bindings.json")));

        QJsonArray commands;
        QSet<QString> emittedCommands;
        for (QAction* action : _mainWindow->findChildren<QAction*>()) {
            if (!action) continue;
            const QString id = action->property("commandId").toString().trimmed();
            if (id.isEmpty() || emittedCommands.contains(id)) continue;
            emittedCommands.insert(id);
            commands.append(QJsonObject{
                {QStringLiteral("id"), id},
                {QStringLiteral("shortcut"), action->shortcut().toString(QKeySequence::PortableText)},
                {QStringLiteral("enabled"), action->isEnabled()},
                {QStringLiteral("visible"), action->isVisible()}
            });
        }
        customization.insert(QStringLiteral("commands"), commands);

        if (auto* splitter = _mainWindow->findChild<QSplitter*>(QStringLiteral("cgplayMainSplitter"))) {
            QJsonArray sizes;
            for (int size : splitter->sizes()) sizes.append(size);
            customization.insert(QStringLiteral("splitterSizes"), sizes);
        }

        QJsonArray customButtons;
        for (QWidget* widget : _mainWindow->findChildren<QWidget*>()) {
            if (!widget || !widget->property("cgplay.customButton").toBool()) continue;
            auto* button = qobject_cast<QAbstractButton*>(widget);
            customButtons.append(QJsonObject{
                {QStringLiteral("id"), widget->property("commandId").toString()},
                {QStringLiteral("objectName"), widget->objectName()},
                {QStringLiteral("text"), button ? button->text() : QString()},
                {QStringLiteral("visible"), widget->isVisible()},
                {QStringLiteral("enabled"), widget->isEnabled()},
                {QStringLiteral("width"), widget->width()},
                {QStringLiteral("height"), widget->height()},
                {QStringLiteral("styleSheet"), widget->styleSheet()}
            });
        }
        customization.insert(QStringLiteral("customButtons"), customButtons);
        QJsonArray buttonStyleTargets;
        for (QAbstractButton* button : _mainWindow->findChildren<QAbstractButton*>()) {
            if (!button) continue;
            QString styleId = button->property("commandId").toString().trimmed();
            if (styleId.isEmpty()) styleId = button->property("cgplay.style.id").toString().trimmed();
            if (styleId.isEmpty()) continue;
            buttonStyleTargets.append(QJsonObject{
                {QStringLiteral("id"), styleId},
                {QStringLiteral("objectName"), button->objectName()},
                {QStringLiteral("text"), button->text()},
                {QStringLiteral("hasIcon"), !button->icon().isNull()},
                {QStringLiteral("iconWidth"), button->iconSize().width()},
                {QStringLiteral("iconHeight"), button->iconSize().height()},
                {QStringLiteral("minimumWidth"), button->minimumWidth()},
                {QStringLiteral("minimumHeight"), button->minimumHeight()},
                {QStringLiteral("maximumWidth"), button->maximumWidth()},
                {QStringLiteral("maximumHeight"), button->maximumHeight()},
                {QStringLiteral("customStyleApplied"), button->property("cgplay.customStyleApplied").toBool()},
                {QStringLiteral("styleSheet"), button->styleSheet()}
            });
        }
        customization.insert(QStringLiteral("buttonStyleTargets"), buttonStyleTargets);
        if (auto* host = _mainWindow->findChild<QWidget*>(QStringLiteral("cgplayCustomToolbar"))) {
            customization.insert(QStringLiteral("customToolbarVisible"), host->isVisible());
        }
        dump.insert(QStringLiteral("customization"), customization);
    }

    if (_mainWindow) {
        const auto widgetGeometry = [this](const QString& objectName) {
            QJsonObject item{{QStringLiteral("objectName"), objectName}};
            QWidget* widget = _mainWindow->findChild<QWidget*>(objectName);
            item.insert(QStringLiteral("present"), widget != nullptr);
            if (widget) {
                const QRect rect = widget->geometry();
                item.insert(QStringLiteral("x"), rect.x());
                item.insert(QStringLiteral("y"), rect.y());
                item.insert(QStringLiteral("width"), rect.width());
                item.insert(QStringLiteral("height"), rect.height());
                item.insert(QStringLiteral("visible"), widget->isVisible());
            }
            return item;
        };
        dump.insert(QStringLiteral("viewerGeometry"), QJsonObject{
            {QStringLiteral("shell"), widgetGeometry(QStringLiteral("cgplayViewerShell"))},
            {QStringLiteral("viewer"), widgetGeometry(QStringLiteral("ViewerWidget"))},
            {QStringLiteral("chrome"), widgetGeometry(QStringLiteral("viewerChrome"))},
            {QStringLiteral("centerSplitter"), widgetGeometry(QStringLiteral("cgplayCenterSplitter"))}
        });
        const auto dockObject = [this](const QString& objectName) {
            QJsonObject item{
                { QStringLiteral("objectName"), objectName }
            };
            auto* dock = _mainWindow->findChild<QDockWidget*>(objectName);
            item.insert(QStringLiteral("present"), dock != nullptr);
            if (!dock) {
                return item;
            }
            const QRect geometry = dock->geometry();
            item.insert(QStringLiteral("visible"), dock->isVisible());
            item.insert(QStringLiteral("floating"), dock->isFloating());
            item.insert(QStringLiteral("x"), geometry.x());
            item.insert(QStringLiteral("y"), geometry.y());
            item.insert(QStringLiteral("width"), geometry.width());
            item.insert(QStringLiteral("height"), geometry.height());
            item.insert(QStringLiteral("title"), dock->windowTitle());
            return item;
        };

        dump.insert(QStringLiteral("aiWorkspaceDock"), dockObject(QStringLiteral("AIAgentWorkspaceDock")));
    }

    QJsonObject pluginInfo;
    QJsonArray loadedPlugins;
    QJsonArray loadedDynamicPlugins;
    QJsonObject providers;
    if (_pluginManager) {
        for (const QString& id : _pluginManager->loadedPluginIds()) {
            loadedPlugins.append(id);
        }
        for (const QString& id : _pluginManager->loadedDynamicPluginIds()) {
            loadedDynamicPlugins.append(id);
        }
        providers.insert(QStringLiteral("menuProviders"),
                         providerSummaryArray(_pluginManager->menuProviderSummaries()));
        providers.insert(QStringLiteral("toolbarProviders"),
                         providerSummaryArray(_pluginManager->toolbarProviderSummaries()));
        providers.insert(QStringLiteral("panelProviders"),
                         providerSummaryArray(_pluginManager->panelProviderSummaries()));
    } else {
        providers.insert(QStringLiteral("menuProviders"), QJsonArray());
        providers.insert(QStringLiteral("toolbarProviders"), QJsonArray());
        providers.insert(QStringLiteral("panelProviders"), QJsonArray());
    }
    pluginInfo.insert(QStringLiteral("loadedPlugins"), loadedPlugins);
    pluginInfo.insert(QStringLiteral("loadedDynamicPlugins"), loadedDynamicPlugins);
    dump.insert(QStringLiteral("plugins"), pluginInfo);
    dump.insert(QStringLiteral("providers"), providers);

    auto* annotationService = ServiceLocator::getService<IAnnotationService>();
    auto* sessionContributor = ServiceLocator::getService<ISessionContributor>();
    auto* eventBus = ServiceLocator::getService<IEventBus>();
    auto* playbackService = ServiceLocator::getService<IPlaybackService>();
    auto* activeView = ServiceLocator::getService<IActivePlaybackView>();
    auto* overlayHost = ServiceLocator::getService<IOverlayHost>();
    auto* coordinateMapper = ServiceLocator::getService<IViewerCoordinateMapper>();
    auto* overlayProvider = ServiceLocator::getService<IOverlayProvider>();
    auto* annotationBridge = ServiceLocator::getService<IAnnotationViewBridge>();

    const bool annotationFallbackService = annotationService && _annoMgr &&
        annotationService == static_cast<IAnnotationService*>(_annoMgr.get());
    const bool sessionFallbackService = sessionContributor && _annoMgr &&
        sessionContributor == static_cast<ISessionContributor*>(_annoMgr.get());
    const bool overlayFallbackProvider = overlayProvider && _annotationFallbackOverlayProvider &&
        overlayProvider == static_cast<IOverlayProvider*>(_annotationFallbackOverlayProvider.get());
    const bool bridgeFallbackProvider = annotationBridge && _annotationFallbackOverlayProvider &&
        annotationBridge == static_cast<IAnnotationViewBridge*>(_annotationFallbackOverlayProvider.get());

    QJsonArray capabilities;
    const auto appendCapability = [&capabilities](
        const QString& name,
        bool present,
        const QString& owner = {},
        const QString& viewId = {}) {
        QJsonObject item{
            { QStringLiteral("name"), name },
            { QStringLiteral("present"), present }
        };
        if (!owner.isEmpty()) {
            item.insert(QStringLiteral("owner"), owner);
        }
        if (!viewId.isEmpty()) {
            item.insert(QStringLiteral("viewId"), viewId);
        }
        capabilities.append(item);
    };
    appendCapability(QStringLiteral("PluginManager"), _pluginManager != nullptr, QStringLiteral("Application"));
    appendCapability(QStringLiteral("IEventBus"), eventBus != nullptr, QStringLiteral("Application"));
    appendCapability(QStringLiteral("IActivePlaybackView"), activeView != nullptr, QStringLiteral("Application"), _activeViewId);
    appendCapability(QStringLiteral("IPlaybackService"), playbackService != nullptr, QStringLiteral("activeView"), _activeViewId);
    appendCapability(QStringLiteral("IOverlayHost"), overlayHost != nullptr, QStringLiteral("activeView"), _activeViewId);
    appendCapability(QStringLiteral("IViewerCoordinateMapper"), coordinateMapper != nullptr, QStringLiteral("activeView"), _activeViewId);
    appendCapability(QStringLiteral("IAnnotationService"),
                     annotationService != nullptr,
                     annotationFallbackService ? QStringLiteral("annotationFallback") : QStringLiteral("annotationPlugin"),
                     _activeViewId);
    appendCapability(QStringLiteral("ISessionContributor"),
                     sessionContributor != nullptr,
                     sessionFallbackService ? QStringLiteral("annotationFallback") : QStringLiteral("annotationPlugin"),
                     _activeViewId);
    appendCapability(QStringLiteral("IOverlayProvider"),
                     overlayProvider != nullptr,
                     overlayFallbackProvider ? QStringLiteral("annotationFallback") : QStringLiteral("annotationPlugin"),
                     overlayProvider ? overlayProvider->boundViewId() : QString());
    appendCapability(QStringLiteral("IAnnotationViewBridge"),
                     annotationBridge != nullptr,
                     bridgeFallbackProvider ? QStringLiteral("annotationFallback") : QStringLiteral("annotationPlugin"),
                     overlayProvider ? overlayProvider->boundViewId() : QString());
    dump.insert(QStringLiteral("capabilities"), capabilities);

    QJsonArray bridges;
    if (annotationBridge || overlayProvider) {
        QJsonObject bridge{
            { QStringLiteral("name"), QStringLiteral("annotation") },
            { QStringLiteral("pluginName"),
              bridgeFallbackProvider ? QStringLiteral("annotationFallback") : QStringLiteral("annotation") },
            { QStringLiteral("providerId"), QStringLiteral("annotation.overlay") },
            { QStringLiteral("present"), annotationBridge != nullptr },
            { QStringLiteral("boundViewId"), overlayProvider ? overlayProvider->boundViewId() : QString() },
            { QStringLiteral("overlayCount"), overlayProvider ? overlayProvider->overlayCount() : 0 },
            { QStringLiteral("overlayInstanceId"),
              overlayProvider ? static_cast<double>(overlayProvider->overlayInstanceId()) : 0.0 },
            { QStringLiteral("hasOverlayBinding"), overlayProvider ? overlayProvider->hasOverlayBinding() : false },
            { QStringLiteral("hasOverlayHostBinding"), overlayProvider ? overlayProvider->hasOverlayHostBinding() : false },
            { QStringLiteral("hasCoordinateMapperBinding"),
              overlayProvider ? overlayProvider->hasCoordinateMapperBinding() : false }
        };
        if (annotationBridge) {
            bridge.insert(QStringLiteral("currentFrame"), annotationBridge->currentFrame());
            bridge.insert(QStringLiteral("selectedAnnotationId"), annotationBridge->selectedAnnotationId());
        }
        bridges.append(bridge);
        dump.insert(QStringLiteral("overlayCount"), overlayProvider ? overlayProvider->overlayCount() : 0);
    } else {
        dump.insert(QStringLiteral("overlayCount"), 0);
    }
    dump.insert(QStringLiteral("bridges"), bridges);

    if (_mainWindow) {
        dump.insert(QStringLiteral("annotationRuntime"), _mainWindow->captureRuntimeAnnotationState());
    } else {
        dump.insert(QStringLiteral("annotationRuntime"), QJsonObject());
    }

    return dump;
}

bool Application::_writeRuntimeDump(const QString& outputPath, const QJsonObject& dump) const
{
    return writeJsonObjectFile(outputPath, dump);
}

int Application::_runRuntimeDump()
{
    QString outputPath = _dumpRuntimeOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/cgplay_runtime_dump.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();
    processEvents();

    const QJsonObject dump = _captureRuntimeDump();
    if (!_writeRuntimeDump(outputPath, dump)) {
        qCritical() << "[RuntimeDump] Cannot write output:" << outputPath;
        return 4;
    }

    const QByteArray json = QJsonDocument(dump).toJson(QJsonDocument::Indented);
    QTextStream out(stdout);
    out.setEncoding(QStringConverter::Utf8);
    out << json << Qt::endl;
    qInfo() << "[RuntimeDump] Saved:" << outputPath;
    return 0;
}

int Application::_runPlaybackBenchmark()
{
    QFileInfo mediaInfo(_benchmarkMedia);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[Benchmark] Media not found:" << _benchmarkMedia;
        return 2;
    }

    QString outputPath = _benchmarkOutput;
    if (outputPath.isEmpty()) {
        outputPath = mediaInfo.absolutePath() + QStringLiteral("/cgplay_playback_benchmark.json");
    }
    const QString screenshotPath = deriveSiblingArtifactPath(outputPath, QStringLiteral(".png"));

    _mainWindow->resize(1500, 840);
    _mainWindow->show();
    if (_hwDecodeMgr && !_automationSettingsNamespace.isEmpty() &&
        qEnvironmentVariableIntValue("CGPLAY_BENCHMARK_FORCE_SOFTWARE") == 1)
        _hwDecodeMgr->setHwAccelType(HwAccelType::None);
    QElapsedTimer openToDraw;
    openToDraw.start();
    _mainWindow->openFile(mediaInfo.absoluteFilePath());

    auto* playback = _mainWindow->playbackController();
    // openFile probes and constructs the player asynchronously. Keep the
    // automation event loop alive until completion instead of rejecting a
    // healthy source before its open callback has run.
    QElapsedTimer openWait;
    openWait.start();
    while (playback && !playback->isValid() && openWait.elapsed() < 30000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    if (!playback || !playback->isValid()) {
        qCritical() << "[Benchmark] Player failed to open:" << mediaInfo.absoluteFilePath();
        return 3;
    }
    auto* playbackController = dynamic_cast<PlaybackController*>(playback);
    auto* viewport = _mainWindow->viewerWidget() ? _mainWindow->viewerWidget()->viewport() : nullptr;

    bool seekRequested = false;
    const int seekFrame = qEnvironmentVariableIntValue("CGPLAY_BENCHMARK_SEEK_FRAME", &seekRequested);
    qint64 openToDrawMs = -1;
    qint64 seekToDrawMs = -1;
    if (seekRequested) {
        if (!viewport || seekFrame < 0 || seekFrame >= playback->totalFrames() || playback->fps() <= 0)
            return 3;
        const auto drawnSeconds = [&] {
            return viewport->benchmarkDiagnostics().value("last_drawn_source_seconds").toDouble(-1.);
        };
        QElapsedTimer wait;
        wait.start();
        while (drawnSeconds() < 0. && wait.elapsed() < 15000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(2);
        }
        if (drawnSeconds() < 0.) return 3;
        openToDrawMs = openToDraw.elapsed();
        double targetFrame = seekFrame;
#if CGPLAY_HAS_TLRENDER
        if (playbackController && playbackController->player())
            targetFrame += playbackController->player()->getTimeRange().start_time().value_rescaled_to(playback->fps());
#endif
        playback->pause();
        wait.restart();
        playback->seekToFrame(seekFrame);
        while (std::abs(drawnSeconds() * playback->fps() - targetFrame) >= .5 && wait.elapsed() < 15000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(2);
        }
        if (std::abs(drawnSeconds() * playback->fps() - targetFrame) < .5) {
            seekToDrawMs = wait.elapsed();
            if (qEnvironmentVariableIsSet("CGPLAY_BENCHMARK_CAPTURE_SEEK") &&
                !viewport->grabFramebuffer().save(deriveSiblingArtifactPath(outputPath, QStringLiteral(".seek.png"))))
                return 4;
        }
        playback->forward();
    }

    auto* stats = playback->playbackStats();
    if (stats) {
        stats->reset();
    }
    if (viewport) {
        viewport->resetRenderStats();
    }

    QElapsedTimer elapsed;
    elapsed.start();
    QDateTime playbackStartWall;
    qint64 playbackStartElapsedMs = 0;

    struct FrameSample
    {
        int frame = 0;
        qint64 tMs = 0;
        double sourceSeconds = -1.0;
    };
    QVector<FrameSample> samples;
    samples.reserve(2048);
    QJsonObject speedBeforeForward;
    QJsonObject speedAfterForward;
    QObject benchmarkCallbacks;

    auto captureSpeedState = [&]() {
        QJsonObject state;
#if CGPLAY_HAS_TLRENDER
        if (playbackController && playbackController->player()) {
            auto player = playbackController->player();
            const auto playbackState = player->getPlayback();
            int playbackValue = 0;
            if (playbackState == tl::Playback::Forward) {
                playbackValue = 1;
            } else if (playbackState == tl::Playback::Reverse) {
                playbackValue = 2;
            }
            state.insert(QStringLiteral("playback"), playbackValue);
            state.insert(QStringLiteral("speed"), player->getSpeed());
            state.insert(QStringLiteral("speedMult"), player->getSpeedMult());
            state.insert(QStringLiteral("actualSpeed"), player->getActualSpeed());
            state.insert(QStringLiteral("timeRangeRate"), player->getTimeRange().duration().rate());
            state.insert(QStringLiteral("videoLayer"), player->getVideoLayer());
            state.insert(QStringLiteral("cacheVideoGB"), player->getCacheOptions().videoGB);
            state.insert(QStringLiteral("cacheReadBehind"), player->getCacheOptions().readBehind);
            state.insert(QStringLiteral("playerVideoRequests"), static_cast<int>(player->getPlayerOptions().videoRequestMax));
            state.insert(QStringLiteral("currentVideoCount"), static_cast<int>(player->getCurrentVideo().size()));
            state.insert(QStringLiteral("liveImageBytes"), static_cast<double>(ftk::Image::getTotalByteCount()));
            int validImages = 0;
            for (const auto& frame : player->getCurrentVideo())
                for (const auto& layer : frame.layers)
                    validImages += static_cast<bool>(layer.image) + static_cast<bool>(layer.imageB);
            state.insert(QStringLiteral("currentVideoImages"), validImages);
        }
#endif
        return state;
    };

    QObject::connect(
        playback->signalProxy(),
        &PlaybackServiceSignals::currentFrameChanged,
        &benchmarkCallbacks,
        [&](int frame, int) {
            const qint64 t = elapsed.elapsed();
            if (t >= _benchmarkWarmupMs) {
                double sourceSeconds = -1.0;
#if CGPLAY_HAS_TLRENDER
                if (playbackController && playbackController->player()) {
                    const auto& video = playbackController->player()->getCurrentVideo();
                    if (!video.empty()) sourceSeconds = video.front().time.to_seconds();
                }
#endif
                samples.push_back({ frame, t, sourceSeconds });
            }
        });

    QTimer::singleShot(_benchmarkWarmupMs, &benchmarkCallbacks, [&, playback, stats, viewport] {
        if (stats) {
            stats->reset();
        }
        if (viewport) {
            viewport->resetRenderStats();
        }
        playbackStartWall = QDateTime::currentDateTime();
        playbackStartElapsedMs = elapsed.elapsed();
        speedBeforeForward = captureSpeedState();
        playback->forward();
        speedAfterForward = captureSpeedState();
    });

    int exitCode = 0;
    QTimer::singleShot(
        _benchmarkWarmupMs + _benchmarkDurationMs,
        &benchmarkCallbacks,
        [&, playback, stats, mediaInfo, outputPath, screenshotPath] {
            const QDateTime playbackEndWall = QDateTime::currentDateTime();
            playback->stop();

            qint64 firstMs = 0;
            qint64 lastMs = 0;
            int firstFrame = 0;
            int lastFrame = 0;
            int frameEvents = samples.size();
            int forwardSteps = 0;
            int repeatedOrReverseSteps = 0;
            int skippedFrames = 0;
            int loopWraps = 0;
            int reverseSteps = 0;
            const int totalFrames = playback->totalFrames();

            if (!samples.isEmpty()) {
                firstMs = samples.first().tMs;
                lastMs = samples.last().tMs;
                firstFrame = samples.first().frame;
                lastFrame = samples.last().frame;
                for (int i = 1; i < samples.size(); ++i) {
                    int delta = samples[i].frame - samples[i - 1].frame;
                    // The benchmark plays forward. Count travel through the
                    // end/start boundary instead of subtracting wrapped frame
                    // numbers, which reports zero speed on short looped clips.
                    if (delta < 0 && totalFrames > 1 &&
                        samples[i - 1].frame >= totalFrames / 2 &&
                        samples[i].frame < totalFrames / 2) {
                        delta += totalFrames;
                        ++loopWraps;
                    }
                    if (delta > 0) {
                        forwardSteps += delta;
                        if (delta > 1) {
                            skippedFrames += delta - 1;
                        }
                    } else if (delta < 0) {
                        ++reverseSteps;
                        ++repeatedOrReverseSteps;
                    } else {
                        repeatedOrReverseSteps += 1;
                    }
                }
            }

            const double measuredSeconds =
                samples.size() > 1 ? static_cast<double>(lastMs - firstMs) / 1000.0 : 0.0;
            const double eventFps =
                measuredSeconds > 0.0 ? static_cast<double>(std::max(0, frameEvents - 1)) / measuredSeconds : 0.0;
            const double mediaFps = playback->fps();
            const double mediaTimeDeltaSeconds =
                mediaFps > 0.0
                    ? static_cast<double>(forwardSteps) / mediaFps
                    : 0.0;
            const double playbackRate =
                measuredSeconds > 0.0 ? mediaTimeDeltaSeconds / measuredSeconds : 0.0;
            const bool playbackRatePassed =
                reverseSteps == 0 && playbackRate >= 0.90 && playbackRate <= 1.10;
            const double expectedFrames =
                mediaFps > 0.0 ? mediaFps * (static_cast<double>(_benchmarkDurationMs) / 1000.0) : 0.0;
            const double expectedRatio =
                expectedFrames > 0.0 ? 100.0 * static_cast<double>(frameEvents) / expectedFrames : 0.0;

            PlaybackSummary summary;
            if (stats) {
                summary = stats->summary();
            }
            const qint64 renderFrames = viewport ? viewport->renderFrameCount() : 0;
            const double renderSeconds = viewport ? viewport->renderStatsSeconds() : 0.0;
            const double renderFps = viewport ? viewport->renderFps() : 0.0;
            const QJsonObject viewportDiagnostics =
                viewport ? viewport->benchmarkDiagnostics() : QJsonObject();
            // A short file can legitimately finish before the measurement timer.
            // Only count the stale time for which the playback clock was still advancing.
            const double sourceAgeMs = viewportDiagnostics.value("drawn_source_age_ms").toDouble(-1.);
            const qint64 clockAgeMs = elapsed.elapsed() - lastMs;
            const double stalledOutputMs = std::max(0., sourceAgeMs - clockAgeMs);
            const double allowedStallMs = std::max(1000., mediaFps > 0. ? 3000. / mediaFps : 1000.);
            // Clock advancement and empty repaints do not prove video output.
            // Keep this separate from the rate check so a black/stuck viewport
            // cannot pass simply because the player's clock runs on time.
            const bool videoOutputPassed = viewportDiagnostics.value(
                "drawn_source_frame_changes").toDouble() >= 2.0 &&
                sourceAgeMs >= 0. && stalledOutputMs <= allowedStallMs;
            bool screenshotSaved = false;
            {
                const QFileInfo screenshotInfo(screenshotPath);
                QDir().mkpath(screenshotInfo.absolutePath());
                const QPixmap capture = _mainWindow->grab();
                screenshotSaved = !capture.isNull() && capture.save(screenshotPath, "PNG");
            }

            QJsonArray sampleJson;
            const int stride = std::max(1, static_cast<int>(samples.size() / 240));
            for (int i = 0; i < samples.size(); i += stride) {
                QJsonObject item;
                item["t_ms"] = static_cast<double>(samples[i].tMs);
                item["frame"] = samples[i].frame;
                item["source_seconds"] = samples[i].sourceSeconds;
                sampleJson.append(item);
            }

            QJsonObject playbackStats;
            playbackStats["total_frames"] = summary.totalFrames;
            playbackStats["avg_fps"] = summary.avgFps;
            playbackStats["current_fps"] = stats ? stats->currentFps() : 0.0;
            playbackStats["min_fps"] = summary.minFps;
            playbackStats["max_fps"] = summary.maxFps;
            playbackStats["dropped_frames"] = summary.droppedFrames;
            playbackStats["drop_rate_pct"] = summary.dropRate;
            playbackStats["avg_decode_ms"] = summary.avgDecodeMs;
            playbackStats["avg_render_ms"] = summary.avgRenderMs;

            QJsonObject report;
            report["timestamp"] = QDateTime::currentDateTime().toString(Qt::ISODate);
            report["exe"] = QCoreApplication::applicationFilePath();
            report["media"] = mediaInfo.absoluteFilePath();
            report["media_name"] = mediaInfo.fileName();
            report["media_fps"] = mediaFps;
            report["total_frames"] = playback->totalFrames();
            report["warmup_ms"] = _benchmarkWarmupMs;
            report["duration_ms"] = _benchmarkDurationMs;
            report["measured_seconds"] = measuredSeconds;
            report["sample_start_wall_clock"] =
                playbackStartWall.isValid()
                    ? playbackStartWall.addMSecs(firstMs - playbackStartElapsedMs).toString(Qt::ISODateWithMs)
                    : QString();
            report["sample_end_wall_clock"] =
                playbackStartWall.isValid() && lastMs > 0
                    ? playbackStartWall.addMSecs(lastMs - playbackStartElapsedMs).toString(Qt::ISODateWithMs)
                    : playbackEndWall.toString(Qt::ISODateWithMs);
            report["first_frame"] = firstFrame;
            report["last_frame"] = lastFrame;
            report["start_timecode_seconds"] =
                mediaFps > 0.0 ? static_cast<double>(firstFrame) / mediaFps : 0.0;
            report["end_timecode_seconds"] =
                mediaFps > 0.0 ? static_cast<double>(lastFrame) / mediaFps : 0.0;
            report["media_time_delta_seconds"] = mediaTimeDeltaSeconds;
            report["wall_clock_delta_seconds"] = measuredSeconds;
            report["playbackRate"] = playbackRate;
            report["playbackRateTarget"] = 1.0;
            report["playbackRatePass"] = playbackRatePassed;
            report["videoOutputPass"] = videoOutputPassed;
            report["final_output_stall_ms"] = stalledOutputMs;
            report["allowed_final_output_stall_ms"] = allowedStallMs;
            if (seekRequested) {
                report["open_to_draw_ms"] = openToDrawMs;
                report["seek_frame"] = seekFrame;
                report["seek_to_draw_ms"] = seekToDrawMs;
            }
            report["passed"] = playbackRatePassed && videoOutputPassed && (!seekRequested || seekToDrawMs >= 0);
            report["frame_events"] = frameEvents;
            report["frame_event_fps"] = eventFps;
            report["expected_frames_at_media_fps"] = expectedFrames;
            report["expected_frame_event_ratio_pct"] = expectedRatio;
            report["forward_frame_steps"] = forwardSteps;
            report["estimated_skipped_frames"] = skippedFrames;
            report["repeated_or_stationary_events"] = repeatedOrReverseSteps;
            report["loop_wraps"] = loopWraps;
            report["unexpected_reverse_steps"] = reverseSteps;
            report["render_frames"] = static_cast<double>(renderFrames);
            report["render_seconds"] = renderSeconds;
            report["render_fps"] = renderFps;
            report["viewport_diagnostics"] = viewportDiagnostics;
            report["drawn_source_fps"] = renderSeconds > 0.0
                ? viewportDiagnostics.value("drawn_source_frame_changes").toDouble() / renderSeconds : 0.0;
            report["background_mode"] = _backgroundAutomationMode;
            report["playback_stats"] = playbackStats;
            report["tl_speed_before_forward"] = speedBeforeForward;
            report["tl_speed_after_forward"] = speedAfterForward;
            report["tl_state_at_end"] = captureSpeedState();
#if CGPLAY_HAS_TLRENDER
            if (playbackController && playbackController->player()) {
                const auto context = playbackController->player()->getContext();
                if (context) {
                    auto log = context->getLogSystem();
                    log->tick();
                    QJsonArray nativeErrors;
                    QJsonArray decoderMessages;
                    for (const auto& item : log->observeLogItems()->get()) {
                        if (item.prefix == "tl::ffmpeg::ReadVideo" &&
                            QString::fromStdString(item.message).contains("hardware decoding", Qt::CaseInsensitive))
                            decoderMessages.append(QString::fromStdString(item.message));
                        if (item.type == ftk::LogType::Error || item.type == ftk::LogType::Warning)
                            nativeErrors.append(QString::fromStdString(item.prefix + ": " + item.message));
                    }
                    report["hardware_decode_requested"] = playbackController->hardwareDecodeRequested();
                    report["decoder_messages"] = decoderMessages;
                    report["native_errors"] = nativeErrors;
                }
            }
#endif
            report["screenshot_path"] = QFileInfo(screenshotPath).absoluteFilePath();
            report["screenshot_saved"] = screenshotSaved;
            report["sample_stride"] = stride;
            report["samples"] = sampleJson;
            report["note"] =
                "Acceptance requires playbackRatePass and videoOutputPass. Distinct submitted video frames establish output, not physical screen presentation. FPS counters and empty repaints alone do not establish playback.";

            QFile out(outputPath);
            if (!out.open(QIODevice::WriteOnly | QIODevice::Text)) {
                qCritical() << "[Benchmark] Cannot write output:" << outputPath;
                exitCode = 4;
            } else {
                out.write(QJsonDocument(report).toJson(QJsonDocument::Indented));
                out.close();
                qInfo() << "[Benchmark] Saved:" << outputPath;
                qInfo() << "[Benchmark] eventFPS=" << eventFps
                        << "statsAvgFPS=" << summary.avgFps
                        << "renderFPS=" << renderFps
                        << "frames=" << frameEvents
                        << "skipped=" << skippedFrames;
                if (!report["passed"].toBool()) {
                    exitCode = 5;
                }
            }

            quit();
        });

    return exec() == 0 ? exitCode : 1;
}


int Application::_runUiCapture()
{
    QString outputPath = _captureUiOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/cgplay_ui_capture.png");
    }

    _mainWindow->resize(_captureUiWidth, _captureUiHeight);
    _mainWindow->show();

    if (_captureUiDemo) {
        _mainWindow->prepareCaptureDemoState(_captureUiMedia);
    } else if (!_captureUiMedia.isEmpty()) {
        const QFileInfo mediaInfo(_captureUiMedia);
        if (!mediaInfo.exists() || !mediaInfo.isFile()) {
            qCritical() << "[CaptureUI] Media not found:" << _captureUiMedia;
            return 2;
        }
        _mainWindow->openFile(mediaInfo.absoluteFilePath());
    }

    int exitCode = 0;
    QTimer::singleShot(_captureUiDelayMs, this, [&, outputPath] {
        const QPixmap capture = _mainWindow->grab();
        if (capture.isNull()) {
            qCritical() << "[CaptureUI] Empty screenshot";
            exitCode = 3;
            quit();
            return;
        }

        const QFileInfo outInfo(outputPath);
        QDir().mkpath(outInfo.absolutePath());
        if (!capture.save(outputPath, "PNG")) {
            qCritical() << "[CaptureUI] Cannot save screenshot:" << outputPath;
            exitCode = 4;
        } else {
            qInfo() << "[CaptureUI] Saved:" << outputPath;
        }
        // Capture mode is a short-lived automation process.  The OpenGL/tlRender
        // teardown can race the Qt event-loop shutdown after a successful grab
        // and produce an access violation even though the artifact is valid.
        // Exit immediately after flushing logs; normal interactive playback
        // never enters this path.
        fflush(nullptr);
        std::_Exit(exitCode);
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runRecoveryPromptSmoke()
{
    QString outputPath = _recoveryPromptSmokeOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/tmp_recovery_prompt_smoke.json");
    }
    const QString screenshotPath = deriveSiblingArtifactPath(outputPath, QStringLiteral(".png"));

    _mainWindow->resize(960, 540);
    _mainWindow->show();

    int exitCode = 0;
    auto* prompt = _mainWindow->createRecoverySessionPromptForSmoke();
    prompt->setAttribute(Qt::WA_DeleteOnClose, true);

    QTimer::singleShot(0, this, [prompt]() {
        prompt->open();
    });

    QTimer::singleShot(600, this, [this, prompt, outputPath, screenshotPath, &exitCode]() {
        QJsonArray buttons;
        const auto standardButtons = { QMessageBox::Yes, QMessageBox::No };
        for (const auto buttonRole : standardButtons) {
            if (auto* button = prompt->button(buttonRole)) {
                buttons.append(button->text());
            }
        }

        const QString expectedTitle = QStringLiteral("\u6062\u590d\u4f1a\u8bdd");
        const QString expectedText =
            QStringLiteral("\u68c0\u6d4b\u5230\u672a\u4fdd\u5b58\u7684\u4f1a\u8bdd\uff0c\u662f\u5426\u6062\u590d\uff1f");
        const bool titleReadable = prompt->windowTitle() == expectedTitle;
        const bool textReadable = prompt->text() == expectedText;
        const bool buttonsLocalized =
            buttons.contains(QStringLiteral("\u662f")) && buttons.contains(QStringLiteral("\u5426"));

        QPixmap capture;
        if (QScreen* screen = prompt->screen()) {
            const QRect frame = prompt->frameGeometry();
            capture = screen->grabWindow(0, frame.x(), frame.y(), frame.width(), frame.height());
        }
        if (capture.isNull()) {
            capture = prompt->grab();
        }

        bool screenshotSaved = false;
        if (!capture.isNull()) {
            const QFileInfo screenshotInfo(screenshotPath);
            QDir().mkpath(screenshotInfo.absolutePath());
            screenshotSaved = capture.save(screenshotPath, "PNG");
        }

        QJsonObject report{
            { QStringLiteral("title"), prompt->windowTitle() },
            { QStringLiteral("text"), prompt->text() },
            { QStringLiteral("buttons"), buttons },
            { QStringLiteral("screenshot"), screenshotPath },
            { QStringLiteral("screenshotSaved"), screenshotSaved },
            { QStringLiteral("titleReadable"), titleReadable },
            { QStringLiteral("textReadable"), textReadable },
            { QStringLiteral("buttonsLocalized"), buttonsLocalized },
            { QStringLiteral("summary"), QJsonObject{
                { QStringLiteral("pass"), titleReadable && textReadable && buttonsLocalized && screenshotSaved ? 1 : 0 },
                { QStringLiteral("fail"), titleReadable && textReadable && buttonsLocalized && screenshotSaved ? 0 : 1 }
            } }
        };

        const QFileInfo outInfo(outputPath);
        QDir().mkpath(outInfo.absolutePath());
        if (!writeJsonObjectFile(outputPath, report)) {
            exitCode = 4;
        } else if (!titleReadable || !textReadable || !buttonsLocalized || !screenshotSaved) {
            exitCode = 5;
        }

        prompt->done(QMessageBox::No);
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runQwenAsrProviderSmoke()
{
    const QString outputPath = _qwenAsrProviderSmokeOutput.isEmpty()
        ? QStringLiteral("tmp_qwen_asr_provider_smoke.json")
        : _qwenAsrProviderSmokeOutput;
    const QString screenshotPath = deriveSiblingArtifactPath(outputPath, QStringLiteral(".png"));
    int exitCode = 1;

    _mainWindow->resize(1500, 900);
    _mainWindow->show();
    _mainWindow->raise();

    QTimer::singleShot(0, this, [this, outputPath, screenshotPath, &exitCode]() {
        QJsonObject report = _mainWindow->runQwenAsrProviderSmokeChecks(screenshotPath);
        if (!report.contains(QStringLiteral("screenshot_path"))) {
            const QPixmap capture = _mainWindow->grab();
            if (!capture.isNull()) {
            const QFileInfo screenshotInfo(screenshotPath);
            QDir().mkpath(screenshotInfo.absolutePath());
            if (capture.save(screenshotPath, "PNG")) {
                report.insert(QStringLiteral("screenshot_path"), QFileInfo(screenshotPath).absoluteFilePath());
            }
            }
        }
        const QString mainScreenshotPath = deriveSiblingArtifactPath(outputPath, QStringLiteral(".main.png"));
        const QPixmap mainCapture = _mainWindow->grab();
        if (!mainCapture.isNull()) {
            const QFileInfo mainScreenshotInfo(mainScreenshotPath);
            QDir().mkpath(mainScreenshotInfo.absolutePath());
            if (mainCapture.save(mainScreenshotPath, "PNG")) {
                report.insert(QStringLiteral("main_screenshot_path"), QFileInfo(mainScreenshotPath).absoluteFilePath());
            }
        }
        if (!writeJsonObjectFile(outputPath, report)) {
            qWarning() << "[QwenSmoke] Failed to commit report:" << outputPath;
            exitCode = 4;
        } else {
            exitCode = report.value(QStringLiteral("pass")).toBool() ? 0 : 2;
        }
        QCoreApplication::quit();
    });

    qApp->exec();
    return exitCode;
}

int Application::_runPlayerSmokeTest()
{
    QFileInfo mediaInfo(_playerSmokeMedia);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[PlayerSmoke] Media not found:" << _playerSmokeMedia;
        return 2;
    }

    QString outputPath = _playerSmokeOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/cgplay_player_smoke.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo] {
        QJsonObject report = _mainWindow->runPlayerSmokeChecks(mediaInfo.absoluteFilePath());
        report["timestamp"] = QDateTime::currentDateTime().toString(Qt::ISODate);
        report["exe"] = QCoreApplication::applicationFilePath();
        report["media"] = mediaInfo.absoluteFilePath();
        report["runtime_snapshot"] = _captureRuntimeDump();
        int visiblePlatformWindows = 0;
        int hiddenAutomationWindows = 0;
        for (QWidget* widget : topLevelWidgets()) {
            if (!widget || !widget->isVisible()) continue;
            if (widget->testAttribute(Qt::WA_DontShowOnScreen)) {
                ++hiddenAutomationWindows;
            } else {
                ++visiblePlatformWindows;
            }
        }
        report["automation"] = QJsonObject{
            {QStringLiteral("background"), _backgroundAutomationMode},
            {QStringLiteral("visiblePlatformWindows"), visiblePlatformWindows},
            {QStringLiteral("hiddenTopLevelWindows"), hiddenAutomationWindows}
        };

        const bool hasFailures = reportHasFailures(report);
        if (hasFailures) {
            const QString runtimeDumpPath = deriveRuntimeDumpPath(
                outputPath,
                QStringLiteral("cgplay_player_smoke.runtime_dump.json"));
            if (_writeRuntimeDump(runtimeDumpPath, report.value(QStringLiteral("runtime_snapshot")).toObject())) {
                report["runtime_dump_path"] = QFileInfo(runtimeDumpPath).absoluteFilePath();
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[PlayerSmoke] Cannot write output:" << outputPath;
            exitCode = 4;
            quit();
            return;
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        const int failCount = summary.value(QStringLiteral("fail")).toInt();
        qInfo() << "[PlayerSmoke] Saved:" << outputPath
                << "PASS=" << summary.value(QStringLiteral("pass")).toInt()
                << "FAIL=" << failCount
                << "SKIP=" << summary.value(QStringLiteral("skip")).toInt()
                << "MANUAL=" << summary.value(QStringLiteral("manual")).toInt();
        exitCode = failCount > 0 ? 5 : 0;
        // Exercise the same close path users take before ending the
        // background smoke process, so media-handle release is covered by
        // the regression run rather than only by object destruction.
        _mainWindow->close();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runSubtitleGenerationSmoke()
{
    QFileInfo mediaInfo(_subtitleGenerationSmokeMedia);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[SubtitleGenerationSmoke] Media not found:" << _subtitleGenerationSmokeMedia;
        return 2;
    }

    QString outputPath = _subtitleGenerationSmokeOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/cgplay_subtitle_generation_smoke.json");
    }
    const QString screenshotPath = deriveSiblingArtifactPath(outputPath, QStringLiteral(".png"));

    const QString playbackMode = TranslationPlaybackStrategy::normalizeModeId(
        _subtitleGenerationSmokePlaybackMode);
    if (_windowSettings) {
        _windowSettings->setValue(QStringLiteral("ai/subtitles/playbackMode"), playbackMode);
    }
    setProperty("cgplay.subtitleGenerationPlaybackMode", playbackMode);
    if (_subtitleGenerationSmokeHighQualityWaitTimeoutMs > 0) {
        setProperty(
            "cgplay.subtitleHighQualityPrePlaybackWaitTimeoutMs",
            _subtitleGenerationSmokeHighQualityWaitTimeoutMs);
    }
    if (_subtitleGenerationSmokeHighQualityTargetSeconds > 0.0) {
        setProperty(
            "cgplay.subtitleHighQualityPrePlaybackTargetSeconds",
            _subtitleGenerationSmokeHighQualityTargetSeconds);
    }
    setProperty("cgplay.subtitleGenerationMock", _subtitleGenerationSmokeMock);
    setProperty("cgplay.subtitleGenerationMockOnlineWorker", _subtitleGenerationSmokeMockOnlineWorker);
    setProperty("cgplay.subtitleGenerationMockOcrWorker", _subtitleGenerationSmokeMockOcrWorker);
    setProperty("cgplay.subtitleGenerationMockRepairWorker", _subtitleGenerationSmokeMockRepairWorker);
    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, screenshotPath, mediaInfo] {
        QJsonObject report = _mainWindow->runSubtitleGenerationSmokeChecks(
            mediaInfo.absoluteFilePath(),
            outputPath,
            _subtitleGenerationSmokeMock,
            _subtitleGenerationSmokeFrame,
            _subtitleGenerationSmokeCancelAfterMs,
            _subtitleGenerationSmokePlaybackSampleDurationMs,
            _subtitleGenerationSmokePlaybackSampleIntervalMs);
        report.insert(QStringLiteral("timestamp"), QDateTime::currentDateTime().toString(Qt::ISODate));
        report.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());
        report.insert(QStringLiteral("media"), mediaInfo.absoluteFilePath());
        report.insert(QStringLiteral("mockWithoutApi"), _subtitleGenerationSmokeMock);
        report.insert(QStringLiteral("mockOnlineWorker"), _subtitleGenerationSmokeMockOnlineWorker);
        report.insert(QStringLiteral("mockOcrWorker"), _subtitleGenerationSmokeMockOcrWorker);
        report.insert(QStringLiteral("mockRepairWorker"), _subtitleGenerationSmokeMockRepairWorker);
        report.insert(QStringLiteral("cancelAfterMs"), _subtitleGenerationSmokeCancelAfterMs);
        report.insert(QStringLiteral("translationPlaybackMode"), playbackMode);
        report.insert(
            QStringLiteral("highQualityWaitTimeoutMs"),
            _subtitleGenerationSmokeHighQualityWaitTimeoutMs);
        report.insert(
            QStringLiteral("highQualityTargetSeconds"),
            _subtitleGenerationSmokeHighQualityTargetSeconds);

        const QPixmap capture = _mainWindow->grab();
        if (!capture.isNull()) {
            const QFileInfo screenshotInfo(screenshotPath);
            QDir().mkpath(screenshotInfo.absolutePath());
            if (capture.save(screenshotPath, "PNG")) {
                report.insert(QStringLiteral("screenshot_path"), QFileInfo(screenshotPath).absoluteFilePath());
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[SubtitleGenerationSmoke] Cannot write output:" << outputPath;
            exitCode = 4;
            _mainWindow->close();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
            quit();
            return;
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        const int failCount = summary.value(QStringLiteral("fail")).toInt();
        qInfo() << "[SubtitleGenerationSmoke] Saved:" << outputPath
                << "PASS=" << summary.value(QStringLiteral("pass")).toInt()
                << "FAIL=" << failCount
                << "SKIP=" << summary.value(QStringLiteral("skip")).toInt();
        exitCode = failCount > 0 ? 5 : 0;
        _mainWindow->close();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runSubtitleCacheDisplaySmoke()
{
    QFileInfo mediaInfo(_subtitleCacheDisplaySmokeMedia);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[SubtitleCacheDisplaySmoke] Media not found:" << _subtitleCacheDisplaySmokeMedia;
        return 2;
    }

    QString outputPath = _subtitleCacheDisplaySmokeOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/cgplay_subtitle_cache_display_smoke.json");
    }
    QVector<int> frames = _subtitleCacheDisplaySmokeFrames;
    if (frames.isEmpty()) {
        frames = QVector<int>{ 1315, 1534, 1638 };
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo, frames] {
        QJsonObject report = _mainWindow->runSubtitleCacheDisplaySmokeChecks(
            mediaInfo.absoluteFilePath(),
            outputPath,
            frames);
        report.insert(QStringLiteral("timestamp"), QDateTime::currentDateTime().toString(Qt::ISODate));
        report.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());
        report.insert(QStringLiteral("media"), mediaInfo.absoluteFilePath());

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[SubtitleCacheDisplaySmoke] Cannot write output:" << outputPath;
            exitCode = 4;
            _mainWindow->close();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
            std::exit(exitCode);
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        const int failCount = summary.value(QStringLiteral("fail")).toInt();
        qInfo() << "[SubtitleCacheDisplaySmoke] Saved:" << outputPath
                << "PASS=" << summary.value(QStringLiteral("pass")).toInt()
                << "FAIL=" << failCount
                << "SKIP=" << summary.value(QStringLiteral("skip")).toInt();
        exitCode = failCount > 0 ? 5 : 0;
        _mainWindow->close();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
        std::exit(exitCode);
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runSubtitleSwitchSequenceSmoke()
{
    QStringList mediaPaths;
    for (const QString& media : _subtitleSwitchSequenceSmokeMedia) {
        const QFileInfo mediaInfo(media.trimmed());
        if (!mediaInfo.exists() || !mediaInfo.isFile()) {
            qCritical() << "[SubtitleSwitchSequenceSmoke] Media not found:" << media;
            return 2;
        }
        mediaPaths.append(mediaInfo.absoluteFilePath());
    }
    if (mediaPaths.isEmpty()) {
        qCritical() << "[SubtitleSwitchSequenceSmoke] No media paths provided.";
        return 2;
    }

    QString outputPath = _subtitleSwitchSequenceSmokeOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/cgplay_subtitle_switch_sequence_smoke.json");
    }
    QVector<int> frames = _subtitleSwitchSequenceSmokeFrames;
    if (frames.isEmpty()) {
        frames = QVector<int>{ 0 };
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaPaths, frames] {
        QJsonObject report = _mainWindow->runSubtitleSwitchSequenceSmokeChecks(
            mediaPaths,
            outputPath,
            frames);
        report.insert(QStringLiteral("timestamp"), QDateTime::currentDateTime().toString(Qt::ISODate));
        report.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[SubtitleSwitchSequenceSmoke] Cannot write output:" << outputPath;
            exitCode = 4;
            _mainWindow->close();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
            std::exit(exitCode);
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        const int failCount = summary.value(QStringLiteral("fail")).toInt();
        qInfo() << "[SubtitleSwitchSequenceSmoke] Saved:" << outputPath
                << "PASS=" << summary.value(QStringLiteral("pass")).toInt()
                << "FAIL=" << failCount
                << "SKIP=" << summary.value(QStringLiteral("skip")).toInt();
        exitCode = failCount > 0 ? 5 : 0;
        _mainWindow->close();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
        std::exit(exitCode);
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runSubtitleRefinedFallbackSmoke()
{
    QFileInfo mediaInfo(_subtitleRefinedFallbackSmokeMedia);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[SubtitleRefinedFallbackSmoke] Media not found:" << _subtitleRefinedFallbackSmokeMedia;
        return 2;
    }

    QString outputPath = _subtitleRefinedFallbackSmokeOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/cgplay_subtitle_refined_fallback_smoke.json");
    }
    const QString screenshotPath = deriveSiblingArtifactPath(outputPath, QStringLiteral(".png"));

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, screenshotPath, mediaInfo] {
        QJsonObject report = _mainWindow->runSubtitleRefinedFallbackSmokeChecks(
            mediaInfo.absoluteFilePath(),
            _subtitleRefinedFallbackSmokeFrame);
        report.insert(QStringLiteral("timestamp"), QDateTime::currentDateTime().toString(Qt::ISODate));
        report.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());
        report.insert(QStringLiteral("media"), mediaInfo.absoluteFilePath());

        const QPixmap capture = _mainWindow->grab();
        if (!capture.isNull()) {
            const QFileInfo screenshotInfo(screenshotPath);
            QDir().mkpath(screenshotInfo.absolutePath());
            if (capture.save(screenshotPath, "PNG")) {
                report.insert(QStringLiteral("screenshot_path"), QFileInfo(screenshotPath).absoluteFilePath());
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[SubtitleRefinedFallbackSmoke] Cannot write output:" << outputPath;
            exitCode = 4;
            _mainWindow->close();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
            std::exit(exitCode);
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        const int failCount = summary.value(QStringLiteral("fail")).toInt();
        qInfo() << "[SubtitleRefinedFallbackSmoke] Saved:" << outputPath
                << "PASS=" << summary.value(QStringLiteral("pass")).toInt()
                << "FAIL=" << failCount
                << "SKIP=" << summary.value(QStringLiteral("skip")).toInt();
        exitCode = failCount > 0 ? 5 : 0;
        _mainWindow->close();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
        std::exit(exitCode);
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runPhase915ViewerRebuild()
{
    const QString mediaPath = !_phase915Media.isEmpty() ? _phase915Media : defaultPhase915MediaPath();
    QFileInfo mediaInfo(mediaPath);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[Phase9.15][ViewerRebuild] Media not found:" << mediaPath;
        return 2;
    }

    QString outputPath = _phase915ViewerRebuildOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/phase9_15_viewer_rebuild.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo] {
        QJsonObject report = _mainWindow->runPhase915ViewerRebuildChecks(mediaInfo.absoluteFilePath());
        report["timestamp"] = QDateTime::currentDateTime().toString(Qt::ISODate);
        report["exe"] = QCoreApplication::applicationFilePath();
        report["media"] = mediaInfo.absoluteFilePath();
        report["fallback_enabled"] = !_disablePluginFallback;
        report["runtime_snapshot"] = _captureRuntimeDump();

        const bool hasFailures = reportHasFailures(report);
        if (hasFailures) {
            const QString runtimeDumpPath = deriveRuntimeDumpPath(
                outputPath,
                QStringLiteral("phase9_15_viewer_rebuild.runtime_dump.json"));
            if (_writeRuntimeDump(runtimeDumpPath, report.value(QStringLiteral("runtime_snapshot")).toObject())) {
                report["runtime_dump_path"] = QFileInfo(runtimeDumpPath).absoluteFilePath();
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[Phase9.15][ViewerRebuild] Cannot write output:" << outputPath;
            exitCode = 4;
            quit();
            return;
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        exitCode = summary.value(QStringLiteral("fail")).toInt() > 0 ? 5 : 0;
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runPhase915PluginReload()
{
    const QString mediaPath = !_phase915Media.isEmpty() ? _phase915Media : defaultPhase915MediaPath();
    QFileInfo mediaInfo(mediaPath);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[Phase9.15][PluginReload] Media not found:" << mediaPath;
        return 2;
    }

    QString outputPath = _phase915PluginReloadOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/phase9_15_plugin_reload.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo] {
        QJsonObject report = _mainWindow->runPhase915PluginReloadChecks(mediaInfo.absoluteFilePath());
        report["timestamp"] = QDateTime::currentDateTime().toString(Qt::ISODate);
        report["exe"] = QCoreApplication::applicationFilePath();
        report["media"] = mediaInfo.absoluteFilePath();
        report["fallback_enabled"] = !_disablePluginFallback;
        report["runtime_snapshot"] = _captureRuntimeDump();

        const bool hasFailures = reportHasFailures(report);
        if (hasFailures) {
            const QString runtimeDumpPath = deriveRuntimeDumpPath(
                outputPath,
                QStringLiteral("phase9_15_plugin_reload.runtime_dump.json"));
            if (_writeRuntimeDump(runtimeDumpPath, report.value(QStringLiteral("runtime_snapshot")).toObject())) {
                report["runtime_dump_path"] = QFileInfo(runtimeDumpPath).absoluteFilePath();
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[Phase9.15][PluginReload] Cannot write output:" << outputPath;
            exitCode = 4;
            quit();
            return;
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        exitCode = summary.value(QStringLiteral("fail")).toInt() > 0 ? 5 : 0;
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runPhase915FallbackToggle()
{
    const QString mediaPath = !_phase915Media.isEmpty() ? _phase915Media : defaultPhase915MediaPath();
    QFileInfo mediaInfo(mediaPath);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[Phase9.15][FallbackToggle] Media not found:" << mediaPath;
        return 2;
    }

    QString outputPath = _phase915FallbackToggleOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/phase9_15_fallback_toggle.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo] {
        QJsonObject report = _mainWindow->runPhase915FallbackToggleChecks(mediaInfo.absoluteFilePath());
        report["timestamp"] = QDateTime::currentDateTime().toString(Qt::ISODate);
        report["exe"] = QCoreApplication::applicationFilePath();
        report["media"] = mediaInfo.absoluteFilePath();
        report["fallback_enabled"] = !_disablePluginFallback;
        report["runtime_snapshot"] = _captureRuntimeDump();

        const bool hasFailures = reportHasFailures(report);
        if (hasFailures) {
            const QString runtimeDumpPath = deriveRuntimeDumpPath(
                outputPath,
                QStringLiteral("phase9_15_fallback_toggle.runtime_dump.json"));
            if (_writeRuntimeDump(runtimeDumpPath, report.value(QStringLiteral("runtime_snapshot")).toObject())) {
                report["runtime_dump_path"] = QFileInfo(runtimeDumpPath).absoluteFilePath();
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[Phase9.15][FallbackToggle] Cannot write output:" << outputPath;
            exitCode = 4;
            quit();
            return;
        }

        const QJsonObject summary = report.value(QStringLiteral("summary")).toObject();
        exitCode = summary.value(QStringLiteral("fail")).toInt() > 0 ? 5 : 0;
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runPhase11PerformanceBaseline()
{
    const QString mediaPath = !_phase915Media.isEmpty() ? _phase915Media : defaultPhase915MediaPath();
    QFileInfo mediaInfo(mediaPath);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[Phase11][PerformanceBaseline] Media not found:" << mediaPath;
        return 2;
    }

    QString outputPath = _phase11PerformanceBaselineOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/phase11_performance_baseline.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo] {
        const QJsonObject viewerReport = _mainWindow->runPhase915ViewerRebuildChecks(mediaInfo.absoluteFilePath());
        const QJsonObject pluginReport = _mainWindow->runPhase915PluginReloadChecks(mediaInfo.absoluteFilePath());
        const QJsonObject fallbackReport = _mainWindow->runPhase915FallbackToggleChecks(mediaInfo.absoluteFilePath());
        const QJsonObject multiWindowReport = viewerReport.value(QStringLiteral("multi_window")).toObject();

        const int totalFailCount =
            viewerReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt() +
            multiWindowReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt() +
            pluginReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt() +
            fallbackReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt();

        QJsonObject baseline;
        baseline.insert(QStringLiteral("timestamp"), QDateTime::currentDateTime().toString(Qt::ISODate));
        baseline.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());
        baseline.insert(QStringLiteral("media"), mediaInfo.absoluteFilePath());
        baseline.insert(QStringLiteral("overlayDebugEnabled"), _overlayDebugMode);
        baseline.insert(QStringLiteral("viewerRebuild"), baselineScenario(viewerReport));
        baseline.insert(QStringLiteral("multiWindowSwitch"), baselineScenario(multiWindowReport));
        baseline.insert(QStringLiteral("pluginReload"), baselineScenario(pluginReport));
        baseline.insert(QStringLiteral("fallbackToggle"), baselineScenario(fallbackReport));
        baseline.insert(QStringLiteral("runtime_snapshot"), _captureRuntimeDump());
        baseline.insert(
            QStringLiteral("summary"),
            QJsonObject{
                { QStringLiteral("fail"), totalFailCount },
                { QStringLiteral("viewerRebuildFail"),
                  viewerReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt() },
                { QStringLiteral("multiWindowFail"),
                  multiWindowReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt() },
                { QStringLiteral("pluginReloadFail"),
                  pluginReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt() },
                { QStringLiteral("fallbackToggleFail"),
                  fallbackReport.value(QStringLiteral("summary")).toObject().value(QStringLiteral("fail")).toInt() }
            });

        if (totalFailCount > 0) {
            const QString runtimeDumpPath = deriveRuntimeDumpPath(
                outputPath,
                QStringLiteral("phase11_performance_baseline.runtime_dump.json"));
            if (_writeRuntimeDump(runtimeDumpPath, baseline.value(QStringLiteral("runtime_snapshot")).toObject())) {
                baseline.insert(QStringLiteral("runtime_dump_path"), QFileInfo(runtimeDumpPath).absoluteFilePath());
            }
        }

        if (!writeJsonObjectFile(outputPath, baseline)) {
            qCritical() << "[Phase11][PerformanceBaseline] Cannot write output:" << outputPath;
            exitCode = 4;
            quit();
            return;
        }

        exitCode = totalFailCount > 0 ? 5 : 0;
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runPhase14PerformanceBaseline()
{
    const QString mediaPath = defaultPhase14MediaPath(_phase14Media, _phase915Media);
    QFileInfo mediaInfo(mediaPath);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[Phase14][PerformanceBaseline] Media not found:" << mediaPath;
        return 2;
    }

    QString outputPath = _phase14PerformanceBaselineOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/phase14_performance_baseline.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo] {
        QJsonObject report = _mainWindow->runPhase14PerformanceBaselineChecks(mediaInfo.absoluteFilePath());
        report.insert(QStringLiteral("timestamp"), QDateTime::currentDateTime().toString(Qt::ISODate));
        report.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());
        report.insert(QStringLiteral("media"), mediaInfo.absoluteFilePath());
        report.insert(QStringLiteral("overlayDebugEnabled"), _overlayDebugMode);
        report.insert(QStringLiteral("fallback_enabled"), !_disablePluginFallback);
        report.insert(QStringLiteral("runtime_snapshot"), _captureRuntimeDump());

        const bool hasFailures = reportHasFailures(report);
        if (hasFailures) {
            const QString runtimeDumpPath = deriveRuntimeDumpPath(
                outputPath,
                QStringLiteral("phase14_performance_baseline.runtime_dump.json"));
            if (_writeRuntimeDump(runtimeDumpPath, report.value(QStringLiteral("runtime_snapshot")).toObject())) {
                report.insert(QStringLiteral("runtime_dump_path"), QFileInfo(runtimeDumpPath).absoluteFilePath());
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[Phase14][PerformanceBaseline] Cannot write output:" << outputPath;
            exitCode = 4;
            quit();
            return;
        }

        exitCode = hasFailures ? 5 : 0;
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}

int Application::_runPhase14Stress()
{
    const QString mediaPath = defaultPhase14MediaPath(_phase14Media, _phase915Media);
    QFileInfo mediaInfo(mediaPath);
    if (!mediaInfo.exists() || !mediaInfo.isFile()) {
        qCritical() << "[Phase14][Stress] Media not found:" << mediaPath;
        return 2;
    }

    QString outputPath = _phase14StressOutput;
    if (outputPath.isEmpty()) {
        outputPath = QDir::currentPath() + QStringLiteral("/phase14_stress_test.json");
    }

    _mainWindow->resize(1500, 840);
    _mainWindow->show();

    int exitCode = 0;
    QTimer::singleShot(0, this, [&, outputPath, mediaInfo] {
        QJsonObject report = _mainWindow->runPhase14StressChecks(
            mediaInfo.absoluteFilePath(),
            _phase14ViewerRebuildIterations,
            _phase14WindowSwitchIterations,
            _phase14PluginReloadIterations,
            _phase14FallbackToggleIterations);
        report.insert(QStringLiteral("timestamp"), QDateTime::currentDateTime().toString(Qt::ISODate));
        report.insert(QStringLiteral("exe"), QCoreApplication::applicationFilePath());
        report.insert(QStringLiteral("media"), mediaInfo.absoluteFilePath());
        report.insert(QStringLiteral("overlayDebugEnabled"), _overlayDebugMode);
        report.insert(QStringLiteral("fallback_enabled"), !_disablePluginFallback);
        report.insert(
            QStringLiteral("requestedIterations"),
            QJsonObject{
                { QStringLiteral("viewerRebuild"), _phase14ViewerRebuildIterations },
                { QStringLiteral("windowSwitch"), _phase14WindowSwitchIterations },
                { QStringLiteral("pluginReload"), _phase14PluginReloadIterations },
                { QStringLiteral("fallbackToggle"), _phase14FallbackToggleIterations }
            });
        report.insert(QStringLiteral("runtime_snapshot"), _captureRuntimeDump());

        const bool hasFailures = reportHasFailures(report);
        if (hasFailures) {
            const QString runtimeDumpPath = deriveRuntimeDumpPath(
                outputPath,
                QStringLiteral("phase14_stress_test.runtime_dump.json"));
            if (_writeRuntimeDump(runtimeDumpPath, report.value(QStringLiteral("runtime_snapshot")).toObject())) {
                report.insert(QStringLiteral("runtime_dump_path"), QFileInfo(runtimeDumpPath).absoluteFilePath());
            }
        }

        if (!writeJsonObjectFile(outputPath, report)) {
            qCritical() << "[Phase14][Stress] Cannot write output:" << outputPath;
            exitCode = 4;
            quit();
            return;
        }

        exitCode = hasFailures ? 5 : 0;
        quit();
    });

    return exec() == 0 ? exitCode : 1;
}


} // namespace cgplay
