#include "ApplicationInternal.h"
#include "common/jobs/JobSystem.h"
#include "playback/api/Timecode.h"

#include <QAbstractProxyModel>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QEventLoop>
#include <QImage>
#include <QLineEdit>
#include <QPushButton>
#include <QListView>
#include <QMenu>
#include <QMimeData>
#include <QUrl>
#include <cmath>
#include <limits>
#if CGPLAY_HAS_TLRENDER
#include <tlRender/Timeline/Player.h>
#include <tlRender/Timeline/Timeline.h>
#endif
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace cgplay {
namespace {

void settlePlaybackInteraction(int milliseconds = 100)
{
    QEventLoop loop;
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec();
}

void playbackInteractionKey(QWidget* target, int key,
                            Qt::KeyboardModifiers modifiers = Qt::NoModifier,
                            bool repeat = false)
{
    if (!target) return;
    const QString text = key == Qt::Key_Space ? QStringLiteral(" ") : QString();
    QKeyEvent overrideEvent(QEvent::ShortcutOverride, key, modifiers, text);
    QApplication::sendEvent(target, &overrideEvent);
    QKeyEvent press(QEvent::KeyPress, key, modifiers, text, repeat);
    QApplication::sendEvent(target, &press);
    QKeyEvent release(QEvent::KeyRelease, key, modifiers, text);
    QApplication::sendEvent(target, &release);
}

class PlaybackInteractionKeySink : public QWidget
{
public:
    using QWidget::QWidget;
    int keyCount = 0;
protected:
    void keyPressEvent(QKeyEvent* event) override { ++keyCount; event->accept(); }
};

} // namespace

QJsonArray MainWindow::_runPlaybackInteractionSmokeChecks(const QString& mediaPath)
{
    QJsonArray results;
    const auto add = [&](const QString& name, bool passed, QJsonObject details = {}) {
        int nativeVisibleWindows = 0;
#ifdef Q_OS_WIN
        EnumWindows([](HWND window, LPARAM data) -> BOOL {
            DWORD processId = 0;
            GetWindowThreadProcessId(window, &processId);
            if (processId == GetCurrentProcessId() && IsWindowVisible(window))
                ++*reinterpret_cast<int*>(data);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&nativeVisibleWindows));
#endif
        const bool background = qApp->property("cgplay.automationBackground").toBool();
        details.insert("background", background);
        details.insert("nativeVisibleWindows", nativeVisibleWindows);
        results.append(QJsonObject{{"name", name},
            {"status", passed && background && nativeVisibleWindows == 0 ? "PASS" : "FAIL"},
            {"message", "Playback keyboard, navigation, display and drop regression"}, {"details", details}});
    };
    results.append(_runMediaOpenSmokeCheck(mediaPath));
    auto* playback = _p->playbackCtrl.get();
    auto* bar = _p->playbackBar;
    auto* timeline = _p->timeline;
    auto* viewer = _p->viewer.data();
    if (!playback || !playback->isValid() || !bar || !bar->playBtn() || !_p->topBar || !timeline || !viewer) {
        add("Playback interaction ready", false);
        return results;
    }
    auto* initialFocus = focusWidget();
    add("Opened media focuses viewer", initialFocus &&
        (initialFocus == viewer || viewer->isAncestorOf(initialFocus)),
        {{"focusedWidget", initialFocus ? initialFocus->objectName() : QString()},
         {"focusedClass", initialFocus ? QString::fromLatin1(initialFocus->metaObject()->className()) : QString()}});
    const bool savedNavigationSeconds = bar->navigationInSeconds();
    const int savedNavigationAmount = bar->navigationStepAmount();
    const bool savedDisplaySeconds = bar->displaySeconds();
    const float savedVolume = playback->getVolume();
    const bool savedMute = playback->isMuted();
    const int savedLoop = playback->loopMode();
    const double savedSpeed = playback->speedMultiplier();
    const auto sourceFrame = [&]() {
#if CGPLAY_HAS_TLRENDER
        if (const auto player = playback->player()) {
            const double fps = playback->fps();
            return qRound(player->getCurrentTime().value_rescaled_to(fps) -
                player->getTimeRange().start_time().value_rescaled_to(fps));
        }
#endif
        return playback->currentFrame();
    };
    playback->setMute(true);
    playback->clearInOutPoints();
    playback->setLoop(0);

    auto* playlistView = _p->playlist->findChild<QListView*>();
    auto* transport = bar->playBtn();
    const QString evidence = qEnvironmentVariable("CGPLAY_SMOKE_EVIDENCE_DIR");
    auto* title = _p->topBar;
    const QFileInfo initialFile(mediaPath);
    auto* bitrate = statusBar()->findChild<QLabel*>(QStringLiteral("ReviewBitrate"));
    const auto bitrateLabel = [bitrate] { return bitrate ? bitrate->text() : QString(); };
    const QString initialBitrate = bitrateLabel();
    const QString unknownBitrate = QStringLiteral("码率: --");
    const bool bitrateVisible = bitrate && bitrate == _p->lblBitrate && bitrate->isVisibleTo(this) &&
        bitrate->width() >= bitrate->sizeHint().width() && statusBar()->rect().contains(bitrate->geometry()) &&
        _p->lblCodec->geometry().right() < bitrate->x() && bitrate->geometry().right() < _p->lblOcio->x();
    add("Status bar shows bitrate between codec and OCIO", bitrateVisible &&
        initialBitrate.startsWith(QStringLiteral("码率: ")) &&
        (initialBitrate.endsWith(QStringLiteral(" Mbps")) || initialBitrate.endsWith(QStringLiteral(" kbps"))),
        {{"text", initialBitrate}, {"visible", bitrateVisible}, {"codecRight", _p->lblCodec->geometry().right()},
         {"left", bitrate ? bitrate->x() : -1}, {"right", bitrate ? bitrate->geometry().right() : -1},
         {"ocioLeft", _p->lblOcio->x()}});
    add("Standalone title identifies the opened file",
        title->accessibleName() == initialFile.fileName() &&
        title->accessibleDescription() == QDir::toNativeSeparators(_p->currentPath) &&
        title->toolTip() == title->accessibleDescription(),
        {{"title", title->accessibleName()}});
    // Sample the rendered button, not its declared theme. A later style pass
    // can change the surface, size or alignment without changing the icon.
    QJsonArray playCaptures;
    const auto checkGlyph = [&](const QString& label, bool playing) {
        if (evidence.isEmpty()) return false;
        const QImage image = transport->grab().toImage();
        if (image.isNull()) return false;
        const int x = image.width() / 2, y = image.height() / 2;
        const int offset = qRound(transport->iconSize().width() * image.devicePixelRatio() / 6.0);
        if (offset <= 0 || x + offset >= image.width()) return false;
        const auto luminance = [](QColor color) {
            const auto linear = [](double v) {
                return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
            };
            return linear(color.redF()) * 0.2126 + linear(color.greenF()) * 0.7152 +
                linear(color.blueF()) * 0.0722;
        };
        const auto bg = image.pixelColor(x, image.height() / 6);
        const auto contrast = [&](int column) {
            const double a = luminance(bg), b = luminance(image.pixelColor(column, y));
            return (qMax(a, b) + 0.05) / (qMin(a, b) + 0.05);
        };
        const double center = contrast(x);
        const double bars = qMin(contrast(x - offset), contrast(x + offset));
        const QString path = QDir(evidence).filePath(label + ".png");
        playCaptures.append(QJsonObject{{"capture", path}, {"centerContrast", center},
            {"barsContrast", bars}, {"action", transport->accessibleName()}, {"surface", bg.name()}});
        return image.save(path) && transport->isEnabled() && !transport->isCheckable() &&
            (playback->playbackState() != 0) == playing &&
            transport->accessibleName() == (playing ? QStringLiteral("暂停") : QStringLiteral("播放")) &&
            (playing ? bars >= 4.45 && center < 1.5 : center >= 4.45);
    };
    bar->setNavigationStep(true, 1);
    const int total = playback->totalFrames();
    const auto wrapped = [total](int frame) { return (frame % total + total) % total; };
    const int beforePlayingSeek = sourceFrame();
    const int secondsStep = bar->navigationStepFrames();
    playbackInteractionKey(playlistView, Qt::Key_Right);
    add("First-open Right seeks without pausing", playlistView && playback->playbackState() == 1 &&
        sourceFrame() == wrapped(beforePlayingSeek + secondsStep),
        {{"before", beforePlayingSeek}, {"after", sourceFrame()}, {"step", secondsStep},
         {"playbackState", playback->playbackState()}});
    playbackInteractionKey(transport, Qt::Key_Space);
    const bool firstSpacePaused = playback->playbackState() == 0;
    const bool pausedGlyph = checkGlyph("transport_space_paused", false);
    playbackInteractionKey(transport, Qt::Key_Space);
    add("First-open Space works on transport", firstSpacePaused && playback->playbackState() == 1,
        {{"receiver", "PlaybackBarPlayToggle"}, {"playbackState", playback->playbackState()}});
    const bool playingGlyph = checkGlyph("transport_space_playing", true);
    const QPointF point(transport->rect().center());
    const QPointF global(transport->mapToGlobal(point));
    QEnterEvent enter(point, transport->mapTo(window(), point), global);
    QApplication::sendEvent(transport, &enter);
    const bool hoverGlyph = checkGlyph("transport_hover", true);
    QMouseEvent press(QEvent::MouseButtonPress, point, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(transport, &press);
    const bool downGlyph = checkGlyph("transport_pressed", true);
    QMouseEvent release(QEvent::MouseButtonRelease, point, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(transport, &release);
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(transport, &leave);
    const bool clickPause = checkGlyph("transport_click_paused", false);
    transport->click();
    const bool clickPlay = checkGlyph("transport_click_playing", true);
    add("Play and pause glyphs follow Space and button clicks",
        pausedGlyph && playingGlyph && hoverGlyph && downGlyph && clickPause && clickPlay, {{"captures", playCaptures}});
    playCaptures = {};

    playback->setSpeed(playback->fps() * 1.5);
    playback->reverse();
    const int beforeReverseSeek = sourceFrame();
    playbackInteractionKey(transport, Qt::Key_Left);
    add("Left seek preserves reverse and speed", playback->playbackState() == 2 &&
        sourceFrame() == wrapped(beforeReverseSeek - secondsStep) &&
        std::abs(playback->speedMultiplier() - 1.5) < 0.0001);
    playback->pause();
    playback->setSpeed(playback->fps());

    bool navigationMenuPassed = true;
    QJsonArray navigationTrials;
    for (const bool seconds : {false, true}) {
        for (const int amount : {1, 5, 10}) {
            const QString name = QStringLiteral("PlaybackBarNavigation%1%2")
                .arg(seconds ? QStringLiteral("Seconds") : QStringLiteral("Frames")).arg(amount);
            auto* action = bar->findChild<QAction*>(name);
            if (action) action->trigger();
            playback->seekToFrame(total / 3);
            const int before = sourceFrame();
            const int step = seconds ? qMax(1, qRound(amount * playback->fps())) : amount;
            playbackInteractionKey(playlistView, Qt::Key_Right);
            const bool passed = action && bar->navigationInSeconds() == seconds &&
                bar->navigationStepAmount() == amount && bar->navigationStepFrames() == step &&
                sourceFrame() == wrapped(before + step) && playback->playbackState() == 0;
            navigationMenuPassed = navigationMenuPassed && passed;
            navigationTrials.append(QJsonObject{{"seconds", seconds}, {"amount", amount},
                {"step", step}, {"before", before}, {"after", sourceFrame()}, {"passed", passed}});
        }
    }
    add("Navigation frame and second menu choices", navigationMenuPassed, {{"trials", navigationTrials}});
    bar->setNavigationStep(false, 1);
    playback->seekToFrame(total / 3);
    const int beforeRepeat = sourceFrame();
    playbackInteractionKey(playlistView, Qt::Key_Right, Qt::NoModifier, true);
    const bool repeatNavigated = sourceFrame() == wrapped(beforeRepeat + 1);
    playbackInteractionKey(transport, Qt::Key_Space, Qt::NoModifier, true);
    add("Held navigation repeats and Space does not", repeatNavigated && playback->playbackState() == 0);

    const auto loopBoundarySeeks = [&]() {
        playback->pause();
        playback->setLoop(0);
        const int count = playback->totalFrames();
        const int multipleLoops = static_cast<int>(std::min<qint64>(
            std::numeric_limits<int>::max(), static_cast<qint64>(count) * 3 + 7));
        const QList<int> deltas{-1, 1, -10, 10, -multipleLoops, multipleLoops,
            std::numeric_limits<int>::min(), std::numeric_limits<int>::max()};
        QJsonArray trials;
        bool passed = count > 0;
        if (count <= 0) return QJsonObject{{"passed", false}, {"total", count}};
        for (const int start : {0, count / 2, count - 1}) {
            for (const int delta : deltas) {
                playback->seekToFrame(start);
                const qint64 offset = static_cast<qint64>(start) + delta;
                const int expected = static_cast<int>((offset % count + count) % count);
                playback->seekRelative(delta);
                const int actual = sourceFrame();
                const bool trialPassed = actual == expected && playback->playbackState() == 0;
                passed = passed && trialPassed;
                trials.append(QJsonObject{{"start", start}, {"delta", delta},
                    {"expected", expected}, {"actual", actual}, {"passed", trialPassed}});
            }
        }
        return QJsonObject{{"passed", passed}, {"total", count}, {"fps", playback->fps()}, {"trials", trials}};
    };
    const QJsonObject boundaryTrials = loopBoundarySeeks();
    add("Loop relative seek preserves overshoot and large deltas", boundaryTrials.value("passed").toBool(), boundaryTrials);
#if CGPLAY_HAS_TLRENDER
    {
        bool nativeModesPassed = true;
        QJsonArray nativeModeTrials;
        const auto player = playback->player();
        const int beyondRange = static_cast<int>(std::min<qint64>(
            std::numeric_limits<int>::max(), static_cast<qint64>(total) + 7));
        for (const int mode : {1, 2}) {
            playback->setLoop(mode);
            for (const int state : {0, 1, 2}) {
                for (const int start : {0, total - 1}) {
                    for (const int delta : {-beyondRange, -1, 1, beyondRange}) {
                        playback->pause();
                        playback->seekToFrame(total / 2);
                        if (state == 1) playback->forward();
                        if (state == 2) playback->reverse();
                        playback->seekToFrame(start);
                        const auto before = player->getCurrentTime();
                        player->seek(before + OTIO_NS::RationalTime(delta, before.rate()));
                        const auto expected = player->getCurrentTime();
                        const auto expectedState = player->getPlayback();
                        player->seek(before);
                        playback->seekRelative(delta);
                        const bool passed = player->getCurrentTime() == expected && player->getPlayback() == expectedState;
                        nativeModesPassed = nativeModesPassed && passed;
                        nativeModeTrials.append(QJsonObject{{"mode", mode}, {"state", state},
                            {"start", start}, {"delta", delta}, {"passed", passed},
                            {"expectedTime", expected.value()}, {"actualTime", player->getCurrentTime().value()},
                            {"expectedState", static_cast<int>(expectedState)},
                            {"actualState", static_cast<int>(player->getPlayback())}});
                    }
                }
            }
        }
        playback->pause();
        playback->setLoop(0);
        add("Once and PingPong relative seeks preserve native behavior", nativeModesPassed, {{"trials", nativeModeTrials}});
    }
#endif

    playback->setVolume(0.5f);
    playbackInteractionKey(playlistView, Qt::Key_Up);
    const bool volumeUp = std::abs(playback->getVolume() - 0.55f) < 0.0001;
    playbackInteractionKey(transport, Qt::Key_Down);
    const bool volumeDown = std::abs(playback->getVolume() - 0.5f) < 0.0001;
    playback->setVolume(0.98f);
    playbackInteractionKey(playlistView, Qt::Key_Up, Qt::NoModifier, true);
    const bool upperBound = playback->getVolume() == 1.0f;
    playback->setVolume(0.02f);
    playbackInteractionKey(playlistView, Qt::Key_Down);
    add("Up Down volume shortcuts and bounds", volumeUp && volumeDown && upperBound && playback->getVolume() == 0.0f);

    {
        QLineEdit editor(this);
        editor.setText(QStringLiteral("edit"));
        editor.show();
        editor.setFocus();
        const int before = sourceFrame();
        playback->setVolume(0.5f);
        const float volume = playback->getVolume();
        playbackInteractionKey(&editor, Qt::Key_Space);
        playbackInteractionKey(&editor, Qt::Key_Right);
        playbackInteractionKey(&editor, Qt::Key_Up);
        const bool upPreservedVolume = playback->getVolume() == volume;
        playbackInteractionKey(&editor, Qt::Key_Down);
        add("Transport shortcuts preserve text input", editor.text().contains(QLatin1Char(' ')) &&
            playback->playbackState() == 0 && sourceFrame() == before && upPreservedVolume && playback->getVolume() == volume);
        playback->setVolume(0.0f);
    }
    {
        PlaybackInteractionKeySink otherWindow(this, Qt::Dialog);
        otherWindow.setAttribute(Qt::WA_DontShowOnScreen);
        otherWindow.show();
        const int before = sourceFrame();
        playbackInteractionKey(&otherWindow, Qt::Key_Space);
        playbackInteractionKey(&otherWindow, Qt::Key_Right);
        playbackInteractionKey(&otherWindow, Qt::Key_Up);
        add("Transport shortcuts isolate other windows", otherWindow.keyCount == 3 &&
            playback->playbackState() == 0 && sourceFrame() == before && playback->getVolume() == 0.0f);
    }
    {
        QMenu popup(this);
        popup.setAttribute(Qt::WA_DontShowOnScreen);
        popup.addAction(QStringLiteral("Menu item"));
        const int before = sourceFrame();
        popup.popup(QPoint(0, 0));
        playbackInteractionKey(&popup, Qt::Key_Right);
        playbackInteractionKey(&popup, Qt::Key_Up);
        popup.hide();
        add("Transport shortcuts preserve popup navigation", playback->playbackState() == 0 &&
            sourceFrame() == before && playback->getVolume() == 0.0f);
    }
    for (auto& descriptor : _p->commandDescriptors) {
        if (descriptor.id != QStringLiteral("playback.nextFrame")) continue;
        const QString savedShortcut = descriptor.shortcut;
        QList<QPair<QAction*, QKeySequence>> actions;
        for (auto* action : findChildren<QAction*>(descriptor.id)) actions.append({action, action->shortcut()});
        const auto bind = [&](const QString& shortcut) {
            descriptor.shortcut = shortcut;
            for (const auto& action : actions) action.first->setShortcut(QKeySequence(shortcut));
        };
        playback->seekToFrame(total / 3);
        const int before = sourceFrame();
        bind(QStringLiteral("Alt+G"));
        playbackInteractionKey(viewer, Qt::Key_Right);
        const bool oldIgnored = sourceFrame() == before;
        playbackInteractionKey(viewer, Qt::Key_G, Qt::AltModifier);
        const bool customWorked = sourceFrame() == wrapped(before + 1);
        bind(QString());
        const int beforeCleared = sourceFrame();
        playbackInteractionKey(viewer, Qt::Key_Right);
        playbackInteractionKey(viewer, Qt::Key_G, Qt::AltModifier);
        add("Navigation custom and cleared shortcuts", oldIgnored && customWorked && sourceFrame() == beforeCleared);
        descriptor.shortcut = savedShortcut;
        for (const auto& action : actions) action.first->setShortcut(action.second);
        break;
    }

    auto* progress = bar->findChild<QToolButton*>(QStringLiteral("TimelineProgressDisplay"));
    auto* timeDisplay = bar->findChild<QToolButton*>(QStringLiteral("PlaybackBarTimeDisplay"));
    bar->setDisplaySeconds(false);
    timeline->setDisplaySeconds(false);
    playback->seekToFrame(qMin(37, total - 1));
    settlePlaybackInteraction();
    const bool frameDisplay = progress && progress->text().contains(QString::number(playback->currentFrame() + 1));
    if (progress) progress->click();
    const bool secondsDisplay = bar->displaySeconds() && timeline->displaySeconds() && progress && timeDisplay &&
        progress->text().contains(QStringLiteral("秒")) && timeDisplay->text().contains(QStringLiteral("秒"));
    if (timeDisplay) timeDisplay->click();
    add("Timeline and transport display units stay synchronized", frameDisplay && secondsDisplay &&
        !bar->displaySeconds() && !timeline->displaySeconds());

    {
        TimelineWidget narrowTimeline(_p->playbackCtrl);
        narrowTimeline.setAttribute(Qt::WA_DontShowOnScreen);
        narrowTimeline.resize(360, 110);
        narrowTimeline.setMediaPath(playback->currentPath());
        narrowTimeline.setDisplaySeconds(true);
        narrowTimeline.show();
        playback->seekToFrame(total - 1);
        settlePlaybackInteraction();
        auto* narrowProgress = narrowTimeline.findChild<QToolButton*>(QStringLiteral("TimelineProgressDisplay"));
        const bool endGlyph = checkGlyph("transport_last_frame", false);
        add("Last frame retains a readable play action", endGlyph && playback->currentFrame() == total - 1,
            {{"frame", playback->currentFrame() + 1}, {"total", total}, {"captures", playCaptures}});
        const QString expectedProgress = QStringLiteral("%1 / %2 秒")
            .arg(formatFrameSeconds(total - 1, playback->fps()), formatFrameSeconds(total, playback->fps()));
        const bool complete = narrowProgress && narrowProgress->text() == expectedProgress &&
            narrowProgress->width() >= narrowProgress->sizeHint().width() &&
            narrowTimeline.rect().contains(QRect(narrowProgress->mapTo(&narrowTimeline, QPoint()), narrowProgress->size()));
        const QString capture = QDir(evidence).filePath(QStringLiteral("timeline_narrow_seconds.png"));
        const bool captured = !evidence.isEmpty() && narrowTimeline.grab().save(capture);
        add("Narrow timeline displays complete seconds progress", complete && captured,
            {{"text", narrowProgress ? narrowProgress->text() : QString()},
             {"width", narrowProgress ? narrowProgress->width() : 0},
             {"requiredWidth", narrowProgress ? narrowProgress->sizeHint().width() : 0},
             {"expectedText", expectedProgress}, {"capture", capture}});
    }
    bar->setDisplaySeconds(true);
    timeline->setDisplaySeconds(true);
    settlePlaybackInteraction();
    const QString timelineCapture = QDir(evidence).filePath(QStringLiteral("timeline_seconds.png"));
    const QString controlsCapture = QDir(evidence).filePath(QStringLiteral("playback_controls_seconds.png"));
    add("Playback timeline and controls capture", !evidence.isEmpty() &&
        timeline->grab().save(timelineCapture) && bar->grab().save(controlsCapture),
        {{"timelineCapture", timelineCapture}, {"controlsCapture", controlsCapture}});

    // The coverage manifest must name commands we actually dispatch. Exercise
    // controls on the open movie before the EXR and playlist switch checks.
    {
        const auto chooseMenu = [&](const QString& command, const QString& buttonName, int index) {
            auto* button = bar->findChild<QToolButton*>(buttonName);
            auto* menu = button ? button->menu() : nullptr;
            if (!menu || index < 0 || index >= menu->actions().size()) return false;
            bool selected = false;
            QTimer choose;
            choose.setSingleShot(true);
            connect(&choose, &QTimer::timeout, &choose, [&] {
                auto* action = menu->actions().at(index);
                selected = menu->isVisible() && action->isEnabled();
                if (selected) action->trigger();
                menu->close();
            });
            choose.start(30);
            const bool dispatched = _executeCommandId(command);
            if (choose.isActive()) settlePlaybackInteraction(60);
            return dispatched && selected;
        };
        const double speed = playback->speedMultiplier();
        add("Playback speed control", chooseMenu("playback.setSpeed", "PlaybackBarSpeed", 5) &&
            std::abs(playback->speedMultiplier() - 1.5) < 0.001);
        playback->setSpeed(playback->fps() * speed);
        const int loop = playback->loopMode();
        add("Playback loop control", _executeCommandId("playback.loop") && playback->loopMode() == (loop + 1) % 3);
        playback->setLoop(loop);
        auto* volume = bar->findChild<QWidget*>("PlaybackBarVolumePopup");
        add("Playback volume control", _executeCommandId("audio.openVolume") && volume &&
            volume->isVisible() && volume->findChild<QSlider*>());
        auto* speaker = bar->findChild<QToolButton*>(QStringLiteral("PlaybackBarMute"));
        auto* mute = volume ? volume->findChild<QToolButton*>(QStringLiteral("PlaybackBarMutePopup")) : nullptr;
        bool commandMuted = false, popupUnmuted = false, glyphChanged = false, glyphRestored = false;
        if (speaker && mute && volume->isVisible()) {
            const bool wasMuted = playback->isMuted();
            playback->setMute(false);
            const auto captureSpeaker = [&](const QString& name) {
                const QImage pixels = speaker->grab().toImage();
                if (!evidence.isEmpty()) pixels.save(QDir(evidence).filePath(name + ".png"));
                return pixels;
            };
            const QImage initial = captureSpeaker(QStringLiteral("speaker_on"));
            commandMuted = _executeCommandId("audio.toggleMute") && playback->isMuted() &&
                mute->isChecked() && speaker->toolTip().contains(QStringLiteral("当前已静音"));
            const QImage muted = captureSpeaker(QStringLiteral("speaker_muted"));
            glyphChanged = !initial.isNull() && !muted.isNull() && initial.size() == muted.size() &&
                initial != muted && speaker->icon().pixmap(speaker->iconSize()).toImage() ==
                    speaker->property("cgplay.originalIcon").value<QIcon>().pixmap(speaker->iconSize()).toImage();
            mute->click();
            popupUnmuted = !playback->isMuted() && !mute->isChecked() &&
                !speaker->toolTip().contains(QStringLiteral("当前已静音"));
            glyphRestored = captureSpeaker(QStringLiteral("speaker_restored")) == initial;
            playback->setMute(wasMuted);
        }
        if (volume) volume->hide();
        add("Mute icon follows command and popup", commandMuted && popupUnmuted && glyphChanged && glyphRestored,
            {{"commandMuted", commandMuted}, {"popupUnmuted", popupUnmuted},
             {"glyphChanged", glyphChanged}, {"glyphRestored", glyphRestored}});

        // Preload a translated cue covering the clip. This check never needs
        // a provider, an API key, or an external subtitle job.
        auto& subtitles = _p->subtitleSession.state();
        const auto previousCues = subtitles.generatedSubtitleCues;
        const QString previousMode = bar->translationMode();
        const bool previousBusy = subtitles.subtitleGenerationBusy;
        subtitles.subtitleGenerationBusy = true;
        GeneratedSubtitleCue cue;
        cue.index = 1;
        cue.endSeconds = playback->totalFrames() / qMax(1.0, playback->fps()) + 1.0;
        cue.sourceText = QStringLiteral("Review the frame");
        cue.translatedText = QStringLiteral("检查当前画面");
        subtitles.generatedSubtitleCues = {cue};
        const bool mode = chooseMenu("translation.mode", "PlaybackBarTranslationMode", 1) &&
            bar->translationMode() == "high-quality" && _p->translationPlaybackMode == "high-quality" &&
            chooseMenu("translation.mode", "PlaybackBarTranslationMode", 0) &&
            bar->translationMode() == "quick-playback" && _p->translationPlaybackMode == "quick-playback";
        add("Translation mode control", mode);
        _setTranslationPlaybackMode("quick-playback");
        auto* toggle = _p->translationToggleAction;
        playbackInteractionKey(this, Qt::Key_T, Qt::ControlModifier | Qt::ShiftModifier);
        const bool on = bar->translationVisible();
        const bool checked = toggle && toggle->isChecked();
        playbackInteractionKey(this, Qt::Key_T, Qt::ControlModifier | Qt::ShiftModifier);
        const bool off = !bar->translationVisible() && toggle && !toggle->isChecked();
        add("Translation toggle Ctrl+Shift+T", on && checked && off,
            {{"barOn",on},{"menuOn",checked},{"bothOff",off}});
        const bool enable = _executeCommandId("translation.toggle") && bar->translationVisible() &&
            toggle && toggle->isChecked();
        const bool disable = _executeCommandId("translation.toggle") && !bar->translationVisible() &&
            toggle && !toggle->isChecked();
        add("Translation toggle", enable && disable);
        auto* button = bar->findChild<QToolButton*>("PlaybackBarTranslationToggle");
        const auto stored = [&] { return _p->windowSettings &&
            _p->windowSettings->value("ai/subtitles/translationVisible", false).toBool(); };
        if (button) button->click();
        const bool buttonOn = button && bar->translationVisible() && toggle && toggle->isChecked() && stored();
        if (toggle) toggle->trigger();
        const bool menuOff = toggle && !toggle->isChecked() && !bar->translationVisible() && !stored();
        bar->setTranslationVisible(true);
        const bool resynced = _executeCommandId("translation.toggle") && !bar->translationVisible() &&
            toggle && !toggle->isChecked() && !stored();
        add("Translation bar menu and shortcut remain synchronized", buttonOn && menuOff && resynced,
            {{"buttonOn",buttonOn},{"menuOff",menuOff},{"resynced",resynced}});
        if (bar->translationVisible()) _onPlaybackTranslationToggled(false);
        subtitles.generatedSubtitleCues = previousCues;
        subtitles.subtitleGenerationBusy = previousBusy;
        _setTranslationPlaybackMode(previousMode);
    }
    {
        auto* service = resolveAnnotationService(_p->annotationService, _annoMgr.get());
        const auto notes = service ? service->annotations() : QVector<AnnotationItem>();
        const auto selection = service ? service->selectedAnnotationId() : QString();
        const bool created = service && _executeCommandId("annotation.create") && service->count() == notes.size() + 1;
        add("Annotation create", created);
        if (service) {
            service->replaceAnnotations(notes);
            service->selectAnnotation(selection);
        }
        QDir captures(QDir(evidence).filePath("captures"));
        const auto images = [&] { return captures.entryList({"frame_*.png"}, QDir::Files, QDir::Time); };
        const int before = images().size();
        const bool captured = !evidence.isEmpty() && _executeCommandId("view.captureFrame");
        const auto files = images();
        const QString path = files.isEmpty() ? QString() : captures.filePath(files.first());
        add("Frame capture", captured && files.size() == before + 1 && !QImage(path).isNull(), {{"path",path}});
    }
    {
        const bool left = _p->leftVisible, right = _p->rightVisible;
        const int active = _p->activeSidePanel;
        const auto sizes = _p->horzSplitter->sizes();
        _p->leftVisible = false;
        _p->rightVisible = true;
        add("Workspace save", _p->windowSettings && _executeCommandId("workspace.save") &&
            !_p->windowSettings->value("layout/leftPanelVisible", true).toBool() &&
            _p->windowSettings->value("layout/rightPanelVisible", false).toBool());
        add("Workspace reset", _executeCommandId("workspace.reset") && _p->leftVisible &&
            _p->rightVisible && _p->activeSidePanel == 2);
        _p->leftVisible = left;
        _p->rightVisible = right;
        _p->activeSidePanel = active;
        _applyAdaptiveSidePanelLayout(true);
        _p->horzSplitter->setSizes(sizes);
        _saveState();
    }
    {
        const auto ocio = _p->ocioManager;
        const bool enabled = ocio && ocio->isEnabled();
        const bool changed = ocio && _executeCommandId("ocio.enable") && ocio->isEnabled() != enabled;
        add("OCIO enable", changed && _executeCommandId("ocio.enable") && ocio->isEnabled() == enabled);
        if (ocio && ocio->isEnabled() != enabled) ocio->setEnabled(enabled);
        QList<bool> states;
        auto connection = connect(viewer, &ViewerWidget::alphaChannelChanged, this,
            [&](bool value) { states.append(value); });
        const bool alpha = _executeCommandId("ocio.alpha") && _executeCommandId("ocio.alpha");
        disconnect(connection);
        add("OCIO alpha", alpha && states.size() == 2 && states.front() != states.back());
        bool opened = false;
        QTimer closeDialog;
        closeDialog.setSingleShot(true);
        connect(&closeDialog, &QTimer::timeout, &closeDialog, [&] {
            for (auto* widget : QApplication::topLevelWidgets()) {
                auto* dialog = qobject_cast<QDialog*>(widget);
                if (!dialog || !dialog->isVisible() || !dialog->windowTitle().contains("OCIO")) continue;
                opened = true;
                dialog->reject();
            }
        });
        closeDialog.start(60);
        const bool dispatched = _executeCommandId("ocio.settings");
        if (closeDialog.isActive()) settlePlaybackInteraction(100);
        add("OCIO settings dialog", dispatched && opened);
    }


    const QString sequenceInput = qEnvironmentVariable("CGPLAY_SMOKE_SEEK_SEQUENCE");
    const QString sequencePath = sequenceInput.isEmpty() ? QString() : QFileInfo(sequenceInput).absoluteFilePath();
    const double sequenceFps = qEnvironmentVariable("CGPLAY_SMOKE_SEEK_SEQUENCE_FPS", "23.976").toDouble();
    if (!sequencePath.isEmpty() && QFileInfo(sequencePath).isFile() && sequenceFps > 0.0) {
        _openFileWithMediaInfo(sequencePath, sequenceFps, MediaProbe::probe(sequencePath, sequenceFps));
        settlePlaybackInteraction();
        QJsonObject sequenceTrials = loopBoundarySeeks();
        add("Image sequence clears the previous bitrate", playback->isValid() &&
            _p->currentPath == sequencePath && bitrateLabel() == unknownBitrate,
            {{"text", bitrateLabel()}, {"source", sequencePath}});
        double sourceStart = 0.0;
#if CGPLAY_HAS_TLRENDER
        if (const auto player = playback->player())
            sourceStart = player->getTimeRange().start_time().value_rescaled_to(playback->fps());
#endif
        const bool fractionalRate = std::abs(playback->fps() - sequenceFps) < 0.00001 &&
            std::abs(playback->fps() - std::round(playback->fps())) > 0.00001;
        sequenceTrials.insert("sourceStart", sourceStart);
        sequenceTrials.insert("expectedFps", sequenceFps);
        add("Fractional-rate sequence relative seeks respect source start", playback->isValid() &&
            sourceStart > 0.0 && fractionalRate && sequenceTrials.value("passed").toBool(), sequenceTrials);
        _openFileWithMediaInfo(mediaPath, 0.0, MediaProbe::probe(mediaPath));
        settlePlaybackInteraction();
    } else {
        add("Fractional-rate sequence seek fixture", false, {{"path", sequencePath}, {"fps", sequenceFps}});
    }

    const QString otherVideoInput = qEnvironmentVariable("CGPLAY_SMOKE_OTHER_VIDEO");
    const QString otherVideo = otherVideoInput.isEmpty() ? QString() : QFileInfo(otherVideoInput).absoluteFilePath();
    if (!otherVideo.isEmpty() && QFileInfo(otherVideo).isFile() && _p->playlist->model()) {
        auto* model = _p->playlist->model();
        const int beforeCount = model->shotCount();
        bool dragAccepted = false;
        bool dropAccepted = false;
        qint64 openWaitMs = 0;
        const auto currentVideoMatches = [&]() {
            return QFileInfo(playback->currentPath()).absoluteFilePath() == otherVideo;
        };
        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(otherVideo)});
        const auto dropVideo = [&]() {
            QDragEnterEvent enter(viewer->rect().center(), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(viewer, &enter);
            dragAccepted = enter.isAccepted();
            QDropEvent drop(QPointF(viewer->rect().center()), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(viewer, &drop);
            dropAccepted = drop.isAccepted();
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < 10000 && (!currentVideoMatches() || !playback->isValid() ||
                   _p->mediaProbeJob || _p->autoPlayPending)) settlePlaybackInteraction(20);
            openWaitMs = timer.elapsed();
            return dragAccepted && dropAccepted;
        };
        const bool accepted = dropVideo();
        add("Viewer drop plays new media and appends playlist", accepted && currentVideoMatches() &&
            playback->isValid() && playback->playbackState() == 1 && model->shotCount() == beforeCount + 1 &&
            _p->compareBar->compareMode() == 0 && !playback->hasCompare(),
            {{"currentPath", playback->currentPath()}, {"expectedPath", otherVideo},
             {"dragAccepted", dragAccepted}, {"dropAccepted", dropAccepted},
             {"isValid", playback->isValid()}, {"playbackState", playback->playbackState()},
             {"autoPlayPending", _p->autoPlayPending}, {"mediaProbePending", !_p->mediaProbeJob.isNull()},
             {"hasCompare", playback->hasCompare()}, {"openWaitMs", double(openWaitMs)},
             {"playlistBefore", beforeCount}, {"playlistAfter", model->shotCount()},
             {"compareMode", _p->compareBar->compareMode()}});
        dropVideo();
        add("Repeated viewer drop avoids duplicate playlist row", model->shotCount() == beforeCount + 1);
        QMetaObject::invokeMethod(_p->playlist, "shotBSelected", Q_ARG(QString, mediaPath));
        settlePlaybackInteraction(250);
        const bool explicitCompare = playback->hasCompare() && _p->compareBar->compareMode() == 5;
        QMetaObject::invokeMethod(viewer, "compareRequested");
        add("Comparison opens explicitly and closes to single view", explicitCompare && _p->compareBar->compareMode() == 0);

        QMetaObject::invokeMethod(_p->playlist, "shotASelected", Q_ARG(QString, mediaPath));
        const bool openingA = !_p->mediaProbeJob.isNull();
        QMetaObject::invokeMethod(_p->playlist, "shotBSelected", Q_ARG(QString, mediaPath));
        const bool firstBQueued = _p->pendingComparePath == mediaPath;
        QMetaObject::invokeMethod(_p->compareBar, "shotBFileDropped", Q_ARG(QString, otherVideo));
        const bool latestBQueued = _p->pendingComparePath == otherVideo;
        QElapsedTimer comparisonTimer;
        comparisonTimer.start();
        while (comparisonTimer.elapsed() < 10000 && (_p->mediaProbeJob || _p->autoPlayPending ||
               QFileInfo(playback->currentPath()).absoluteFilePath() != QFileInfo(mediaPath).absoluteFilePath()))
            settlePlaybackInteraction(20);
        QString comparedPath;
#if CGPLAY_HAS_TLRENDER
        if (const auto player = playback->player(); player && !player->getCompare().empty()) {
            comparedPath = QString::fromStdString(player->getCompare().front()->getPath().get());
        }
#endif
        add("Async A selection applies latest requested B", openingA && firstBQueued && latestBQueued &&
            _p->pendingComparePath.isEmpty() && playback->hasCompare() && _p->compareBar->compareMode() == 5 &&
            QFileInfo(comparedPath).absoluteFilePath() == otherVideo,
            {{"openingA", openingA}, {"firstBQueued", firstBQueued}, {"latestBQueued", latestBQueued},
             {"comparedPath", comparedPath}, {"expectedB", otherVideo},
             {"pendingComparePath", _p->pendingComparePath}, {"waitMs", double(comparisonTimer.elapsed())}});

        QMetaObject::invokeMethod(_p->playlist, "shotASelected", Q_ARG(QString, mediaPath));
        QMetaObject::invokeMethod(_p->playlist, "shotBSelected", Q_ARG(QString, otherVideo));
        const bool comparisonPending = _p->pendingComparePath == otherVideo;
        const bool replacementAccepted = dropVideo();
        add("New viewer drop cancels pending comparison", comparisonPending && replacementAccepted &&
            currentVideoMatches() && _p->pendingComparePath.isEmpty() && !playback->hasCompare() &&
            _p->compareBar->compareMode() == 0 && model->shotCount() == beforeCount + 1,
            {{"comparisonWasPending", comparisonPending}, {"pendingComparePath", _p->pendingComparePath},
             {"hasCompare", playback->hasCompare()}, {"compareMode", _p->compareBar->compareMode()}});

        auto* proxy = playlistView ? qobject_cast<QAbstractProxyModel*>(playlistView->model()) : nullptr;
        const auto selectRow = [&](int row) {
            const auto index = proxy ? proxy->mapFromSource(model->index(row)) : QModelIndex();
            if (index.isValid())
                playlistView->selectionModel()->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect);
            return index;
        };
        const auto activateRow = [&](int row) {
            const auto index = selectRow(row);
            return index.isValid() && QMetaObject::invokeMethod(
                _p->playlist, "_onItemActivated", Q_ARG(QModelIndex, index));
        };
        const auto waitForOpen = [&]() {
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < 10000 && (_p->mediaProbeJob || _p->autoPlayPending))
                settlePlaybackInteraction(20);
            return !_p->mediaProbeJob && !_p->autoPlayPending;
        };
        const int original = model->currentIndex();
        model->addShot(model->shotAt(original));
        const int duplicate = model->shotCount() - 1;
        const bool activated = activateRow(duplicate);
        const bool pendingKeptOriginal = model->currentIndex() == original;
        const bool opened = waitForOpen();
        add("Playlist opens the selected duplicate after successful probe",
            activated && pendingKeptOriginal && opened && model->currentIndex() == duplicate &&
                currentVideoMatches() && playback->isValid(),
            {{"original", original}, {"requestedRow", duplicate}, {"actualRow", model->currentIndex()},
             {"pendingKeptOriginal", pendingKeptOriginal}});
        const int inactive = model->currentIndex() == duplicate ? original : duplicate;
        const bool removed = selectRow(inactive).isValid() && QMetaObject::invokeMethod(_p->playlist, "_onRemove");
        add("Removing another copy preserves active playback", removed && model->currentIndex() == original &&
            playback->isValid() && currentVideoMatches() && model->shotCount() == beforeCount + 1);
        if (!playback->isValid() || !currentVideoMatches()) dropVideo();

        const auto generationBefore = _p->mediaGenerationId;
        const QString titleBeforeMissing = title->accessibleName();
        const QString bitrateBeforeMissing = bitrateLabel();
        const QString detailsBeforeMissing = title->toolTip();
        const QString missing = QDir(qEnvironmentVariable("CGPLAY_SMOKE_EVIDENCE_DIR"))
            .absoluteFilePath(QStringLiteral("missing-playlist-item.mp4"));
        openFile(missing);
        const bool finishedMissing = waitForOpen();
        add("Missing input keeps the previous title", finishedMissing &&
            titleBeforeMissing == QFileInfo(otherVideo).fileName() &&
            title->accessibleName() == titleBeforeMissing && title->toolTip() == detailsBeforeMissing,
            {{"title", title->accessibleName()}});
        add("Missing input retains the active media session", finishedMissing && !QFileInfo::exists(missing) &&
            _p->mediaGenerationId == generationBefore && _p->currentPath == otherVideo &&
            currentVideoMatches() && playback->isValid() && model->currentIndex() == original,
            {{"sessionPath", _p->currentPath}, {"playerPath", playback->currentPath()}});

        model->addPath(mediaPath, MediaProbe::probe(mediaPath));
        const int pending = model->shotCount() - 1;
        const bool began = activateRow(pending) && !_p->mediaProbeJob.isNull();
        const bool canceled = QMetaObject::invokeMethod(_p->playlist, "_onRemove") && waitForOpen();
        add("Deleting a pending playlist row prevents late open", began && canceled &&
            model->shotCount() == beforeCount + 1 && playback->isValid() && currentVideoMatches() &&
            model->currentIndex() == original && _p->currentPath == otherVideo);

        auto sortedShot = model->shotAt(original);
        sortedShot.name = QStringLiteral("! pending duplicate");
        model->addShot(sortedShot);
        const int beforeSort = model->shotCount() - 1;
        const QPersistentModelIndex opening(model->index(beforeSort));
        const bool sortingDuringOpen = activateRow(beforeSort) && !_p->mediaProbeJob.isNull();
        model->sort(true);
        const bool sorted = waitForOpen();
        add("Sorting keeps the pending duplicate and its selection",
            sortingDuringOpen && sorted && opening.isValid() && opening.row() != beforeSort &&
            model->currentIndex() == opening.row() && _p->playlist->currentShotIndex() == opening.row() &&
            playback->isValid() && currentVideoMatches(),
            {{"rowBeforeSort", beforeSort}, {"rowAfterSort", opening.row()}, {"active", model->currentIndex()}});

        // Exercise the real SessionManager connected to this window. Use only
        // the smoke output directory for Save As and project restoration.
        const QDir dir(evidence);
        auto* session = dynamic_cast<SessionManager*>(_p->sessionMgr);
        const QString project = dir.absoluteFilePath(QStringLiteral("review.one.cgsession"));
        const QString renamed = dir.absoluteFilePath(QStringLiteral("review.two.cgsession"));
        const auto hasDetails = [&](const QString& path, const QString& media) {
            const QString paths = media.isEmpty() ? path : path + QLatin1Char('\n') + media;
            return title->toolTip() == QDir::toNativeSeparators(paths) &&
                title->accessibleDescription() == title->toolTip();
        };
        playback->pause();
        const bool saved = session && !evidence.isEmpty() && session->save(project);
        const QString firstTitle = title->accessibleName();
        const QString firstBitrate = bitrateLabel();
        const QString unit = _p->performanceService
            ? _p->performanceService->bitrateDisplayUnit() : QStringLiteral("auto");
        const QString expectedBitrate = QStringLiteral("码率: %1").arg(MediaProbe::probe(otherVideo).bitrateText(unit));
        const bool firstDetails = hasDetails(project, otherVideo);
        const auto firstImage = title->grab().toImage();
        int alternate = -1;
        for (int i = 0; i < model->shotCount(); ++i) {
            if (QFileInfo(model->shotAt(i).path).absoluteFilePath() == initialFile.absoluteFilePath()) {
                alternate = i;
                break;
            }
        }
        const bool switched = alternate >= 0 && activateRow(alternate) && waitForOpen() &&
            QFileInfo(_p->currentPath).absoluteFilePath() == initialFile.absoluteFilePath();
        playback->pause();
        const QString secondTitle = title->accessibleName();
        const QString secondBitrate = bitrateLabel();
        const auto secondImage = title->grab().toImage();
        add("Project title follows the active playlist shot", saved && switched &&
            firstTitle == QFileInfo(otherVideo).fileName() && secondTitle == initialFile.fileName() &&
            firstDetails && hasDetails(project, _p->currentPath) &&
            firstImage != secondImage && firstImage.save(dir.filePath("title_first.png")) &&
            secondImage.save(dir.filePath("title_second.png")),
            {{"before", firstTitle}, {"after", secondTitle}, {"row", alternate}});
        const bool savedAs = saved && session->save(renamed);
        const QString afterSaveAs = title->accessibleName();
        const auto renamedImage = title->grab().toImage();
        add("Save As changes title details without adding a project prefix",
            savedAs && afterSaveAs == secondTitle && hasDetails(renamed, _p->currentPath) &&
            renamedImage == secondImage && renamedImage.save(dir.filePath("title_renamed.png")),
            {{"title", afterSaveAs}, {"details", title->toolTip()}});
        _closeCurrentMedia();
        const QString afterClose = title->accessibleName();
        const QString closedBitrate = bitrateLabel();
        const bool projectOnly = hasDetails(renamed, {});
        bool newSession = false;
        for (auto* action : findChildren<QAction*>()) {
            if (action->text() != QStringLiteral("新建会话")) continue;
            action->trigger();
            newSession = true;
            break;
        }
        const bool cleared = newSession && title->accessibleName().isEmpty() &&
            title->accessibleDescription().isEmpty() && title->toolTip().isEmpty();
        const QString newBitrate = bitrateLabel();
        const bool loading = saved && session->load(project);
        QElapsedTimer restoreTimer;
        restoreTimer.start();
        while (loading && session->isRestoring() && restoreTimer.elapsed() < 10000)
            settlePlaybackInteraction(20);
        add("Save As close new and restore keep title identity", savedAs && cleared &&
            afterSaveAs == initialFile.fileName() && projectOnly && afterClose == QFileInfo(renamed).completeBaseName() &&
            loading && !session->isRestoring() && currentVideoMatches() && title->accessibleName() == firstTitle &&
            hasDetails(project, otherVideo),
            {{"savedAs", afterSaveAs}, {"closed", afterClose}, {"newCleared", cleared},
             {"restored", title->accessibleName()}, {"actualMedia", _p->currentPath}});
        add("Bitrate follows playlist switch close and restore", saved && switched && savedAs &&
            finishedMissing && bitrateBeforeMissing == expectedBitrate && firstBitrate == expectedBitrate &&
            secondBitrate == initialBitrate && closedBitrate == unknownBitrate && newSession &&
            newBitrate == unknownBitrate && loading && !session->isRestoring() && currentVideoMatches() &&
            bitrateLabel() == expectedBitrate,
            {{"initial", initialBitrate}, {"beforeMissing", bitrateBeforeMissing}, {"first", firstBitrate},
             {"second", secondBitrate}, {"closed", closedBitrate}, {"new", newBitrate},
             {"restored", bitrateLabel()}, {"expected", expectedBitrate}, {"unit", unit}});
    } else {
        add("Viewer drop second-video fixture", false, {{"path", otherVideo}});
    }

    if (_p->reviewPanel && _p->annoToolbar && _p->horzSplitter) {
        auto* panel = _p->reviewPanel.data();
        auto* toolbar = _p->annoToolbar.data();
        const auto previousSizes = _p->horzSplitter->sizes();
        const auto previousWindow = size();
        const auto previousTool = toolbar->currentTool();
        const auto previousColor = toolbar->currentColor();
        auto* tabs = panel->findChild<QTabWidget*>();
        const int previousTab = tabs ? tabs->currentIndex() : 0;
        const bool previousLeft = _p->leftVisible, previousRight = _p->rightVisible;
        const int previousActive = _p->activeSidePanel;
        const bool toolbarHidden = toolbar->isHidden();
        // Give the central viewer its minimum width even at the widest test point.
        resize(qMax(width(), 1840), qMax(height(), 860));
        // A collapsed panel is still visible to Qt at zero width. Open it
        // through the action so the checkbox and the splitter stay in sync.
        if (!_p->topBar->rightButton()->isChecked()) _p->topBar->rightButton()->click();
        panel->setCurrentTab(0);
        toolbar->show();
        settlePlaybackInteraction(60);
        auto* service = resolveAnnotationService(_p->annotationService, _annoMgr.get());
        const auto selection = service ? service->selectedAnnotationId() : QString();
        const auto visibleCards = [panel] {
            QStringList ids;
            for (auto* tc : panel->findChildren<QLabel*>("annotationTimecode")) {
                if (tc->isVisibleTo(panel))
                    ids.append(tc->parentWidget()->property("annId").toString());
            }
            ids.sort();
            return ids;
        };
        const auto originalNotes = service ? service->annotations() : QVector<AnnotationItem>();
        QStringList originalIds;
        for (const auto& item : originalNotes) originalIds.append(item.id);
        originalIds.sort();
        const bool startedClean = service && visibleCards() == originalIds;
        playback->pause();
        playback->seekToFrame(qMin(5, playback->totalFrames() - 1));
        settlePlaybackInteraction(80);
        // Exercise the actual composer. Duplicate host and plugin bindings
        // must never insert two annotations or two undo records.
        const QString initial = QStringLiteral("核对高光和边缘");
        const QString comment = QStringLiteral("检查边缘与高光  Scene_001_very_long_path_to_review.mov");
        auto* composer = panel->findChild<QLineEdit*>("ReviewComposer");
        auto* submit = panel->findChild<QPushButton*>("ReviewSend");
        const bool sent = service && composer && submit && composer->isVisibleTo(panel) && submit->isVisibleTo(panel);
        if (sent) {
            composer->setText(initial);
            submit->click();
        }
        const auto id = service ? service->selectedAnnotationId() : QString();
        const auto commentForId = [&]() -> QString {
            if (service) {
                for (const auto& item : service->annotations())
                    if (item.id == id) return item.comment;
            }
            return {};
        };
        const int added = service ? service->count() - int(originalIds.size()) : 0;
        const bool created = sent && added == 1 && !id.isEmpty() && !originalIds.contains(id) &&
            commentForId() == initial;
        const bool edited = !id.isEmpty() && !originalIds.contains(id) &&
            QMetaObject::invokeMethod(panel, "annotationCommentEdited", Qt::DirectConnection,
                Q_ARG(QString, id), Q_ARG(QString, comment)) && commentForId() == comment;
        const bool undone = edited && service->undo() && commentForId() == initial;
        const bool redone = edited && service->redo() && commentForId() == comment;
        add("Review panel adds and edits exactly once", created && edited && undone && redone,
            {{"added",added},{"created",created},{"edited",edited},{"undone",undone},{"redone",redone}});
        QStringList expectedIds = originalIds;
        expectedIds.append(id);
        expectedIds.sort();
        bool cardsFit = startedClean && edited;
        bool fit = true;
        QJsonArray measured;
        for (int width : {160, 320, 144, 435, 294, 160}) {
            auto sizes = _p->horzSplitter->sizes();
            const int right = _p->horzSplitter->indexOf(panel);
            const int center = _p->horzSplitter->indexOf(_p->viewerShell);
            if (right < 0 || center < 0) { fit = false; break; }
            sizes[center] += sizes[right] - width;
            sizes[right] = width;
            _p->horzSplitter->setSizes(sizes);
            settlePlaybackInteraction(60);
            QList<QRect> rects;
            bool reachable = true;
            int activated = 0;
            for (auto* button : toolbar->findChildren<QPushButton*>()) {
                const QRect rect(button->mapTo(toolbar, QPoint()), button->size());
                for (const auto& other : rects) reachable &= !rect.intersects(other);
                rects.append(rect);
                reachable &= button->isVisibleTo(panel) && toolbar->rect().contains(rect) &&
                    panel->childAt(button->mapTo(panel, button->rect().center())) == button;
                const auto tool = button->property("cgplay.annotationTool");
                const auto color = button->property("cgplay.annotationSwatch");
                if (tool.isValid()) {
                    button->click();
                    activated += button->isChecked() && int(toolbar->currentTool()) == tool.toInt();
                } else if (color.isValid()) {
                    button->click();
                    activated += toolbar->currentColor() == color.value<QColor>();
                }
            }
            auto* palette = toolbar->findChild<QToolButton*>("ReviewPalette");
            auto* send = panel->findChild<QPushButton*>("ReviewSend");
            auto* close = panel->findChild<QToolButton*>("ReviewClosePanel");
            int visibleIcons = 0;
            for (auto* button : QList<QAbstractButton*>{palette,send,close}) {
                if (!button || !button->isVisibleTo(panel)) { reachable=false; continue; }
                reachable &= panel->childAt(button->mapTo(panel,button->rect().center()))==button;
                const auto image = button->grab().toImage();
                int light=0,dark=255;
                for(int y=0;y<image.height();++y) for(int x=0;x<image.width();++x) {
                    const int value=qGray(image.pixel(x,y));
                    light=qMax(light,value);
                    dark=qMin(dark,value);
                }
                visibleIcons+=light-dark>=40;
            }
            if (palette && palette->menu()) {
                for (auto* action:palette->menu()->actions()) {
                    const auto color=action->property("cgplay.annotationSwatch");
                    if (!color.isValid()) continue;
                    action->trigger();
                    activated+=toolbar->currentColor()==color.value<QColor>() && action->isChecked();
                }
            }
            bool cardFit = false;
            for (auto* tc : panel->findChildren<QLabel*>("annotationTimecode")) {
                auto* card = tc->parentWidget();
                if (!tc->isVisibleTo(panel) || card->property("annId").toString() != id) continue;
                auto* edit = card->findChild<QPushButton*>();
                bool noteFits = false;
                for (auto* label : card->findChildren<QLabel*>()) {
                    if (label->text() == comment)
                        noteFits = label->height() >= label->heightForWidth(label->width());
                }
                cardFit = noteFits && edit && tc->width() >= tc->fontMetrics().horizontalAdvance(tc->text()) &&
                    card->rect().contains(tc->geometry()) && card->rect().contains(edit->geometry()) &&
                    !tc->geometry().intersects(edit->geometry()) &&
                    panel->childAt(edit->mapTo(panel, edit->rect().center())) == edit;
            }
            const auto ids = visibleCards();
            cardsFit &= cardFit && ids == expectedIds;
            const auto capture = QDir(evidence).filePath(QStringLiteral("review_%1.png").arg(width));
            const bool saved = !evidence.isEmpty() && panel->grab().save(capture);
            fit &= saved && reachable && visibleIcons == 3 && activated == 15 &&
                rects.size() == 7 && std::abs(panel->width() - width) <= 1;
            measured.append(QJsonObject{{"requested",width},{"actual",panel->width()},
                {"activated",activated},{"visibleIcons",visibleIcons},{"capture",capture},{"saved",saved},
                {"cardFit",cardFit},{"visibleCards",int(ids.size())},
                {"buttons",int(rects.size())},{"reachable",reachable},{"height",toolbar->height()}});
        }
        int noteFrame = -1;
        if (service) {
            for (const auto& item : service->annotations())
                if (item.id == id) noteFrame = item.frame;
            service->selectAnnotation({});
        }
        playback->seekToFrame(0);
        settlePlaybackInteraction(60);
        const int beforeClick = sourceFrame();
        for (auto* tc : panel->findChildren<QLabel*>("annotationTimecode")) {
            auto* card = tc->parentWidget();
            if (!tc->isVisibleTo(panel) || card->property("annId").toString() != id) continue;
            const QPoint local = tc->rect().center();
            const QPoint global = tc->mapToGlobal(local);
            QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(tc, &press);
            QApplication::sendEvent(tc, &release);
            break;
        }
        settlePlaybackInteraction(60);
        add("Review card click selects and seeks to the annotated frame",
            service && service->selectedAnnotationId() == id && beforeClick != noteFrame &&
                noteFrame >= 0 && sourceFrame() == noteFrame,
            {{"before",beforeClick},{"target",noteFrame},{"actual",sourceFrame()}});
        if (created && edited && noteFrame >= 0) {
            const auto clickAt = [](QWidget* target, QPoint p) {
                if (!target || !target->rect().contains(p)) return false;
                const auto global = target->mapToGlobal(p);
                QMouseEvent press(QEvent::MouseButtonPress, p, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent release(QEvent::MouseButtonRelease, p, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(target, &press);
                QApplication::sendEvent(target, &release);
                settlePlaybackInteraction(60);
                return true;
            };
            const auto cardFor = [panel](const QString& target) -> QWidget* {
                for (auto* c : panel->findChildren<QFrame*>("ReviewCard"))
                    if (c->isVisibleTo(panel) && c->property("annId").toString() == target) return c;
                return nullptr;
            };
            const auto selected = [&](const QString& target) {
                auto* card = cardFor(target);
                return card && card->property("selected").toBool() && service->selectedAnnotationId() == target;
            };
            auto sizes = _p->horzSplitter->sizes();
            const int right = _p->horzSplitter->indexOf(panel);
            const int center = _p->horzSplitter->indexOf(_p->viewerShell);
            if (right >= 0 && center >= 0) {
                sizes[center] += sizes[right] - 373;
                sizes[right] = 373;
                _p->horzSplitter->setSizes(sizes);
            }
            playback->pause();
            bar->setDisplaySeconds(false);
            service->selectAnnotation({});
            playback->seekToFrame(0);
            settlePlaybackInteraction();
            auto* film = timeline->findChild<QWidget*>("ReviewFilmstrip");
            const int markX = timeline->reviewPosition(id);
            const auto clickMark = [&] {
                if (!film || markX < 0) return false;
                return clickAt(film, QPoint(markX - film->x(), film->height() < 86 ? 25 : 33));
            };
            const bool jumped = clickMark() && selected(id) && sourceFrame() == noteFrame &&
                playback->playbackState() == 0 && timeDisplay && progress &&
                timeDisplay->text() == formatFrameTimecode(noteFrame, playback->fps()) &&
                progress->text() == QStringLiteral("%1 / %2 帧").arg(noteFrame+1).arg(playback->totalFrames());
            add("Review marker selects the card and seeks with a one-based counter", jumped,
                {{"x",markX},{"target",noteFrame},{"sourceFrame",sourceFrame()},
                 {"counter",progress ? progress->text() : QString()},{"time",timeDisplay ? timeDisplay->text() : QString()}});
            // The loadable plugin owns its own copy of the overlay metaobject.
            // Hit-test the real widget through the viewer's public mapper.
            auto* overlay = viewer->findChild<QWidget*>("ReviewOverlay");
            auto* eye = findChild<QToolButton*>("ViewerReviewVisibility");
            const auto* item = _annoMgr ? _annoMgr->get(id) : nullptr;
            const int oldReplies = item ? int(item->comments.size()) : -1;
            const QPoint anchor = overlay && item && !item->points.isEmpty() ?
                viewer->imageToWidget(item->points.first(),viewer->mediaW(),viewer->mediaH()).toPoint() : QPoint(-1,-1);
            service->selectAnnotation({});
            toolbar->setTool(AnnotationToolbar::Circle);
            settlePlaybackInteraction();
            const bool badge = overlay && overlay->isVisibleTo(this) && clickAt(overlay, anchor) &&
                selected(id) && service->count() == originalIds.size() + 1;
            if (eye) eye->click();
            const bool off = eye && !eye->isChecked() && overlay && overlay->isHidden();
            if (eye) eye->click();
            const bool on = eye && eye->isChecked() && overlay && overlay->isVisibleTo(this);
            add("Review badge click selects without drawing and visibility is reversible", badge && off && on,
                {{"badge",badge},{"hidden",off},{"restored",on},{"x",anchor.x()},{"y",anchor.y()}});
            auto* card = cardFor(id);
            auto* reply = card ? card->findChild<QToolButton*>("ReviewReply") : nullptr;
            const QString answer = QStringLiteral("复核：仅高光通过");
            const auto replies = [&] {
                const auto* parent = _annoMgr->get(id);
                return parent ? int(parent->comments.size()) : -1;
            };
            if (reply) {
                reply->click();
                composer->setText(answer);
                playbackInteractionKey(composer, Qt::Key_Return);
            }
            settlePlaybackInteraction(40);
            const bool replied = reply && replies() == oldReplies+1 && service->count() == originalIds.size()+1 &&
                commentForId() == comment && _annoMgr->get(id)->comments.constLast().text == answer;
            const bool undoReply = replied && service->undo() && replies() == oldReplies;
            const bool redoReply = undoReply && service->redo() && replies() == oldReplies+1;
            add("Review replies preserve the parent and support undo redo", replied && undoReply && redoReply,
                {{"replied",replied},{"undone",undoReply},{"redone",redoReply},{"count",replies()}});
            settlePlaybackInteraction(40);
            card = cardFor(id);
            auto* status = card ? card->findChild<QToolButton*>("ReviewStatus") : nullptr;
            if (status) status->click();
            const bool statusOnce = status && _annoMgr->get(id) && _annoMgr->get(id)->status == ReviewStatus::InProgress;
            const bool undoStatus = statusOnce && service->undo() && _annoMgr->get(id)->status == ReviewStatus::Open;
            const auto* info=panel->findChild<QLabel*>("ReviewAnnotationDetails");
            const auto* media=panel->findChild<QLabel*>("ReviewMediaDetails");
            panel->setCurrentTab(1);
            const bool details = info && media && info->isVisibleTo(panel) && media->isVisibleTo(panel) &&
                media->text().contains(QString::number(playback->totalFrames())) && info->text().contains(comment) &&
                info->text().contains(formatFrameTimecode(noteFrame,playback->fps()));
            panel->setCurrentTab(0);
            add("Review status and metadata follow the selected annotation", statusOnce && undoStatus && details,
                {{"found",bool(status)},{"once",statusOnce},{"undo",undoStatus},{"metadata",details}});
            composer->setText(QStringLiteral("同帧的第二条批注"));
            submit->click();
            const auto secondId = service->selectedAnnotationId();
            const bool sameFrame = !secondId.isEmpty() && secondId != id && timeline->reviewPosition(secondId) == markX;
            const bool cycle = sameFrame && clickMark() && selected(id) && clickMark() && selected(secondId);
            auto* previous = findChild<QAction*>("ReviewPrevious");
            auto* next = findChild<QAction*>("ReviewNext");
            if (previous) previous->trigger();
            const bool previousOk = previous && selected(id);
            if (next) next->trigger();
            const bool nextOk = next && selected(secondId);
            service->selectAnnotation({});
            settlePlaybackInteraction(35);
            auto* followed = cardFor(id);
            auto* removeSelection = panel->findChild<QPushButton*>("annotationDeleteSelected");
            const bool visualOnly = followed && followed->property("selected").toBool() &&
                service->selectedAnnotationId().isEmpty() && removeSelection && !removeSelection->isEnabled();
            if (next) next->trigger();
            const bool nextFromFrame = next && selected(secondId) && sourceFrame() == noteFrame;
            auto* filters = panel->findChild<QToolButton*>("ReviewFilters");
            auto* search = panel->findChild<QLineEdit*>("ReviewSearch");
            if (filters && !filters->isChecked()) filters->click();
            if (search) search->setText(QStringLiteral("仅高光通过"));
            settlePlaybackInteraction(40);
            const bool filtered = filters && search && cardFor(id) && !cardFor(secondId) &&
                timeline->reviewPosition(secondId) == markX;
            if (filters && filters->isChecked()) filters->click();
            settlePlaybackInteraction(40);
            const bool restored = cardFor(secondId) && selected(secondId);
            add("Review stacked markers cycle by identity and reply filtering preserves numbers",
                cycle && previousOk && nextOk && visualOnly && nextFromFrame && filtered && restored,
                {{"sameFrame",sameFrame},{"cycle",cycle},{"previous",previousOk},{"next",nextOk},
                 {"visualOnly",visualOnly},{"nextFromFrame",nextFromFrame},{"filtered",filtered},{"restored",restored}});
            if (!secondId.isEmpty() && secondId != id && !originalIds.contains(secondId))
                service->removeAnnotation(secondId);
            service->selectAnnotation(id);
            auto* close = panel->findChild<QToolButton*>("ReviewClosePanel");
            auto* focus = _p->topBar->focusButton();
            auto* toggle = _p->topBar->rightButton();
            auto* left = _p->topBar->leftButton();
            auto* strip = viewer->findChild<QWidget*>("ViewerDisplayStrip");
            if (close) close->click();
            settlePlaybackInteraction(60);
            const bool closed = close && !toggle->isChecked() && !panel->width();
            if (!toggle->isChecked()) toggle->click();
            if (!left->isChecked()) left->click();
            settlePlaybackInteraction(60);
            const bool reopened = toggle->isChecked() && panel->width() > 0;
            focus->click();
            settlePlaybackInteraction(60);
            const bool focused = focus->isChecked() && !panel->width() && !_p->playlist->width() &&
                strip && strip->isHidden() && timeline->width()==bar->width();
            playbackInteractionKey(viewer,Qt::Key_Escape);
            settlePlaybackInteraction(60);
            const bool unfocused = !focus->isChecked() && panel->width()>0 && _p->playlist->width()>0 &&
                strip && !strip->isHidden();
            auto* shotSearch = _p->playlist->findChild<QLineEdit*>("PlaylistSearch");
            playbackInteractionKey(viewer, Qt::Key_Slash);
            const bool searchFocused = shotSearch && focusWidget()==shotSearch;
            viewer->setFocus();
            add("Review panel close restore focus Escape and slash search", closed && reopened && focused && unfocused && searchFocused,
                {{"closed",closed},{"reopened",reopened},{"focused",focused},{"restored",unfocused},{"search",searchFocused}});
            auto* ev = viewer->findChild<QLineEdit*>("ViewerExposure");
            const float initialEV = _p->ocioManager ? _p->ocioManager->exposure() : 0.f;
            bool evCommit = false, evCancel = false;
            QString evInput, evCommitted;
            if (ev && _p->ocioManager && ev->isEnabled()) {
                ev->setFocus();
                ev->selectAll();
                ev->insert(QStringLiteral("0.75"));
                evInput = ev->text();
                playbackInteractionKey(ev,Qt::Key_Return);
                evCommitted = ev->text();
                evCommit = std::abs(_p->ocioManager->exposure() - .75f) < .001f;
                ev->setFocus();
                ev->selectAll();
                ev->insert(QStringLiteral("-1.5"));
                playbackInteractionKey(ev, Qt::Key_Escape);
                evCancel = ev->text() == QStringLiteral("0.75") && std::abs(_p->ocioManager->exposure() - .75f) < .001f;
                _p->ocioManager->setExposure(initialEV);
            }
            auto* volume = bar->findChild<QSlider*>("PlaybackBarInlineVolume");
            const float beforeVolume = playback->getVolume();
            if (volume) volume->setValue(420);
            settlePlaybackInteraction(90);
            const bool slider = volume && std::abs(playback->getVolume()-.42f)<.002f;
            playback->setVolume(beforeVolume);
            auto* first = bar->findChild<QToolButton*>("PlaybackBarGotoStart");
            auto* last = bar->findChild<QToolButton*>("PlaybackBarGotoEnd");
            playback->seekToFrame(noteFrame);
            settlePlaybackInteraction(40);
            service->selectAnnotation(id);
            const bool selectedBeforeSeek = selected(id) && sourceFrame() == noteFrame && noteFrame != 0;
            const int beforeDelete = service->count();
            if (first) first->click();
            // A paused native seek commits before the next Qt frame notification.
            // Send Delete in that very event turn, then check normal idle delivery.
            const bool atStart = first && sourceFrame()==0;
            const bool nativeReadback = playback->currentFrame() == 0;
            const bool beforeNotification = !service->selectedAnnotationId().isEmpty();
            playbackInteractionKey(this, Qt::Key_Delete);
            const bool preserved = service->count() == beforeDelete && _annoMgr->get(id);
            if (!preserved && !_annoMgr->get(id)) service->undo();
            playback->seekToFrame(noteFrame);
            settlePlaybackInteraction(160);
            service->selectAnnotation(id);
            if (first) first->click();
            QElapsedTimer selectionWait;
            selectionWait.start();
            while (!service->selectedAnnotationId().isEmpty() && selectionWait.elapsed() < 1000)
                settlePlaybackInteraction(20);
            const bool released = service->selectedAnnotationId().isEmpty();
            playbackInteractionKey(this, Qt::Key_Delete);
            settlePlaybackInteraction(50);
            const bool safeAfterTick = service->count() == beforeDelete && _annoMgr->get(id);
            add("Review seek releases the previous frame's delete target",
                selectedBeforeSeek && atStart && nativeReadback && preserved && released && safeAfterTick,
                {{"selectedBeforeSeek",selectedBeforeSeek},{"from",noteFrame},{"atStart",atStart},
                 {"beforeNotification",beforeNotification},{"nativeReadback",nativeReadback},{"released",released},
                 {"before",beforeDelete},{"after",service->count()},{"immediate",preserved},{"afterTick",safeAfterTick}});
            if (!safeAfterTick && !_annoMgr->get(id)) service->undo();
            if (last) last->click();
            settlePlaybackInteraction(60);
            const bool atEnd = last && sourceFrame()==playback->totalFrames()-1;
            add("Review exposure edit cancel inline volume and endpoints", evCommit && evCancel && slider && atStart && atEnd,
                {{"commit",evCommit},{"cancel",evCancel},{"volume",slider},{"start",atStart},{"end",atEnd},
                 {"input",evInput},{"updated",evCommitted},{"enabled",ev && ev->isEnabled()}});
            playback->seekToFrame(noteFrame);
            settlePlaybackInteraction(60);
            service->selectAnnotation(id);
            panel->selectById(id);
        } else {
            add("Review workspace interaction preconditions", false);
        }
        auto* remove = panel->findChild<QPushButton*>("annotationDeleteSelected");
        if (remove && edited && service->selectedAnnotationId() == id) remove->click();
        const bool removed = edited && remove && commentForId().isEmpty() &&
            service->selectedAnnotationId().isEmpty();
        if (service) service->selectAnnotation(selection);
        // Inspect before yielding to Qt. A deferred delete must not leave
        // the previous card in the active hit map or the captured image.
        const bool clean = removed && service->count() == originalIds.size() && visibleCards() == originalIds;
        const auto cleared = QDir(evidence).filePath(QStringLiteral("review_cleared.png"));
        const bool captured = !evidence.isEmpty() && panel->grab().save(cleared);
        add("Review cards update immediately after edit and delete", cardsFit && clean && captured,
            {{"startedClean",startedClean},{"edited",edited},{"cardsFit",cardsFit},
             {"removed",removed},{"clean",clean},{"capture",cleared},{"widths",measured}});
        if (service && !clean) {
            service->replaceAnnotations(originalNotes);
            service->selectAnnotation(selection);
        }
        toolbar->setColor(previousColor);
        toolbar->setTool(previousTool);
        panel->setCurrentTab(previousTab);
        toolbar->setVisible(!toolbarHidden);
        _p->leftVisible = previousLeft;
        _p->rightVisible = previousRight;
        _p->activeSidePanel = previousActive;
        resize(previousWindow);
        _applyAdaptiveSidePanelLayout(true);
        _p->horzSplitter->setSizes(previousSizes);
        settlePlaybackInteraction(50);
        add("Review toolbar controls stay reachable across splitter widths", fit, {{"widths",measured}});
        add("Review restores the initial sidebars and current title",
            _p->topBar->rightButton()->isChecked() == previousRight &&
            _p->topBar->leftButton()->isChecked() == previousLeft &&
            title->accessibleName() == QFileInfo(_p->currentPath).fileName(),
            {{"left", previousLeft}, {"right", previousRight}, {"title", title->accessibleName()}});
    } else {
        add("Review card click selects and seeks to the annotated frame", false);
        add("Review panel adds and edits exactly once", false);
        add("Review cards update immediately after edit and delete", false);
        add("Review toolbar controls stay reachable across splitter widths", false);
    }

#if CGPLAY_HAS_TLRENDER
    // Injectable long-GOP 8K30, 300-frame HEVC fixture. The media clock
    // alone advanced normally even when the previously decoded image froze.
    const auto heavyInput = qEnvironmentVariable("CGPLAY_SMOKE_HEVC_SEEK_VIDEO");
    if (!heavyInput.isEmpty()) {
        const auto heavyPath = QFileInfo(heavyInput).absoluteFilePath();
        openFile(heavyPath);
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000 && (_p->mediaProbeJob || _p->autoPlayPending))
            settlePlaybackInteraction(20);
        auto native = playback->player();
        auto* display = _p->viewer ? _p->viewer->viewport() : nullptr;
        const bool loaded = native && display && playback->isValid() && _pausedSeekCache &&
            QFileInfo(playback->currentPath()).absoluteFilePath() == heavyPath &&
            playback->totalFrames() >= 270 && std::abs(playback->fps() - 30.) < .1;
        add("Large HEVC seek fixture opens", loaded);
        if (loaded) {
            const auto* controller = dynamic_cast<PlaybackController*>(playback);
            auto* application = qobject_cast<Application*>(qApp);
            const auto hw = application ? application->hwDecodeManager() : nullptr;
            const bool requested = controller && controller->hardwareDecodeRequested();
            add("HEVC decoder policy follows the selected preference", controller && hw &&
                requested == hw->shouldTryHardware("hevc", "yuv420p10le", 7680, 4320),
                {{"requested", requested}, {"preference", hw ? hw->requestedAccelName() : QString()}});
            playback->setSpeed(playback->fps());
            playback->pause();
            const auto saved = native->getCacheOptions();
            const auto displayed = [&] {
                return display->benchmarkDiagnostics()["last_drawn_source_seconds"].toDouble(-1.);
            };
            timer.restart();
            playback->seekToFrame(120);
            const auto paused = native->getCacheOptions();
            while (timer.elapsed() < 16000 && std::abs(displayed() * playback->fps() - 120.) >= .5)
                settlePlaybackInteraction(15);
            const bool exact = std::abs(displayed() * playback->fps() - 120.) < .5;
            add("Uncached paused HEVC seek prioritizes the target",
                exact && paused.readBehind == 0.F && paused.videoGB < saved.videoGB,
                {{"targetFrame", 120}, {"seekMs", double(timer.elapsed())}, {"targetDrawn", exact}});
            settlePlaybackInteraction(1500);
            const double initial = display->benchmarkDiagnostics()["drawn_source_frame_changes"].toDouble();
            playback->forward();
            double maxLag = 0.;
            timer.restart();
            while (timer.elapsed() < 3600) {
                settlePlaybackInteraction(80);
                maxLag = std::max(maxLag, std::abs(displayed() - native->getCurrentTime().to_seconds()));
            }
            const double changes = display->benchmarkDiagnostics()["drawn_source_frame_changes"].toDouble() - initial;
            add("HEVC output follows playback after holding a distant frame",
                changes >= 54 && maxLag < .5 && native->getCacheOptions() == saved,
                {{"sourceFrameChanges", changes}, {"maxClockGapSeconds", maxLag},
                 {"cacheRestored", native->getCacheOptions() == saved}});
            if (qEnvironmentVariableIsSet("CGPLAY_CHECK_CACHE_GROWTH")) {
                QJsonArray samples;
                for (int i = 0; i < 30; ++i) {
                    settlePlaybackInteraction(1000);
                    samples.append(native->getCacheOptions().videoGB);
                }
                add("HEVC prefetch resumes after temporary seek window",
                    native->getCacheOptions().videoGB > saved.videoGB,
                    {{"initial", saved.videoGB}, {"samplesGB", samples}});
                native->setCacheOptions(saved);
            }
            playback->pause();
            playback->seekToFrame(10);
            const bool pending = native->getCacheOptions().readBehind == 0.F;
            auto chosen = saved;
            chosen.readBehind = 4.F / float(playback->fps());
            native->setCacheOptions(chosen);
            playback->forward();
            settlePlaybackInteraction(120);
            add("A manual cache change during a paused seek takes precedence",
                pending && native->getCacheOptions() == chosen);
            playback->pause();
            native->setCacheOptions(saved);
            native.reset();
            openFile(heavyPath == mediaPath ? otherVideo : mediaPath);
            timer.restart();
            while (timer.elapsed() < 20000 && (_p->mediaProbeJob || _p->autoPlayPending))
                settlePlaybackInteraction(20);
            add("Media switch releases paused HEVC seek observers",
                !_pausedSeekCache && playback->isValid() && playback->currentPath() != heavyPath &&
                controller && !controller->hardwareDecodeRequested());
        }
    }
#endif

    playback->pause();
    playback->setVolume(savedVolume);
    playback->setMute(savedMute);
    playback->setLoop(savedLoop);
    playback->setSpeed(playback->fps() * savedSpeed);
    bar->setNavigationStep(savedNavigationSeconds, savedNavigationAmount);
    bar->setDisplaySeconds(savedDisplaySeconds);
    timeline->setDisplaySeconds(savedDisplaySeconds);
    return results;
}

} // namespace cgplay
