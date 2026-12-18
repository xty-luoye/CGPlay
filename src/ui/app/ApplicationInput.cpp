#include "ApplicationInternal.h"
#include "services/recording/RecordingService.h"
#include <utility>

namespace cgplay {

void MainWindow::_restoreState()
{
    const bool restored = _p->windowSettings &&
        _p->windowSettings->contains("geometry") &&
        restoreGeometry(_p->windowSettings->value("geometry").toByteArray());
    if (!restored) {
        if (QScreen* screen = this->screen()) {
            const QRect available = screen->availableGeometry();
            const int width = std::clamp(static_cast<int>(available.width() * 0.76), 1120, 1560);
            const int height = std::clamp(static_cast<int>(available.height() * 0.78), 680, 980);
            resize(width, height);
            const int x = available.x() + (available.width() - width) / 2;
            const int y = available.y() + (available.height() - height) / 2;
            move(x, y);
        } else {
            resize(1360, 820);
        }
    }

    _p->windowStateRestored = false;
    if (_p->windowSettings && _p->windowSettings->contains("windowState")) {
        // The previous build persisted a floating Codex/settings topology.
        // Do not restore that legacy blob; the splitter/workspace JSON below
        // is the authoritative layout for the current player.
        _p->windowSettings->remove(QStringLiteral("windowState"));
        _p->windowSettings->sync();
        _p->windowStateRestored = false;
    }
    // A saved layout must not open an AI workspace on the next launch.
    if (_p->aiDock) {
        _p->aiDock->hide();
    }
    if (_p->windowSettings) {
        _p->windowSettings->setValue(QStringLiteral("ai/workspaceVisible"), false);
        _p->windowSettings->setValue(QStringLiteral("codex/workspaceVisible"), false);
    }
    if (_p->windowSettings) {
        _p->leftVisible = _p->windowSettings
            ->value(QStringLiteral("layout/leftPanelVisible"), true).toBool();
        _p->rightVisible = _p->windowSettings
            ->value(QStringLiteral("layout/rightPanelVisible"), true).toBool();
    }
    if (_p->windowSettings) {
        _p->translationPlaybackMode = TranslationPlaybackStrategy::normalizeModeId(
            _p->windowSettings->value(
                QStringLiteral("ai/subtitles/playbackMode"),
                _p->translationPlaybackMode).toString());
        if (_p->playbackBar) {
            _p->playbackBar->setTranslationMode(_p->translationPlaybackMode);
        }
        _setTranslationStripVisible(false, false);
    }

    // Keep the default审片 layout deterministic after an invalid/legacy state:
    // playlist left, review panel right, viewer in the center. AI docks remain
    // closed until the user opens them in the current session.
    if (!_p->windowStateRestored) {
        if (_p->aiDock) {
            _p->aiDock->setFloating(false);
            _p->aiDock->hide();
        }
        if (_p->horzSplitter) _applyAdaptiveSidePanelLayout(true);
    }

    if (width() < 1120 || height() < 680) {
        resize(1360, 820);
    }
}

void MainWindow::_saveState()
{
    if (_p->windowSettings) {
        _p->windowSettings->setValue("geometry", saveGeometry());
        // Do not persist Qt's opaque dock blob.  It can retain removed or
        // floating Codex/settings widgets across layout versions; workspace
        // JSON and the explicit splitter keys are the stable persistence API.
        _p->windowSettings->remove(QStringLiteral("windowState"));
        _p->windowSettings->setValue(QStringLiteral("layout/leftPanelVisible"), _p->leftVisible);
        _p->windowSettings->setValue(QStringLiteral("layout/rightPanelVisible"), _p->rightVisible);
        if (_p->horzSplitter) {
            QVariantList sizes;
            auto values = _p->horzSplitter->sizes();
            if (_p->topBar && _p->topBar->focusButton()->isChecked() && values.size() >= 3) {
                values[1] = _p->leftVisible ? _p->lastLeftPanelWidth : 0;
                if (values.size() > 3) values[3] = _p->rightVisible ? _p->lastRightPanelWidth : 0;
                values[2] = qMax(260, _p->horzSplitter->width() - values[1] - values.value(3));
            }
            for (const int size : values) sizes.push_back(size);
            _p->windowSettings->setValue(QStringLiteral("layout/customSideWidths"), _p->sideWidthsCustom);
            _p->windowSettings->setValue(QStringLiteral("layout/sidePanelSizes"), sizes);
        }
        if (_p->aiDock) {
            _p->windowSettings->setValue(QStringLiteral("ai/workspaceVisible"), _p->aiDock->isVisible());
        }
        _p->windowSettings->setValue(
            QStringLiteral("ai/subtitles/playbackMode"),
            TranslationPlaybackStrategy::normalizeModeId(_p->translationPlaybackMode));
        _p->windowSettings->sync();
    }
}

bool MainWindow::_confirmSessionChange()
{
    if (auto* session = dynamic_cast<SessionManager*>(_p->sessionMgr)) session->finishPendingSave();
    if (!_p->sessionMgr || !_p->sessionMgr->hasUnsavedChanges() ||
        qApp->property("cgplay.automationBackground").toBool() || qApp->property("cgplay.benchmarkMode").toBool())
        return true;
    if (auto* app = qobject_cast<Application*>(qApp); app && app->isAutomationMode()) return true;
    const auto choice = QMessageBox::question(this, tr("未保存更改"), tr("保存当前会话的更改吗？"),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    return choice == QMessageBox::Discard || (choice == QMessageBox::Save && _p->sessionMgr->save());
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    // Consume the request before any modal callback can re-enter. Only a
    // specific outstanding subtitle watcher may carry it to a retry.
    const auto installer = std::exchange(_p->installOnClose, {});
    if (_deferCloseForRecording()) { event->ignore(); return; }
    if ((_p->subtitleSession.state().subtitleGenerationBusy || installer) && RecordingService::hasActiveSessions()) {
        if (statusBar()) statusBar()->showMessage(
            QStringLiteral("其他窗口仍在录屏或保存录像，请先停止并保存后再退出。"), 6000);
        event->ignore();
        return;
    }
    if (_p->subtitleSession.state().subtitleGenerationBusy) {
        _p->subtitleSession.cancelTasks();
        if (auto* watcher = _p->subtitleSession.state().subtitleGenerationWatcher.data()) {
            _p->installOnClose = installer;
            connect(watcher, &QFutureWatcherBase::finished, this, &QWidget::close,
                    Qt::ConnectionType(Qt::QueuedConnection | Qt::UniqueConnection));
        }
        if (statusBar()) statusBar()->showMessage(QStringLiteral("正在取消后台字幕任务，完成后关闭。"));
        event->ignore();
        return;
    }
    if (!_confirmSessionChange()) { event->ignore(); return; }
    if (installer) {
        // Saving may have opened a second modal dialog. Check every recorder
        // again before committing the update, including other player windows.
        if (RecordingService::hasActiveSessions()) {
            QMessageBox::information(this, QStringLiteral("请先保存录屏"),
                QStringLiteral("还有窗口正在录屏或保存录像。请先停止录屏并等待保存完成，再安装已下载的更新。"));
            event->ignore();
            return;
        }
        QString error;
        if (!UpdateService::launchInstaller(*installer, &error)) {
            QMessageBox::warning(this, QStringLiteral("启动安装失败"), error);
            event->ignore();
            return;
        }
    }
    _p->updateClosing = true;
    if (_p->updateCheckState) {
        _p->updateCheckState->cancelled.store(true);
    }
    if (_p->updateDownloadState) {
        _p->updateDownloadState->cancelled.store(true);
    }
    _p->subtitleSession.cancelTasks();
    // Close the active media while the main window and its services are
    // still alive.  This releases tlRender and cancels timeline thumbnails
    // even when another window or a background task keeps the process alive.
    if (_p->sessionMgr) {
        _p->sessionMgr->disableAutoSave();
        _p->sessionMgr->clearRecovery();
    }
    _closeCurrentMedia();
    if (_p->fullscreen) _p->fullscreen->shutdown();
    _saveState();
    event->accept();
    if (installer) QTimer::singleShot(0, [] { QCoreApplication::quit(); });
}
void MainWindow::dragEnterEvent(QDragEnterEvent* event) { if (event->mimeData()->hasUrls()) event->acceptProposedAction(); }
void MainWindow::dropEvent(QDropEvent* event) { const auto u = event->mimeData()->urls(); if (!u.isEmpty()) openFile(u.first().toLocalFile()); }

bool MainWindow::eventFilter(QObject* obj, QEvent* event)
{
    constexpr int kSidePanelHitRadius = 6;
    constexpr int kMinimumViewerWidth = 360;

    auto clearSidePanelCursor = [this]() {
        if (_p->sidePanelCursorWidget) {
            _p->sidePanelCursorWidget->unsetCursor();
            _p->sidePanelCursorWidget = nullptr;
        }
    };

    const auto finishSettingsScrollDrag = [this]() {
        if (!_p->settingsScrollDragging) return;
        const QPointer<QWidget> grabWidget = _p->settingsDragGrabWidget;
        _p->settingsScrollDragging = false;
        _p->settingsDragScrollArea.clear();
        _p->settingsDragGrabWidget.clear();
        if (grabWidget) {
            if (QWidget::mouseGrabber() == grabWidget) {
                grabWidget->releaseMouse();
            }
            grabWidget->unsetCursor();
        }
    };

    const auto finishSidePanelDrag = [this]() {
        if (!_p->sidePanelDragging) return;
        _p->sidePanelDragging = false;
        _p->sidePanelDragBoundary = 0;
        _p->sidePanelDragStartSizes.clear();
        if (QWidget::mouseGrabber() == this) releaseMouse();
        if (_p->sidePanelDragOverrideCursor) {
            QApplication::restoreOverrideCursor();
            _p->sidePanelDragOverrideCursor = false;
        }
    };

    if (event->type() == QEvent::WindowDeactivate ||
        event->type() == QEvent::Hide ||
        event->type() == QEvent::UngrabMouse) {
        finishSettingsScrollDrag();
        finishSidePanelDrag();
        clearSidePanelCursor();
    }

    auto boundaryAt = [this](const QPoint& globalPos) {
        if (isFullScreen() || !_p->horzSplitter || !_p->playlist || !_p->centerSplitter) {
            return 0;
        }

        const QRect splitterRect(
            _p->horzSplitter->mapToGlobal(QPoint(0, 0)),
            _p->horzSplitter->size());
        if (!splitterRect.adjusted(-kSidePanelHitRadius, 0, kSidePanelHitRadius, 0)
                 .contains(globalPos)) {
            return 0;
        }

        {
            const int boundaryX = (_p->leftVisible && _p->playlist->isVisible())
                ? _p->playlist->mapToGlobal(QPoint(_p->playlist->width(), 0)).x()
                : _p->viewerShell->mapToGlobal(QPoint(0, 0)).x();
            if (std::abs(globalPos.x() - boundaryX) <= kSidePanelHitRadius) {
                return 1;
            }
        }

        if (_p->reviewPanel) {
            const int boundaryX = (_p->rightVisible && _p->reviewPanel->isVisible())
                ? _p->reviewPanel->mapToGlobal(QPoint(0, 0)).x()
                : _p->viewerShell->mapToGlobal(
                      QPoint(_p->viewerShell->width(), 0)).x();
            if (std::abs(globalPos.x() - boundaryX) <= kSidePanelHitRadius) {
                return 2;
            }
        }
        return 0;
    };

    auto* eventWidget = qobject_cast<QWidget*>(obj);
    const bool eventBelongsToSettings =
        eventWidget && _p->settingsDialog &&
        eventWidget->window() == _p->settingsDialog.data();
    const auto settingsScrollAt = [this](const QPoint& globalPos) -> QScrollArea* {
        if (!_p->settingsDialog) return nullptr;
        for (auto* scroll : _p->settingsDialog->findChildren<QScrollArea*>()) {
            if (!scroll || !scroll->isVisible() || !scroll->verticalScrollBar()) continue;
            const QRect globalRect(scroll->mapToGlobal(QPoint(0, 0)), scroll->size());
            if (globalRect.contains(globalPos)) return scroll;
        }
        return nullptr;
    };
    const auto settingsScrollForWidget = [&settingsScrollAt](QWidget* widget, const QPoint& globalPos) -> QScrollArea* {
        for (QWidget* current = widget; current; current = current->parentWidget()) {
            if (auto* scroll = qobject_cast<QScrollArea*>(current)) return scroll;
        }
        return settingsScrollAt(globalPos);
    };

    if (eventBelongsToSettings && event->type() == QEvent::Wheel) {
        auto* wheel = static_cast<QWheelEvent*>(event);
        if (auto* scroll = settingsScrollForWidget(eventWidget, wheel->globalPosition().toPoint())) {
            const int pixelDelta = wheel->pixelDelta().y();
            const int angleDelta = wheel->angleDelta().y();
            int delta = pixelDelta != 0 ? pixelDelta : qRound(angleDelta * 0.5);
            if (delta == 0 && angleDelta != 0) delta = angleDelta > 0 ? 1 : -1;
            if (wheel->inverted()) delta = -delta;
            if (delta != 0) {
                auto* bar = scroll->verticalScrollBar();
                bar->setValue(bar->value() - delta);
                wheel->accept();
                return true;
            }
        }
    }

    if (eventBelongsToSettings &&
        (event->type() == QEvent::MouseButtonPress ||
         event->type() == QEvent::MouseMove ||
         event->type() == QEvent::MouseButtonRelease)) {
        auto* mouse = static_cast<QMouseEvent*>(event);
        if (event->type() == QEvent::MouseButtonPress &&
            mouse->button() == Qt::MiddleButton && !_p->settingsScrollDragging) {
            if (auto* scroll = settingsScrollForWidget(eventWidget, mouse->globalPosition().toPoint())) {
                _p->settingsScrollDragging = true;
                _p->settingsDragScrollArea = scroll;
                _p->settingsDragGrabWidget = scroll->viewport();
                _p->settingsScrollStartGlobalY = mouse->globalPosition().toPoint().y();
                _p->settingsScrollStartValue = scroll->verticalScrollBar()->value();
                _p->settingsDragGrabWidget->grabMouse();
                _p->settingsDragGrabWidget->setCursor(Qt::ClosedHandCursor);
                mouse->accept();
                return true;
            }
        }
        if (event->type() == QEvent::MouseMove && _p->settingsScrollDragging) {
            if (_p->settingsDragScrollArea && _p->settingsDragScrollArea->verticalScrollBar()) {
                const int deltaY = mouse->globalPosition().toPoint().y() - _p->settingsScrollStartGlobalY;
                _p->settingsDragScrollArea->verticalScrollBar()->setValue(
                    _p->settingsScrollStartValue - deltaY);
            }
            mouse->accept();
            return true;
        }
        if (event->type() == QEvent::MouseButtonRelease &&
            mouse->button() == Qt::MiddleButton && _p->settingsScrollDragging) {
            finishSettingsScrollDrag();
            mouse->accept();
            return true;
        }
    }

    // Settings child widgets own their ordinary left-button/key interaction.
    // Passing those events through QMainWindow's filter path made sliders
    // lose drag sequences while the settings dialog was active.
    if (eventBelongsToSettings) return false;

    const bool eventBelongsToMainWindow = eventWidget && eventWidget->window() == this;

    if (false && eventBelongsToMainWindow && (event->type() == QEvent::MouseButtonPress ||
        event->type() == QEvent::MouseMove ||
        event->type() == QEvent::MouseButtonRelease)) {
        auto* mouseEvent = static_cast<QMouseEvent*>(event);
        const QPoint globalPos = mouseEvent->globalPosition().toPoint();

        if (event->type() == QEvent::MouseButtonPress &&
            mouseEvent->button() == Qt::LeftButton && !_p->sidePanelDragging) {
            const int boundary = boundaryAt(globalPos);
            if (boundary != 0) {
                _p->sidePanelDragging = true;
                _p->sidePanelDragBoundary = boundary;
                _p->sidePanelDragStartGlobalX = globalPos.x();
                _p->sidePanelDragStartSizes = _p->horzSplitter->sizes();
                if (boundary == 1 && !_p->playlist->isVisible()) {
                    _p->playlist->show();
                    _p->horzSplitter->setSizes(_p->sidePanelDragStartSizes);
                } else if (boundary == 2 && _p->reviewPanel && !_p->reviewPanel->isVisible()) {
                    _p->reviewPanel->show();
                    _p->horzSplitter->setSizes(_p->sidePanelDragStartSizes);
                }
                clearSidePanelCursor();
                grabMouse();
                QApplication::setOverrideCursor(Qt::SplitHCursor);
                _p->sidePanelDragOverrideCursor = true;
                return true;
            }
        }

        if (event->type() == QEvent::MouseMove && _p->sidePanelDragging) {
            QList<int> sizes = _p->sidePanelDragStartSizes;
            if (sizes.size() == _p->horzSplitter->count() && sizes.size() >= 3) {
                const int delta = globalPos.x() - _p->sidePanelDragStartGlobalX;
                const int centerIndex = 2;
                if (_p->sidePanelDragBoundary == 1) {
                    const int leftIndex = 1;
                    const int available = sizes[leftIndex] + sizes[centerIndex];
                    const int maximum = std::max(0, std::min(
                        _p->playlist->maximumWidth(),
                        available - kMinimumViewerWidth));
                    if (maximum > 0) {
                        const int requested = sizes[leftIndex] + delta;
                        const int width = std::clamp(requested, 0, maximum);
                        sizes[centerIndex] = available - width;
                        sizes[leftIndex] = width;
                    }
                } else if (_p->sidePanelDragBoundary == 2 && _p->reviewPanel) {
                    const int rightIndex = sizes.size() - 1;
                    const int available = sizes[centerIndex] + sizes[rightIndex];
                    const int maximum = std::max(0, std::min(
                        _p->reviewPanel->maximumWidth(),
                        available - kMinimumViewerWidth));
                    if (maximum > 0) {
                        const int requested = sizes[rightIndex] - delta;
                        const int width = std::clamp(requested, 0, maximum);
                        sizes[centerIndex] = available - width;
                        sizes[rightIndex] = width;
                    }
                }
                _p->horzSplitter->setSizes(sizes);
            }
            return true;
        }

        if (event->type() == QEvent::MouseButtonRelease && _p->sidePanelDragging) {
            const int releasedBoundary = _p->sidePanelDragBoundary;
            const QList<int> releasedSizes = _p->horzSplitter->sizes();
            _p->sidePanelDragging = false;
            _p->sidePanelDragBoundary = 0;
            _p->sidePanelDragStartSizes.clear();
            releaseMouse();
            if (_p->sidePanelDragOverrideCursor) {
                QApplication::restoreOverrideCursor();
                _p->sidePanelDragOverrideCursor = false;
            }
            if (releasedBoundary == 1 && releasedSizes.size() > 2) {
                _p->leftVisible = releasedSizes[1] > 0;
                if (_p->leftVisible) _p->lastLeftPanelWidth = releasedSizes[1];
                _p->playlist->setVisible(_p->leftVisible);
                if (_p->leftPanelAction) {
                    const QSignalBlocker blocker(_p->leftPanelAction);
                    _p->leftPanelAction->setChecked(_p->leftVisible);
                }
            } else if (releasedBoundary == 2 && _p->reviewPanel && releasedSizes.size() > 3) {
                _p->rightVisible = releasedSizes.constLast() > 0;
                if (_p->rightVisible) _p->lastRightPanelWidth = releasedSizes.constLast();
                _p->reviewPanel->setVisible(_p->rightVisible);
                if (_p->rightPanelAction) {
                    const QSignalBlocker blocker(_p->rightPanelAction);
                    _p->rightPanelAction->setChecked(_p->rightVisible);
                }
            }
            if (_p->windowSettings && _p->horzSplitter) {
                QVariantList sizes;
                for (const int size : _p->horzSplitter->sizes()) {
                    sizes.push_back(size);
                }
                _p->windowSettings->setValue(QStringLiteral("layout/sidePanelSizes"), sizes);
                _p->windowSettings->setValue(QStringLiteral("layout/leftPanelVisible"), _p->leftVisible);
                _p->windowSettings->setValue(QStringLiteral("layout/rightPanelVisible"), _p->rightVisible);
                _p->windowSettings->sync();
            }
            return true;
        }

        if (event->type() == QEvent::MouseMove && !_p->sidePanelDragging) {
            auto* widget = qobject_cast<QWidget*>(obj);
            const bool nearBoundary = boundaryAt(globalPos) != 0;
            if (nearBoundary && widget) {
                if (_p->sidePanelCursorWidget != widget) {
                    clearSidePanelCursor();
                    widget->setCursor(Qt::SplitHCursor);
                    _p->sidePanelCursorWidget = widget;
                }
            } else {
                clearSidePanelCursor();
            }
        }
    } else if (event->type() == QEvent::Leave && obj == _p->sidePanelCursorWidget) {
        clearSidePanelCursor();
    }

    const bool fullscreenActive = _p->fullscreen->state().fullscreenActive || isFullScreen();
    if (fullscreenActive && event->type() == QEvent::Resize && _p->viewer && obj == _p->viewer->viewport())
        _layoutFullScreenOverlay();
    if (eventBelongsToMainWindow &&
        (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress ||
         event->type() == QEvent::KeyRelease)) {
        auto* key = static_cast<QKeyEvent*>(event);
        // Reserve transport keys before buttons and item views consume them.
        // Text editors, popups and other player windows retain their input.
        // Ignored editor navigation can bubble to a parent widget. Preserve
        // the window's focused editor throughout that propagation as well.
        const bool editing = isTextInputFocusWidget(eventWidget) || isTextInputFocusWidget(focusWidget());
        if (!editing && !QApplication::activePopupWidget()) {
            Qt::KeyboardModifiers modifiers = key->modifiers();
            if (key->key() == Qt::Key_Plus) modifiers &= ~Qt::ShiftModifier;
            const QKeySequence pressed(QKeyCombination(modifiers, Qt::Key(key->key())));
            for (const auto& descriptor : _p->commandDescriptors) {
                const bool navigationCommand = descriptor.id == QStringLiteral("playback.previousFrame") ||
                    descriptor.id == QStringLiteral("playback.nextFrame") ||
                    descriptor.id == QStringLiteral("playback.seekBackward10") ||
                    descriptor.id == QStringLiteral("playback.seekForward10");
                const bool volumeCommand = descriptor.id == QStringLiteral("audio.volumeUp") ||
                    descriptor.id == QStringLiteral("audio.volumeDown");
                if (!descriptor.id.startsWith(QStringLiteral("playback.")) && !volumeCommand) continue;
                if (!descriptor.shortcut.trimmed().isEmpty() &&
                    QKeySequence(descriptor.shortcut).matches(pressed) == QKeySequence::ExactMatch) {
                    if (event->type() == QEvent::KeyPress &&
                        (!key->isAutoRepeat() || navigationCommand || volumeCommand)) {
                        _executeCommandId(descriptor.id);
                        if (fullscreenActive) _showFullScreenChromeTemporarily();
                    }
                    key->accept();
                    return true;
                }
            }
        }
    }
    if (eventBelongsToMainWindow &&
        (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)) {
        auto* keyEvent = static_cast<QKeyEvent*>(event);
        const bool exitsFullscreen = fullscreenActive && keyEvent->key() == Qt::Key_Escape &&
            keyEvent->modifiers() == Qt::NoModifier;
        const bool textInputKey = isTextInputFocusWidget(eventWidget) &&
            (keyEvent->modifiers() == Qt::NoModifier || keyEvent->modifiers() == Qt::ShiftModifier) &&
            (!keyEvent->text().isEmpty() || keyEvent->key() == Qt::Key_Delete || keyEvent->key() == Qt::Key_Backspace);
        bool togglesFullscreen = false;
        if (!textInputKey) {
            const QKeySequence pressed(QKeyCombination(keyEvent->modifiers(), Qt::Key(keyEvent->key())));
            for (const auto& descriptor : _p->commandDescriptors) {
                if (descriptor.id != QStringLiteral("view.fullscreen")) continue;
                togglesFullscreen = !descriptor.shortcut.trimmed().isEmpty() &&
                    QKeySequence(descriptor.shortcut).matches(pressed) == QKeySequence::ExactMatch;
                break;
            }
        }
        if (exitsFullscreen || togglesFullscreen) {
            // Reserve the key before QAction dispatch, including on native
            // viewer children. Other windows retain their own Escape behavior.
            if (event->type() == QEvent::KeyPress && !keyEvent->isAutoRepeat()) {
                _toggleFullScreen();
            }
            keyEvent->accept();
            return true;
        }
    }
    if (fullscreenActive && eventBelongsToMainWindow) {
        switch (event->type()) {
        case QEvent::MouseMove:
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::Wheel:
        case QEvent::KeyPress:
            _showFullScreenChromeTemporarily();
            break;
        default:
            break;
        }
    }
    const bool eventBelongsToViewer = eventWidget && _p->viewer &&
        (eventWidget == _p->viewer || _p->viewer->isAncestorOf(eventWidget));
    if (eventBelongsToViewer && event->type() == QEvent::Wheel && _p->userSettings && _p->playbackCtrl) {
        const QString binding = _p->userSettings->value(QStringLiteral("input/mouseWheel"), QStringLiteral("zoom")).toString();
        auto* wheel = static_cast<QWheelEvent*>(event);
        int delta = wheel->angleDelta().y();
        if (delta == 0) delta = wheel->pixelDelta().y();
        if (wheel->inverted()) delta = -delta;
        if (binding == QStringLiteral("none")) {
            wheel->accept();
            return true;
        }
        if (binding == QStringLiteral("frames")) {
            if (delta > 0) _p->playbackCtrl->nextFrame();
            else if (delta < 0) _p->playbackCtrl->prevFrame();
            wheel->accept();
            return true;
        }
        if (binding == QStringLiteral("volume")) {
            if (delta != 0) {
                const float volume = qBound(0.0f, _p->playbackCtrl->getVolume() + (delta > 0 ? 0.05f : -0.05f), 1.0f);
                _p->playbackCtrl->setVolume(volume);
            }
            wheel->accept();
            return true;
        }
    }
    return QMainWindow::eventFilter(obj, event);
}

bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
#ifdef Q_OS_WIN
    Q_UNUSED(eventType);
    if (!message || !result) {
        return QMainWindow::nativeEvent(eventType, message, result);
    }

    MSG* msg = static_cast<MSG*>(message);
    if (msg->message == WM_XBUTTONDOWN && _p->inputBindings) {
        const QString gesture = GET_XBUTTON_WPARAM(msg->wParam) == XBUTTON1
            ? QStringLiteral("Mouse4") : QStringLiteral("Mouse5");
        const QString command = _p->inputBindings->commandFor(InputBindingStore::Device::Mouse, gesture);
        if (!command.isEmpty()) {
            const bool handled = _executeCommandId(command);
            if (handled) {
                *result = 0;
                return true;
            }
        }
    }
    if (msg->message == WM_NCHITTEST && !isMaximized() && !isFullScreen()) {
        constexpr LONG kResizeBorder = 8;
        const RECT winRect = [] (HWND hwnd) {
            RECT rect{};
            GetWindowRect(hwnd, &rect);
            return rect;
        }(msg->hwnd);

        const long x = static_cast<short>(LOWORD(msg->lParam));
        const long y = static_cast<short>(HIWORD(msg->lParam));

        const bool resizeLeft = x >= winRect.left && x < winRect.left + kResizeBorder;
        const bool resizeRight = x <= winRect.right && x > winRect.right - kResizeBorder;
        const bool resizeTop = y >= winRect.top && y < winRect.top + kResizeBorder;
        const bool resizeBottom = y <= winRect.bottom && y > winRect.bottom - kResizeBorder;

        if (resizeTop && resizeLeft) { *result = HTTOPLEFT; return true; }
        if (resizeTop && resizeRight) { *result = HTTOPRIGHT; return true; }
        if (resizeBottom && resizeLeft) { *result = HTBOTTOMLEFT; return true; }
        if (resizeBottom && resizeRight) { *result = HTBOTTOMRIGHT; return true; }
        if (resizeLeft) { *result = HTLEFT; return true; }
        if (resizeRight) { *result = HTRIGHT; return true; }
        if (resizeTop) { *result = HTTOP; return true; }
        if (resizeBottom) { *result = HTBOTTOM; return true; }
    }
#endif
    return QMainWindow::nativeEvent(eventType, message, result);
}

void MainWindow::keyPressEvent(QKeyEvent* event)
{
    const Qt::KeyboardModifiers mods = event->modifiers();
    const bool textInputFocused = isTextInputFocusWidget(focusWidget());
    if (QApplication::activePopupWidget() ||
        (textInputFocused && (mods == Qt::NoModifier || mods == Qt::ShiftModifier))) {
        QMainWindow::keyPressEvent(event);
        return;
    }

    if (event->key() == Qt::Key_Escape) {
        if (isFullScreen()) { _toggleFullScreen(); return; }
        if (_p->topBar && _p->topBar->focusButton()->isChecked()) {
            _p->topBar->focusButton()->setChecked(false);
            return;
        }
        if (auto* annotationService = resolveAnnotationService(_p->annotationService, _annoMgr.get())) {
            annotationService->setTool(AnnotationToolbar::Select);
        }
        if (_p->compareBar) _p->compareBar->setCompareMode(0);
        return;
    }

    Qt::KeyboardModifiers shortcutModifiers = mods;
    if (event->key() == Qt::Key_Plus) shortcutModifiers &= ~Qt::ShiftModifier;
    const QKeySequence pressed(QKeyCombination(shortcutModifiers, Qt::Key(event->key())));
    for (const auto& descriptor : _p->commandDescriptors) {
        if (descriptor.shortcut.trimmed().isEmpty()) continue;
        if (QKeySequence(descriptor.shortcut).matches(pressed) != QKeySequence::ExactMatch) continue;
        if (_executeCommandId(descriptor.id)) {
            event->accept();
            return;
        }
    }
    if (event->key()==Qt::Key_Slash && mods==Qt::NoModifier && !isFullScreen() && _p->playlist) {
        if (_p->topBar->focusButton()->isChecked()) _p->topBar->focusButton()->setChecked(false);
        if (_p->leftPanelAction) _p->leftPanelAction->setChecked(true);
        _p->activeSidePanel=1;
        _applyAdaptiveSidePanelLayout(true);
        if (auto* search=_p->playlist->findChild<QLineEdit*>(QStringLiteral("PlaylistSearch"))) {
            search->setFocus();
            search->selectAll();
            event->accept();
            return;
        }
    }
    QMainWindow::keyPressEvent(event);
}

} // namespace cgplay
