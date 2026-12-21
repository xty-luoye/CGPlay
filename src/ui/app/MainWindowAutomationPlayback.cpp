#include "ApplicationInternal.h"
#include "common/jobs/JobSystem.h"
#include "playback/api/Timecode.h"

#include "../viewer/TlViewport.h"
#include <QListWidget>
#include <QOpenGLWidget>
#include <QDoubleSpinBox>
#include <QDialogButtonBox>
#include <QCompleter>
#include <QComboBox>
#include <QCheckBox>
#include <QAbstractProxyModel>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QEventLoop>
#include <QImage>
#include <QPainter>
#include <QJsonDocument>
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
    const QString fixtureRoot=qEnvironmentVariable("CGPLAY_INSPECTION_FIXTURES");
    if (!fixtureRoot.isEmpty() && qApp->property("cgplay.automationBackground").toBool() && _p->userSettings &&
        _p->userSettings->application().startsWith(QStringLiteral("CGPlayAutomation_"))) {
        const QDir output(qEnvironmentVariable("CGPLAY_SMOKE_EVIDENCE_DIR"));
        const auto group=qEnvironmentVariable("CGPLAY_INSPECTION_PART");
        auto runPart=[&](const char* name){return group.isEmpty() || group==QString::fromLatin1(name);};
        auto fixture=[&](const char* name){return QDir(fixtureRoot).filePath(QString::fromLatin1(name));};
        auto saveWidget=[&](QWidget* widget, const QString& name) {
            return widget && widget->grab().save(output.filePath(name+QStringLiteral(".png")));
        };
        auto until=[](const std::function<bool()>& condition) {
            QElapsedTimer clock;clock.start();
            while (!condition() && clock.elapsed()<15000) settlePlaybackInteraction(30);
            return condition();
        };
        auto action=[&](const char* id){
            auto* a=findChild<QAction*>(QString::fromLatin1(id));
            if (!a || !a->isEnabled()) return false;
            a->trigger();
            settlePlaybackInteraction(130);
            return true;
        };
        auto media=[&](const char* file) {
            const auto path=fixture(file);
            openFile(path);
            const bool ready=until([&]{
                return playback->isValid() && QFileInfo(playback->currentPath()).fileName()==QFileInfo(path).fileName() &&
                    viewer->viewport() && viewer->viewport()->hasDrawnSourceFrame();
            });
            playback->pause();
            settlePlaybackInteraction(240);
            return ready;
        };
        playback->pause();
        playback->setMute(true);
#ifdef CGPLAY_SHOT_IO
        if (runPart("shot")) {
            const bool haveMovie=media("RobotPlate.mov");
            playback->seekToFrame(32);
            settlePlaybackInteraction(280);
            const auto original = playback->currentPath();
            const bool command = action("OpenShotWorkspace");
            auto* initialWorkspace = findChild<QDialog*>("ShotWorkspace");
            add("Open 3D inspector from File menu",command && initialWorkspace && initialWorkspace->isVisible() &&
                saveWidget(initialWorkspace,"empty-shot"));
            openFile(fixture("RobotShot.abc"));
            auto* workspace = findChild<QDialog*>("ShotWorkspace");
            if (!workspace) { add("3D workspace opens from file",false); return results; }
            auto* canvas=workspace->findChild<QOpenGLWidget*>("ShotCanvas");
            auto* status=workspace->findChild<QLabel*>("ShotStatus");
            auto* line=workspace->findChild<QSlider*>("ShotTimeline");
            auto* frame=workspace->findChild<QSpinBox*>("ShotFrame");
            auto* camera=workspace->findChild<QComboBox*>("ShotCamera");
            auto* mode=workspace->findChild<QComboBox*>("ShotCompare");
            auto* shift=workspace->findChild<QSpinBox*>("ShotOffset");
            auto shot = [&](const char* label, bool ok) {
                settlePlaybackInteraction(125);
                // QWidget::grab can put an OpenGL surface behind or in front
                // of its own overlays. Capture the resolved framebuffer once.
                auto complete = workspace->grab();
                const auto native = canvas->grabFramebuffer();
                QPainter capture(&complete);
                capture.drawImage(QRect(canvas->mapTo(workspace,QPoint()),canvas->size()),native);
                capture.end();
                const bool saved = complete.save(output.filePath(QString::fromLatin1(label)+".png")) &&
                    native.save(output.filePath(QString::fromLatin1(label)+"_gl.png"));
                add(QStringLiteral("Shot ") + label,ok && saved && canvas->isValid(),
                    {{"info",status->text()},{"camera",camera->currentText()},{"frame",frame->value()},
                     {"range",line->maximum()},{"mode",mode->currentIndex()}});
            };
            auto load = [&](const char* id,const char* file) {
                auto* edit=workspace->findChild<QLineEdit*>(id);
                edit->setText(fixture(file));
                QMetaObject::invokeMethod(edit,"returnPressed");
                settlePlaybackInteraction(100);
                return until([&]{return !status->text().startsWith(QStringLiteral("读取"));});
            };
            shot("abc",until([&]{return line->maximum()==47 && camera->currentIndex()==1;}) &&
                status->text().contains("17208") && status->text().contains("46.0 mm"));
            auto* gate=workspace->findChild<QComboBox*>("ShotGate");
            const auto nativeGate=canvas->grabFramebuffer();
            gate->setCurrentIndex(5);
            shot("vertical",gate->isEnabled() && until([&]{return canvas->grabFramebuffer()!=nativeGate &&
                workspace->findChild<QPushButton*>("ShotScan")->isEnabled() &&
                status->text().contains(QStringLiteral("画内顶点"));}) &&
                std::abs(gate->currentData().toDouble()-9./16.)<1e-6);
            line->setValue(14);
            until([&]{return status->text().startsWith(QStringLiteral("15 / 48"));});
            workspace->findChild<QPushButton*>("ShotAnchor")->click();
            shot("anchor",haveMovie && until([&]{return status->text().contains(QStringLiteral("参考片第 33 帧"));}) &&
                 shift->value()==18 && line->value()==14 && playback->currentFrame()==32);
            bool loaded=load("ShotMovie","RobotPlate.mov");
            line->setValue(23);
            shot("paired",loaded && until([&]{return status->text().contains(QStringLiteral("参考片第 24 帧"));}) &&
                mode->currentIndex()==1 && status->text().contains("49.4 mm"));
            auto reference=canvas->grabFramebuffer();
            mode->setCurrentIndex(2);shot("overlay",true);
            mode->setCurrentIndex(3);shot("wipe",canvas->grabFramebuffer()!=reference);
            auto* blend=workspace->findChild<QSlider*>("ShotBlend");
            auto wipeDrag=[&](QEvent::Type kind,double fraction,Qt::MouseButton button,Qt::MouseButtons held) {
                const QPointF where(canvas->width()*(.5+(fraction-.5)*.7),canvas->height()*.5);
                QMouseEvent e(kind,where,canvas->mapToGlobal(where),button,held,Qt::NoModifier);
                QApplication::sendEvent(canvas,&e);
            };
            wipeDrag(QEvent::MouseButtonPress,.5,Qt::LeftButton,Qt::LeftButton);
            wipeDrag(QEvent::MouseMove,.83,Qt::NoButton,Qt::LeftButton);
            wipeDrag(QEvent::MouseButtonRelease,.83,Qt::LeftButton,Qt::NoButton);
            add("Wipe responds to a drag over the image",blend->value()>70 && blend->value()<90);
            blend->setValue(20);
            const auto twenty=canvas->grabFramebuffer();
            blend->setValue(85);
            const auto eighty=canvas->grabFramebuffer();
            auto* safe=workspace->findChild<QCheckBox*>("ShotSafe");
            safe->click();
            add("Shot wipe position and safety guides redraw",twenty!=eighty && eighty!=canvas->grabFramebuffer());
            safe->click();blend->setValue(60);
            mode->setCurrentIndex(4);shot("plate_only",!blend->isEnabled());
            mode->setCurrentIndex(3);
            shift->setValue(3);
            shot("offset",until([&]{return status->text().contains(QStringLiteral("参考片第 27 帧"));}));
            line->setValue(47);
            shot("out_of_range",until([&]{return status->text().contains(QStringLiteral("超出范围"));}));
            shift->setValue(0);
            mode->setCurrentIndex(1);
            shot("end",until([&]{return status->text().contains(QStringLiteral("参考片第 48 帧"));}) &&
                canvas->grabFramebuffer()!=reference && status->text().contains("53.0 mm"));
            auto* outside=workspace->findChild<QCheckBox*>("ShotOutside");
            outside->click();
            settlePlaybackInteraction();
            const auto mask=canvas->grabFramebuffer().convertToFormat(QImage::Format_RGB32);
            int hot=0,cold=0;
            for(int y=0;y<mask.height();++y) {
                const auto* px=reinterpret_cast<const QRgb*>(mask.constScanLine(y));
                for(int x=0;x<mask.width()/2;++x) {
                    if (qRed(px[x])>180 && qGreen(px[x])<100 && qBlue(px[x])<40) ++hot;
                    if (qBlue(px[x])>130 && qRed(px[x])>80 && qRed(px[x])<qBlue(px[x])) ++cold;
                }
            }
            shot("outside",hot>500 && cold>100 && !mode->isEnabled() &&
                status->text().contains(QStringLiteral("完全出框 17")));
            outside->click();
            add("Shot restores camera comparison after reviewing outside",mode->isEnabled() &&
                mode->currentIndex()==1 && camera->currentIndex()==1 && frame->value()==48,{{"orange",hot},{"normal",cold}});
            auto* scan=workspace->findChild<QPushButton*>("ShotScan");
            auto* csv=workspace->findChild<QPushButton*>("ShotCsv");
            auto* findings=workspace->findChild<QComboBox*>("ShotFindings");
            auto* filter=workspace->findChild<QLineEdit*>("ShotMeshFilter");
            scan->click();
            const bool inspected=until([&]{return csv->isEnabled();});
            shot("scan",inspected && !gate->isEnabled() && findings->count()>=3);
            workspace->setProperty("automationCsv",output.filePath("framing.csv"));
            csv->click();
            QFile sheet(output.filePath("framing.csv"));
            auto rows=sheet.open(QIODevice::ReadOnly) ? sheet.readAll().trimmed().split('\n') : QList<QByteArray>();
            add("Shot 48 samples include start, paired time and 17 fully outside at end",
                rows.size()==49 && rows[1].startsWith("1,1,35,0,") && rows[24].startsWith("24,24,35,0,") &&
                rows[48].startsWith("48,48,35,17,") && rows[48].endsWith("mesh_out"),
                {{"groups",findings->count()-1},{"last",QString::fromUtf8(rows.value(48))}});
            if (findings->count()>1) {
                findings->setCurrentIndex(1);
                QMetaObject::invokeMethod(findings,"activated",Q_ARG(int,1));
            }
            const int firstFinding=1+findings->currentData().toInt();
            shot("first_clip",findings->count()>1 && until([&]{
                return frame->value()==firstFinding && status->text().contains(QStringLiteral("参考片第 %1 帧").arg(firstFinding));}));
            auto* trail=workspace->findChild<QCheckBox*>("ShotTrajectory");
            const auto* suggestions=filter->completer();
            const bool named=suggestions && suggestions->filterMode()==Qt::MatchContains &&
                suggestions->model()->rowCount()>=35;
            filter->setText("Beacon");
            const bool matched=until([&]{return scan->isEnabled() && status->text().contains(QStringLiteral("匹配 1 个"));});
            scan->click();
            const bool traced=until([&]{return csv->isEnabled() && trail && trail->isEnabled();});
            workspace->setProperty("automationCsv",output.filePath("beacon.csv"));
            csv->click();
            line->setValue(23);
            const bool position=until([&]{return status->text().contains(QStringLiteral("参考片第 24 帧"));});
            const auto plain=canvas->grabFramebuffer();
            if (trail) trail->click();
            const auto plotted=canvas->grabFramebuffer();
            const auto half=plotted.width()/2;
            shot("trajectory",named && matched && traced && position &&
                plain.copy(0,0,half,plotted.height())!=plotted.copy(0,0,half,plotted.height()) &&
                plain.copy(half,0,half,plotted.height())!=plotted.copy(half,0,half,plotted.height()));
            auto option=[&](const char* key,const QString& file=QString()) {
                auto* options=workspace->findChild<QToolButton*>("ShotOptions");
                if (!options || !options->menu()) return false;
                QMetaObject::invokeMethod(options->menu(),"aboutToShow");
                auto* command=options->findChild<QAction*>(key);
                if (!command || !command->isEnabled()) return false;
                workspace->setProperty("automationShotOutput",file);
                command->trigger();
                return true;
            };
            const bool still=option("ShotSaveStill",output.filePath("trajectory-proof.png"));
            const QImage proof(output.filePath("trajectory-proof.png"));
            add("Export viewport and frame legend to PNG",still && !proof.isNull() &&
                proof.width()==plotted.width() && proof.height()>plotted.height() &&
                proof.copy(0,0,proof.width(),plotted.height()).convertToFormat(QImage::Format_RGB32)==
                    plotted.convertToFormat(QImage::Format_RGB32));
            mode->setCurrentIndex(2);
            line->setValue(33);
            shot("path_overlay",until([&]{return status->text().contains(QStringLiteral("参考片第 34 帧"));}) &&
                trail && trail->isChecked());
            mode->setCurrentIndex(1);
            filter->setText("NO_MATCH");
            const bool reset=!csv->isEnabled() && !findings->isEnabled() && until([&]{return scan->isEnabled();});
            scan->click();
            add("Shot object filter detects no matches and clears stale data",reset && trail && !trail->isChecked() &&
                until([&]{return csv->isEnabled();}) && findings->itemText(1).contains(QStringLiteral("没有匹配")));
            filter->clear();
            until([&]{return scan->isEnabled();});
            scan->click();scan->click();
            add("Shot cancellation releases model reader",until([&]{return scan->text()==QStringLiteral("扫描全片");}) &&
                !csv->isEnabled() && !findings->isEnabled());
            auto* rate=workspace->findChild<QDoubleSpinBox*>("ShotRate");
            rate->setValue(48.);
            add("Shot sample rate keeps real duration",line->maximum()==94 && line->value()==66 &&
                until([&]{return scan->isEnabled() && status->text().contains(QStringLiteral("参考片第 34 帧"));}) &&
                !csv->isEnabled());
            rate->setValue(24.);
            settlePlaybackInteraction(180);
            loaded=load("ShotModel","RobotShot.fbx");
            frame->setValue(24);
            shot("fbx",loaded && until([&]{return status->text().contains(QStringLiteral("参考片第 24 帧"));}) &&
                camera->currentText().contains("Shot_Cam") && status->text().contains("49.4 mm"));
            loaded=load("ShotModel","Sleeve.fbx");
            line->setValue(0);
            settlePlaybackInteraction(180);
            const auto straight=canvas->grabFramebuffer();
            line->setValue(18);
            shot("skin",loaded && until([&]{return status->text().contains(QStringLiteral("参考片第 19 帧"));}) &&
                line->maximum()==23 && camera->currentText().contains("OffsetCamera") && canvas->grabFramebuffer()!=straight);
            loaded=load("ShotModel","ArmOnly.abc") && load("ShotCameraFile","CameraOnly.abc");
            line->setValue(23);
            shot("separate",loaded && until([&]{return status->text().contains(QStringLiteral("参考片第 24 帧"));}) &&
                camera->currentText().contains("Shot_Cam"));
            workspace->findChild<QCheckBox*>("ShotWire")->click();
            mode->setCurrentIndex(2);
            shot("wire",canvas->grabFramebuffer()!=reference);
            auto* play=workspace->findChild<QPushButton*>("ShotPlay");
            line->setValue(0);
            play->click();
            const bool advanced=until([&]{return frame->value()>=5 && status->text().contains(QStringLiteral("参考片第"));});
            if (play->text()==QStringLiteral("暂停")) play->click();
            settlePlaybackInteraction(130);
            const int held=frame->value();
            settlePlaybackInteraction(180);
            add("Shot playback advances and pause holds",advanced && held==frame->value() && held>1);
            workspace->findChild<QPushButton*>("ShotPrevious")->click();
            const bool stepped=frame->value()==held-1;
            workspace->findChild<QPushButton*>("ShotNext")->click();
            workspace->findChild<QPushButton*>("ShotCenter")->click();
            shot("free",stepped && frame->value()==held && camera->currentIndex()==0);
            load("ShotModel","Invalid.abc");
            add("Shot malformed archive keeps the previous model",status->text().contains(QStringLiteral("未替换")) &&
                workspace->findChild<QLineEdit*>("ShotModel")->text().endsWith("ArmOnly.abc"));
            loaded=load("ShotModel","Triangle.obj");
            shot("obj",loaded && status->text().contains(QStringLiteral("1 个三角形")));
            auto* modelField=workspace->findChild<QLineEdit*>("ShotModel");
            auto* lensField=workspace->findChild<QLineEdit*>("ShotCameraFile");
            auto* movieField=workspace->findChild<QLineEdit*>("ShotMovie");
            auto pick=[&](const char* key,const char* file) {
                workspace->setProperty("automationShotFile",fixture(file));
                auto* button=workspace->findChild<QPushButton*>(key);
                if (!button || !button->isEnabled()) return false;
                button->click();
                return until([&]{return !status->text().startsWith(QStringLiteral("读取"));});
            };
            const bool invalidLens=pick("ShotOpenCamera","Triangle.obj");
            add("Reject empty camera selection without losing pose",invalidLens &&
                lensField->text().endsWith("CameraOnly.abc") && status->text().contains(QStringLiteral("未替换")));
            auto detach=[&](QLineEdit* field) {
                field->clear();
                QMetaObject::invokeMethod(field,"returnPressed");
                settlePlaybackInteraction(160);
            };
            detach(lensField);
            detach(movieField);
            const bool detached=camera->count()==1 && !mode->isEnabled() && !shift->isEnabled();
            const bool viaPicker=pick("ShotOpenModel","ArmOnly.abc") && pick("ShotOpenCamera","CameraOnly.abc") &&
                pick("ShotOpenMovie","RobotPlate.mov");
            add("Three source pickers, detach and reload",detached && viaPicker && until([&]{
                return camera->currentText().contains("Shot_Cam") && line->maximum()==47 &&
                    status->text().contains("17208") && status->text().contains(QStringLiteral("参考片第 1 帧"));}));
            auto bundle=[&](QWidget* target,bool cameraFirst) {
                detach(lensField);detach(movieField);detach(modelField);
                QMimeData mime;
                const auto a=QUrl::fromLocalFile(fixture("ArmOnly.abc"));
                const auto b=QUrl::fromLocalFile(fixture("CameraOnly.abc"));
                mime.setUrls({QUrl::fromLocalFile(fixture("RobotPlate.mov")),cameraFirst ? b : a,cameraFirst ? a : b});
                QDragEnterEvent enter(target->rect().center(),Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
                QApplication::sendEvent(target,&enter);
                QDropEvent drop(QPointF(target->rect().center()),Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
                QApplication::sendEvent(target,&drop);
                return enter.isAccepted() && drop.isAccepted() && until([&]{
                    return modelField->text().endsWith("ArmOnly.abc") && lensField->text().endsWith("CameraOnly.abc") &&
                        movieField->text().endsWith("RobotPlate.mov") && camera->currentText().contains("Shot_Cam") &&
                        status->text().contains(QStringLiteral("参考片第 1 帧")) && status->text().contains("17208");
                });
            };
            add("Main viewer drop loads MOV then external camera and geometry",bundle(viewer,true));
            add("3D inspector drop loads MOV then geometry and external camera",bundle(workspace,false));
            detach(lensField);
            const bool dense=pick("ShotOpenModel","DenseSurface.obj") && until([&]{return status->text().contains("293378");});
            const auto firstDense=canvas->grabFramebuffer();
            QElapsedTimer clock;clock.start();
            for (int i=0;i<240;++i) line->setValue(i*7%48);
            line->setValue(41);
            const qint64 issueMs=clock.elapsed();
            const bool denseResult=until([&]{return status->text().contains(QStringLiteral("参考片第 42 帧"));});
            const auto lastDense=canvas->grabFramebuffer();
            const int split=lastDense.width()/2;
            add("Dense static mesh survives scrub burst with latest MOV frame",dense && denseResult &&
                firstDense.copy(0,0,split,lastDense.height())==lastDense.copy(0,0,split,lastDense.height()) &&
                firstDense.copy(split,0,split,lastDense.height())!=lastDense.copy(split,0,split,lastDense.height()) &&
                line->value()==41 && issueMs<1000 && saveWidget(workspace,"dense"),
                {{"requests",241},{"issueMs",issueMs},{"elapsedMs",clock.elapsed()},{"status",status->text()}});
            // Copy the synthetic sources, then relocate the entire bundle.
            QDir bundleDir(output.filePath("review-assets"));
            QDir movedDir(output.filePath(QStringLiteral("移动后")));
            output.mkpath(bundleDir.path());output.mkpath(movedDir.path());
            bool copied=true;
            for (const auto* name : {"RobotShot.abc","RobotPlate.mov","CameraOnly.abc"}) {
                copied=QFile::copy(fixture(name),bundleDir.filePath(name)) && copied;
                copied=QFile::copy(fixture(name),movedDir.filePath(name)) && copied;
            }
            auto loadAsset=[&](const char* key,const char* name) {
                workspace->setProperty("automationShotFile",bundleDir.filePath(name));
                workspace->findChild<QPushButton*>(key)->click();
                return until([&]{return !status->text().startsWith(QStringLiteral("读取")) &&
                    status->text().contains(QStringLiteral("三角形"));});
            };
            workspace->findChild<QCheckBox*>("ShotWire")->setChecked(false);
            const bool sources=copied && loadAsset("ShotOpenModel","RobotShot.abc") &&
                loadAsset("ShotOpenMovie","RobotPlate.mov");
            line->setValue(23);
            filter->setText("Beacon");
            const bool ready=sources && until([&]{return status->text().contains(QStringLiteral("参考片第 24 帧")) &&
                status->text().contains(QStringLiteral("匹配 1 个"));});
            const QString demo=bundleDir.filePath("RobotReview.cgshot");
            add("Save portable camera and plate setup",ready && option("ShotSaveSetup",demo) &&
                QFileInfo(demo).size()>100 && status->text().contains(QStringLiteral("已保存")));
            const bool ext=loadAsset("ShotOpenCamera","CameraOnly.abc");
            const bool setUnits=option("ShotUnits2") && until([&]{return scan->isEnabled();});
            auto* sourceClock=workspace->findChild<QAction*>("ShotSceneTime");
            const auto scaled=canvas->grabFramebuffer();
            bool allUnits=setUnits && option("ShotSceneTime");
            for (const auto* key : {"ShotUnits1","ShotUnits3","ShotUnits4","ShotUnits5","ShotUnits6","ShotUnits0"})
                allUnits=option(key) && until([&]{return scan->isEnabled();}) && allUnits;
            add("External camera timeline and scale choices update projection",ext && allUnits && sourceClock &&
                sourceClock->isChecked() && canvas->grabFramebuffer()!=scaled);
            mode->setCurrentIndex(3);blend->setValue(47);line->setValue(17);shift->setValue(3);
            const auto local=bundleDir.filePath("Offset.cgshot");
            const auto moved=movedDir.filePath("Offset.cgshot");
            const bool offsetReady=until([&]{return status->text().contains(QStringLiteral("参考片第 21 帧"));});
            const bool wrote=offsetReady && option("ShotSaveSetup",local) && QFile::copy(local,moved);
            QFile layoutFile(moved);
            const auto json=layoutFile.open(QIODevice::ReadOnly) ? layoutFile.readAll() : QByteArray();
            layoutFile.close();
            shift->setValue(0);mode->setCurrentIndex(1);line->setValue(4);filter->clear();
            detach(lensField);
            const bool openedSetup=option("ShotLoadSetup",moved);
            const bool relocated=until([&]{return modelField->text().contains(QStringLiteral("移动后")) &&
                status->text().contains(QStringLiteral("参考片第 21 帧"));});
            add("Relocate setup with external camera, MOV offset and wipe",wrote && openedSetup && relocated &&
                !json.contains(fixtureRoot.toUtf8()) && !json.contains(":/") && !json.contains("../") &&
                frame->value()==18 && shift->value()==3 && blend->value()==47 && mode->currentIndex()==3 &&
                filter->text()=="Beacon" && sourceClock->isChecked() && lensField->text().endsWith("CameraOnly.abc"));
            auto badSetup=[&](const QString& file) {
                QFile damaged(movedDir.filePath("bad.cgshot"));
                auto obj=QJsonDocument::fromJson(json).object();
                obj["model"]=file;
                if (!damaged.open(QIODevice::WriteOnly) || damaged.write(QJsonDocument(obj).toJson())<=0) return false;
                damaged.close();
                openFile(damaged.fileName());
                return until([&]{return status->text().contains(QStringLiteral("未替换"));}) &&
                    frame->value()==18 && modelField->text().endsWith("RobotShot.abc") && shift->value()==3;
            };
            add("Broken or nonlocal setup keeps the previous comparison",badSetup("missing.abc") &&
                badSetup("../review-assets/RobotShot.abc") && badSetup(fixture("RobotShot.abc")));
            openFile(demo);
            const bool restoredDemo=until([&]{return lensField->text().isEmpty() &&
                status->text().contains(QStringLiteral("参考片第 24 帧"));});
            shot("reopened",restoredDemo && mode->currentIndex()==1 && filter->text()=="Beacon");
            const int mainFrame=playback->currentFrame();
            canvas->setFocus();
            playbackInteractionKey(canvas,Qt::Key_Home);
            const bool home=line->value()==0;
            playbackInteractionKey(canvas,Qt::Key_Right);
            const bool next=line->value()==1;
            playbackInteractionKey(canvas,Qt::Key_Left);
            const bool prev=line->value()==0;
            playbackInteractionKey(canvas,Qt::Key_Space);
            const bool advancedByKey=until([&]{return line->value()>2;});
            playbackInteractionKey(canvas,Qt::Key_Space);
            const bool pausedByKey=play->text()==QStringLiteral("播放");
            playbackInteractionKey(canvas,Qt::Key_End);
            add("3D local Space Left Right Home End preserve player position",home && next && prev &&
                advancedByKey && pausedByKey && line->value()==47 && playback->currentFrame()==mainFrame,
                {{"home",home},{"next",next},{"previous",prev},{"play",advancedByKey},{"paused",pausedByKey}});
            workspace->close();
            settlePlaybackInteraction();
            add("Shot tools preserve main timeline",playback->isValid() && original==playback->currentPath());
        }
#endif
        if (runPart("color")) {
            bool ready=media("Channels.exr");
            auto* grade=_p->ocioManager.get();
            grade->setEnabled(false);
            grade->setExposure(0.f);grade->setGamma(1.f);
            auto* view=viewer->viewport();
            auto center=[&](const QString& name) {
                const auto image=view->grabFramebuffer();
                if (image.isNull()) return QColor();
                image.save(output.filePath(name+".png"));
                return image.pixelColor(image.width()/2,image.height()/2);
            };
            const auto color=center("rgb-original");
            add("Open RGBA floating point reference",ready && color.red()>color.green() && color.green()>color.blue(),
                {{"color",color.name()}});
            for (const auto& id:QList<QPair<QByteArray,int>>{{"ChannelR",191},{"ChannelG",115},
                {"ChannelB",32},{"ChannelA",128},{"ChannelR",191}}) {
                const bool triggered=action(id.first.constData());
                const auto c=center(id.first);
                const bool grey=std::abs(c.red()-c.blue())<3 && std::abs(c.red()-c.green())<3;
                add(QStringLiteral("Native grayscale ")+id.first,triggered && grey && std::abs(c.red()-id.second)<=3,
                    {{"color",c.name()},{"expected",id.second},{"label",viewer->inspectionLabel()}});
            }
            add("Restore RGB after channel inspection",action("ChannelRGB") && center("restore")==color);
            const bool showWhite=action("MatteWhite");
            const auto white=center("matte-white");
            const bool checker=action("MatteCheckers");
            const auto checks=view->grabFramebuffer();
            const auto checkA=checks.pixelColor(checks.width()/2,checks.height()/2);
            const auto checkB=checks.pixelColor(checks.width()/2+qRound(18*view->devicePixelRatioF()),checks.height()/2);
            add("EXR associated RGB and white background preserve alpha",showWhite && std::abs(color.red()-191)<4 &&
                std::abs(color.green()-115)<4 && std::abs(color.blue()-32)<4 && white.red()>250 &&
                std::abs(white.blue()-160)<4,{{"black",color.name()},{"white",white.name()}});
            add("Checker remains visible through matte",checker && checkA!=checkB &&
                checks.save(output.filePath("matte-checkers.png")),{{"a",checkA.name()},{"b",checkB.name()}});
            const bool alphaTest=action("ChannelA");
            const auto alpha=center("matte-alpha");
            const bool opaque=action("MatteOpaque");
            add("Single channel ignores background and raw RGB can suppress alpha",alphaTest && opaque &&
                std::abs(alpha.red()-128)<=2 && center("matte-raw")==color && action("MatteBlack") && center("matte-reset")==color);
            action("MatteWhite");
            ready=media("LightPasses.exr");
            grade->setEnabled(false);
            auto* passes=viewer->findChild<QMenu*>("ViewLayersMenu");
            if (passes) QMetaObject::invokeMethod(passes,"aboutToShow");
            const auto player=playback->player();
            const int layers=player ? int(player->getIOInfo().video.size()) : 0;
            add("Multi-layer EXR offers real passes",ready && layers>=6 && passes && passes->isEnabled(),
                {{"count",layers},{"label",viewer->inspectionLabel()}});
            const auto* matteReset=viewer->findChild<QAction*>("MatteBlack");
            add("New media clears transient background",matteReset && matteReset->isChecked());
            saveWidget(this,"exr-overview");
            const auto base=center("composite");
            if (passes && passes->isEnabled() && action("LayerSearch")) {
                auto* browser=viewer->findChild<QDialog*>("ViewLayerBrowser");
                auto* filter=browser ? browser->findChild<QLineEdit*>("LayerFilter") : nullptr;
                auto* list=browser ? browser->findChild<QListWidget*>("LayerList") : nullptr;
                if (!list || !filter) { add("Layer search available",false);return results; }
                filter->setText(QStringLiteral("Key"));
                saveWidget(browser,"layer-browser");
                const int selected=list->currentRow();
                QMetaObject::invokeMethod(filter,"returnPressed");
                settlePlaybackInteraction(420);
                const auto key=center("key-only");
                add("Filter and isolate key light",selected>0 && player->getVideoLayer()==selected &&
                    key!=base && key.red()>key.green() && key.green()>key.blue(),
                    {{"index",selected},{"color",key.name()},{"base",base.name()},{"label",viewer->inspectionLabel()}});
                filter->setText(QStringLiteral("nonexistent"));
                QMetaObject::invokeMethod(filter,"returnPressed");
                add("Empty filter leaves layer untouched",player->getVideoLayer()==selected);
                action("MatteCheckers");
                grade->setEnabled(true);
                filter->setText(QStringLiteral("normal"));
                QMetaObject::invokeMethod(filter,"returnPressed");
                settlePlaybackInteraction(300);
                auto* matteMenu=viewer->findChild<QMenu*>("ViewMatteMenu");
                add("Data layer bypass preserves color preference",grade->isEnabled() && matteMenu && !matteMenu->isEnabled() &&
                    viewer->inspectionLabel().contains(QStringLiteral("数据层")),{{"label",viewer->inspectionLabel()}});
                browser->close(); settlePlaybackInteraction();
                const bool previous=action("LayerPrev"), next=action("LayerNext");
                grade->setEnabled(false);
                const bool restored=action("LayerMain");
                const auto* checksOn=viewer->findChild<QAction*>("MatteCheckers");
                add("Resume the chosen RGB background after viewing data",matteMenu && matteMenu->isEnabled() &&
                    checksOn && checksOn->isChecked() && action("MatteBlack"));
                settlePlaybackInteraction(320);
                add("Restore main layer after browsing",previous && next && restored && player->getVideoLayer()==0 &&
                    center("main-return")==base);
                if (action("LayerMix")) {
                    auto* mix=viewer->findChild<QDialog*>("LightMixer");
                    auto* status=mix ? mix->findChild<QLabel*>("MixStatus") : nullptr;
                    if (!status) {add("Light mixer opens",false);return results;}
                    auto done=[&]{return until([&]{return !status->text().contains(QStringLiteral("正在"));});};
                    bool ok=done();
                    const auto start=status->text();
                    auto* preview=mix->findChild<QWidget*>("LightPreview");
                    auto full=preview->grab().toImage();
                    add("Additive lighting preserves HDR before display",ok && start.contains(QStringLiteral("3 层")) &&
                        start.contains(QStringLiteral("1.20")) && saveWidget(mix,"light-mix"),{{"text",start}});
                    auto* pin=mix->findChild<QPushButton*>("MixPin");
                    auto* compare=mix->findChild<QPushButton*>("MixCompare");
                    auto* split=mix->findChild<QSlider*>("MixWipe");
                    auto io=[&](const char* id,const QString& name) {
                        mix->setProperty("automationMixFile",output.filePath(name));
                        auto* button=mix->findChild<QPushButton*>(id);
                        if (!button || !button->isEnabled()) return false;
                        button->click();return true;
                    };
                    const bool savedOriginal=io("MixExport","full-mix.png");
                    if (pin) pin->click();
                    auto* solo=mix->findChild<QPushButton*>("MixSolo"+QString::number(selected));
                    auto* ev=mix->findChild<QDoubleSpinBox*>("MixEV"+QString::number(selected));
                    if (solo && ev && compare && split) {
                        compare->setChecked(false);
                        solo->click();
                        done();
                        const auto isolated=status->text();
                        auto keyImage=preview->grab().toImage();
                        ev->setValue(1.);
                        done();
                        const auto doubled=status->text();
                        add("Solo and one stop gain in scene linear",full!=keyImage && keyImage!=preview->grab().toImage() &&
                            isolated.contains("0.80") && doubled.contains("1.60") && saveWidget(mix,"light-key"),
                            {{"solo",isolated},{"doubled",doubled}});
                        compare->click();
                        split->setValue(28);
                        const auto part=preview->grab().toImage();
                        split->setValue(50);
                        add("Freeze light A and wipe over current mix B",solo->text()==QStringLiteral("独显中") &&
                            compare->text()==QStringLiteral("结束对比") && part!=preview->grab().toImage() &&
                            split->isEnabled() && saveWidget(mix,"light-wipe"));
                        const bool savedKey=io("MixExport","key-mix.png");
                        const QImage a(output.filePath("full-mix.png")),b(output.filePath("key-mix.png"));
                        add("Export displayed mix without reference or badges",savedOriginal && savedKey &&
                            a.size()==QSize(512,288) && a.size()==b.size() && a!=b && b.pixelColor(256,144).red()>244 &&
                            b.pixelColor(256,144).blue()<30);
                        compare->click();
                        const bool wrote=io("MixSave","key.cglight");
                        QFile saved(output.filePath("key.cglight"));
                        const auto raw=saved.open(QIODevice::ReadOnly) ? saved.readAll() : QByteArray();
                        QFile bad(output.filePath("broken.cglight"));
                        const auto invalid=QByteArray(raw).replace("Fill","DifferentFill");
                        const bool staged=bad.open(QIODevice::WriteOnly) && bad.write(invalid)==invalid.size();
                        bad.close();
                        add("Reject unmatched light names without partial changes",wrote && staged && !raw.isEmpty() &&
                            !raw.contains(fixtureRoot.toUtf8()) && io("MixLoad","broken.cglight") &&
                            status->text().contains(QStringLiteral("不匹配")) && ev->value()==1. && solo->isChecked());
                    } else add("Key light controls available",false);
                    mix->findChild<QPushButton*>("MixReset")->click();
                    done();
                    add("Reset exact additive preview",status->text()==start && full==preview->grab().toImage());
                    const auto lights=mix->findChildren<QCheckBox*>();
                    for (auto* box:lights) box->setChecked(false);
                    const bool none=done() && status->text().contains(QStringLiteral("至少一层"));
                    for (auto* box:lights) box->setChecked(true);
                    add("Disable all passes and recover mix",none && done() && status->text()==start);
                    QPointer<QDialog> previousMix=mix;
                    mix->close();
                    if (previousMix) QCoreApplication::sendPostedEvents(previousMix,QEvent::DeferredDelete);
                    settlePlaybackInteraction();
                } else add("Open light mixer",false);
            } else add("Layer browser opens",false);
            ready=media("FloatLighting.exr");
            grade->setEnabled(false);
            if (passes) QMetaObject::invokeMethod(passes,"aboutToShow");
            const bool openedFloat=action("LayerMix");
            auto* floating=viewer->findChild<QDialog*>("LightMixer");
            auto* floatStats=floating ? floating->findChild<QLabel*>("MixStatus") : nullptr;
            const bool floatReady=floatStats && until([&]{return !floatStats->text().contains(QStringLiteral("正在"));});
            add("Float32 light passes preserve linear energy",ready && openedFloat && floatReady &&
                floatStats->text().contains("1.20") && saveWidget(floating,"light-float"),
                {{"display",floatStats ? floatStats->text() : QString()}});
            if (floating) {
                floating->setProperty("automationMixFile",output.filePath("key.cglight"));
                floating->findChild<QPushButton*>("MixLoad")->click();
                const bool key=until([&]{return !floatStats->text().contains(QStringLiteral("正在"));});
                add("Restore half precision recipe on float32 by layer name",key && floating->isVisible() &&
                    floatStats->text().contains("1.60") && floatStats->text().contains(QStringLiteral("1 层")) &&
                    saveWidget(floating,"light-recipe"),{{"readout",floatStats->text()}});
                floating->close();settlePlaybackInteraction();
            }
            const auto previous=grade->previewTransformSettings();
            auto* menu=viewer->findChild<QMenu*>("ViewTransformChoice0");
            if (menu) QMetaObject::invokeMethod(menu,"aboutToShow");
            bool changed=false;
            if (menu) for (auto* a : menu->actions()) if (a->data().toString()!=previous.input) {
                a->trigger();
                changed = grade->isEnabled() && grade->currentInput()==a->data().toString();
                break;
            }
            auto bad=grade->previewTransformSettings();
            const auto valid=bad.input;
            bad.input=QStringLiteral("__invalid_space_for_smoke__");
            QString reason;
            const bool rejected=!grade->applyConfiguration(bad,&reason);
            add("OCIO quick switch validates complete transform",changed && rejected &&
                !reason.isEmpty() && grade->currentInput()==valid,{{"input",valid},{"error",reason}});
            bool validMenus=true;
            for (int kind : {1,2}) {
                auto* pick=viewer->findChild<QMenu*>(QStringLiteral("ViewTransformChoice%1").arg(kind));
                if (!pick) { validMenus=false;continue; }
                QMetaObject::invokeMethod(pick,"aboutToShow");
                QAction* selected=nullptr;
                for (auto* row : pick->actions()) {
                    if (!row->isEnabled() || row->data().toString().isEmpty()) continue;
                    selected=row;
                    if (!row->isChecked()) break;
                }
                if (!selected) {validMenus=false;continue;}
                const auto choice=selected->data().toString();
                selected->trigger();
                validMenus=validMenus && (kind==1 ? grade->currentDisplay() : grade->currentView())==choice &&
                    grade->availableViews(grade->currentDisplay()).contains(grade->currentView());
            }
            add("Display and view submenus keep a valid OCIO route",validMenus);
            grade->applyConfiguration(previous);
            grade->setExposure(1.0f);
            grade->setGamma(1.3f);
            add("Reset display grade",action("ViewResetGrade") && grade->exposure()==0.f && grade->gamma()==1.f);
            ready=media("RobotPlate.mov");
            add("Movie clears EXR passes",ready && !passes->isEnabled() && viewer->inspectionLabel().contains("RGB"));
        }
        if (runPart("ocio")) {
            auto* grade=_p->ocioManager.get();
            const auto original=grade->previewTransformSettings();
            const auto ev=grade->exposure(),gamma=grade->gamma();
            auto dialog=[&](const std::function<void(QDialog*)>& test) {
                bool found=false;
                QTimer::singleShot(0,this,[&] {
                    auto* dlg=findChild<QDialog*>("OcioDisplayDialog");
                    if (!dlg) {
                        if (auto* modal=qobject_cast<QDialog*>(QApplication::activeModalWidget())) modal->reject();
                        return;
                    }
                    found=true;
                    test(dlg);
                    if (dlg->isVisible()) dlg->reject();
                });
                grade->showSettings(this);
                return found;
            };
            const bool modal=dialog([&](QDialog* dlg) {
                auto* enabled=dlg->findChild<QCheckBox*>("ocioEnabled");
                auto* input=dlg->findChild<QComboBox*>("ocioInput");
                auto* view=dlg->findChild<QComboBox*>("ocioView");
                auto* display=dlg->findChild<QComboBox*>("ocioDisplay");
                auto* ok=dlg->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok);
                enabled->setChecked(true);
                const auto before=view->currentText();
                bool views=view->count()>0;
                for (int i=0;i<display->count();++i) {
                    if (i==display->currentIndex()) continue;
                    const auto supported=grade->availableViews(display->itemText(i));
                    if (supported.contains(before)) {
                        display->setCurrentIndex(i);
                        views=views && view->currentText()==before;
                        break;
                    }
                }
                add("OCIO preserves supported view and uses substring search",views && input->isEditable() &&
                    input->completer()->filterMode()==Qt::MatchContains && saveWidget(dlg,"ocio"));
                input->setEditText("__missing_space__");
                ok->click();
                auto* error=dlg->findChild<QLabel*>("ocioConfigError");
                add("OCIO invalid input keeps dialog open",dlg->isVisible() && !error->text().isEmpty() &&
                    grade->currentInput()==original.input);
                dlg->setProperty("automationOcioPath",fixture("missing.ocio"));
                dlg->findChild<QPushButton*>("ocioBrowse")->click();
                add("OCIO missing configuration shows error",!error->text().isEmpty() &&
                    grade->currentConfigPath()==original.configPath && saveWidget(dlg,"ocio-error"));
                dlg->findChild<QPushButton*>("ocioBuiltin")->click();
                const auto* path=dlg->findChild<QLineEdit*>("ocioConfigPath");
                add("OCIO builtin recovers all controls before applying",path && path->text().startsWith("ocio://") &&
                    error->text().isEmpty() && input->findText(input->currentText())>=0 &&
                    !view->currentText().isEmpty() && !display->currentText().isEmpty() && saveWidget(dlg,"ocio-recovered"),
                    {{"error",error->text()},{"input",input->currentText()}});
                dlg->reject();
            });
            add("OCIO cancel retains published transform",modal && grade->currentInput()==original.input &&
                grade->currentView()==original.view && grade->isEnabled()==original.enabled);
            dialog([&](QDialog* dlg){
                dlg->findChild<QCheckBox*>("ocioEnabled")->setChecked(false);
                auto* gain=dlg->findChild<QDoubleSpinBox*>("ocioExposure");
                auto* power=dlg->findChild<QDoubleSpinBox*>("ocioGamma");
                gain->setValue(2.5); power->setValue(1.5);
                dlg->findChild<QPushButton*>("ocioResetGrade")->click();
                add("OCIO off allows independent exposure gamma and reset",gain->isEnabled() && power->isEnabled() &&
                    gain->value()==0. && power->value()==1. && saveWidget(dlg,"ocio-off"));
                gain->setValue(.75); power->setValue(1.25);
                dlg->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
            });
            add("OCIO off applies display grade without changing the color space",!grade->isEnabled() &&
                grade->exposure()==.75f && grade->gamma()==1.25f && grade->currentInput()==original.input);
            dialog([&](QDialog* dlg){
                dlg->findChild<QCheckBox*>("ocioEnabled")->setChecked(true);
                dlg->findChild<QPushButton*>("ocioBuiltin")->click();
                const auto expected=dlg->findChild<QComboBox*>("ocioInput")->currentText();
                dlg->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
                add("Apply valid builtin color transform transaction",dlg->result()==QDialog::Accepted &&
                    grade->isEnabled() && grade->currentConfigPath().startsWith("ocio://") &&
                    grade->currentInput()==expected && grade->availableViews(grade->currentDisplay()).contains(grade->currentView()));
            });
            grade->applyConfiguration(original);
            grade->setExposure(ev); grade->setGamma(gamma);
        }
        if (runPart("scope")) {
            if (QFileInfo(playback->currentPath()).fileName()!="RobotPlate.mov") media("RobotPlate.mov");
            playback->pause();
            playback->seekToFrame(6);
            settlePlaybackInteraction(350);
            bool ok=action("ViewFrameScope");
            auto* dlg=viewer->findChild<QDialog*>("FrameScope");
            auto* pin=dlg ? dlg->findChild<QPushButton*>("ScopePin") : nullptr;
            if (ok && pin) {
                dlg->findChild<QComboBox*>("ScopeMode")->setCurrentIndex(1);
                auto* pixels=dlg->findChild<QWidget*>("FrameInspectionCanvas");
                auto* readout=dlg->findChild<QLabel*>("ScopeRGB");
                const QPoint pos=pixels->rect().center();
                QMouseEvent move(QEvent::MouseMove,QPointF(pos),QPointF(pixels->mapToGlobal(pos)),
                    Qt::NoButton,Qt::NoButton,Qt::NoModifier);
                QApplication::sendEvent(pixels,&move);
                add("Display sampler and luminance warning",readout && readout->text().contains('#') &&
                    dlg->findChild<QLabel*>("ScopeStats")->text().contains('%') && saveWidget(dlg,"scope-warning"));
                pin->click();
                saveWidget(dlg,"scope-pin");
                QPointer<QDialog> closed=dlg;
                dlg->close();
                if (closed) QCoreApplication::sendPostedEvents(closed,QEvent::DeferredDelete);
                settlePlaybackInteraction();
                playback->seekToFrame(28);settlePlaybackInteraction(350);
                action("ViewFrameScope");
                dlg=viewer->findChild<QDialog*>("FrameScope");
                auto* modes=dlg ? dlg->findChild<QComboBox*>("ScopeMode") : nullptr;
                if (!modes) { add("Frame refresh",false);return results; }
                auto* screen=dlg->findChild<QWidget*>("FrameInspectionCanvas");
                const auto capture=screen->grab().toImage();
                const auto label=dlg->findChild<QLabel*>("ScopeHeader")->toolTip();
                add("Pin and wipe between two different frames",!closed && dlg->isVisible() &&
                    modes->count()==4 && modes->currentIndex()==2 && label.contains(QStringLiteral("第 29 帧")) &&
                    label.contains(QStringLiteral("第 7 帧")) && saveWidget(dlg,"scope-wipe"),{{"pair",label}});
                modes->setCurrentIndex(3);
                const auto heat=screen->grab().toImage();
                int highlighted=0;
                for (int y=0;y<heat.height();y+=4)
                    for (int x=0;x<heat.width();x+=4)
                        if (heat.pixelColor(x,y).red()>70) ++highlighted;
                add("Show difference heatmap",capture!=heat && highlighted>500 && saveWidget(dlg,"scope-heat"),
                    {{"highlightedSamples",highlighted}});
                QPointer<QDialog> previousScope=dlg;
                const auto previousImage=screen->grab().toImage();
                const auto previousPosition=dlg->geometry();
                const auto previousWave=dlg->findChild<QLabel*>("ScopeWaveform")->pixmap().toImage();
                playback->seekToFrame(15);
                settlePlaybackInteraction(400);
                dlg->findChild<QPushButton*>("ScopeRefresh")->click();
                settlePlaybackInteraction();
                dlg=viewer->findChild<QDialog*>("FrameScope");
                const auto* info=dlg ? dlg->findChild<QLabel*>("ScopeHeader") : nullptr;
                const auto titles=info ? info->toolTip() : QString();
                add("Refresh scope in place with pinned reference",previousScope && previousScope==dlg &&
                    dlg->isVisible() && viewer->findChildren<QDialog*>("FrameScope").size()==1 &&
                    previousPosition==dlg->geometry() && modes->count()==4 && modes->currentIndex()==3 &&
                    titles.contains(QStringLiteral("第 16 帧")) && titles.contains(QStringLiteral("第 7 帧")) &&
                    previousImage!=screen->grab().toImage() &&
                    previousWave!=dlg->findChild<QLabel*>("ScopeWaveform")->pixmap().toImage() &&
                    saveWidget(dlg,"scope-refresh"),{{"titles",titles},{"visible",dlg && dlg->isVisible()},
                    {"count",viewer->findChildren<QDialog*>("FrameScope").size()},
                    {"sameGeometry",dlg && dlg->geometry()==previousPosition}});
                if (dlg) {
                    dlg->findChild<QPushButton*>("ScopeClear")->click();
                    add("Release reference pixels",modes->count()==2 && modes->currentIndex()==0);
                    dlg->close();
                }
            } else add("Frame scope opens",false);
        }
        if (runPart("tools")) {
            openFile(mediaPath);
            const bool restored=until([&]{return playback->isValid() && playback->totalFrames()==144 &&
                QFileInfo(playback->currentPath()).fileName()==QFileInfo(mediaPath).fileName();});
            playback->pause();
            playback->clearInOutPoints();
            playback->seekToFrame(0);
            settlePlaybackInteraction(280);
            auto* more=bar->findChild<QToolButton*>("PlaybackBarMore");
            auto* opening=findChild<QAction*>("OpenPlaybackNotebook");
            add("Notebook available from playback bar and menu",restored && more && more->menu() &&
                more->menu()->actions().contains(opening) && action("OpenPlaybackNotebook"));
            auto* book=findChild<QDialog*>("PlaybackNotebook");
            if (!book) return results;
            auto* search=book->findChild<QLineEdit*>("NotebookSearch");
            auto* note=book->findChild<QLineEdit*>("NotebookNote");
            auto* lines=book->findChild<QListView*>("NotebookLines");
            auto count=[&]{return lines->model()->rowCount();};
            auto click=[](QWidget* box,const char* name) {
                auto* b=box->findChild<QPushButton*>(QString::fromLatin1(name));
                if (!b || !b->isEnabled()) return false;
                b->click();return true;
            };
            book->setProperty("automationSubtitles",fixture("captions.srt"));
            click(book,"NotebookLoad");
            add("Local SRT loads without translation",until([&]{return count()==3;}));
            const bool reloaded=click(book,"NotebookReload") && until([&]{return count()==0;});
            add("Return to current subtitles and reload a local file",reloaded && click(book,"NotebookLoad") &&
                until([&]{return count()==3;}));
            search->setText(QStringLiteral("焦距 摄影"));
            QMetaObject::invokeMethod(search,"returnPressed");
            add("Subtitle keywords jump to exact 1.375 s frame",count()==1 && until([&]{return playback->currentFrame()==33;}),
                {{"found",count()},{"frame",playback->currentFrame()}});
            note->setText(QStringLiteral("检查相机视角"));
            QMetaObject::invokeMethod(note,"returnPressed");
            book->setProperty("automationNotes",output.filePath("notes.txt"));
            click(book,"NotebookExport");
            QFile saved(output.filePath("notes.txt"));
            const auto text=saved.open(QIODevice::ReadOnly) ? QString::fromUtf8(saved.readAll()) : QString();
            add("Timestamped notes and UTF8 export",count()==4 && text.contains("00:00:01:09") &&
                text.contains(QStringLiteral("检查相机视角")) && !text.contains(fixtureRoot) && saveWidget(book,"notebook"));
            add("Remove selected note only",click(book,"NotebookRemove") && count()==3);
            note->setText(QStringLiteral("保存到当前媒体"));
            click(book,"NotebookAdd");
            playback->setSpeed(playback->fps()*2.);
            playback->seekToFrame(0);
            auto* replay=findChild<QMenu*>("ReplayMenu");
            if (replay) QMetaObject::invokeMethod(replay,"aboutToShow");
            auto* left=findChild<QAction*>("TimeRemaining");
            add("Remaining duration follows 2x",left && left->text().contains("00:00:03") && left->text().contains("2×"),
                {{"display",left ? left->text() : QString()}});
            playback->setSpeed(playback->fps());
            playback->seekToFrame(138);
            const bool rewound=action("Replay5") && playback->currentFrame()>=18 && playback->currentFrame()<43;
            add("Replay seeks back five seconds and resumes",rewound && playback->playbackState()==1,
                {{"frame",playback->currentFrame()}});
            bool longReplay=true;
            for (const auto* name:{"Replay10","Replay30"}) {
                playback->pause();playback->seekToFrame(120);
                longReplay=action(name) && playback->currentFrame()<24 && playback->playbackState()==1 && longReplay;
            }
            add("Long replay clamps to media start",longReplay);
            auto* timer=findChild<QTimer*>("SleepPauseTimer");
            for (int m:{15,30,60}) {
                const auto name="SleepPause"+QByteArray::number(m);
                add(QStringLiteral("Set sleep timer %1 min").arg(m),action(name.constData()) && timer &&
                    timer->isActive() && timer->interval()==m*60000);
            }
            add("Cancel sleep timer preserves playback",action("SleepPauseCancel") && timer &&
                !timer->isActive() && playback->playbackState()==1);
            if (timer) timer->start(60);
            add("Sleep deadline pauses player",timer && until([&]{return !timer->isActive() && playback->playbackState()==0;}));
            const bool switched=media("RobotPlate.mov");
            add("No subtitles or notes leak across media",switched && count()==0);
            book->close();
            bool opened=action("OpenInspirationBoard");
            auto* board=findChild<QDialog*>("InspirationBoard");
            if (!board || !opened) { add("Open inspiration board",false); return results; }
            auto* rows=board->findChild<QListWidget*>("BoardCards");
            auto* title=board->findChild<QLabel*>("BoardTitle");
            auto* status=board->findChild<QLabel*>("BoardStatus");
            auto* caption=board->findChild<QLineEdit*>("BoardCaption");
            auto* palette=board->findChild<QLineEdit*>("BoardColor0");
            playback->seekToFrame(6);
            settlePlaybackInteraction(300);
            click(board,"BoardCapture");
            bool paletteReady=true;
            for (int index=0;index<5;++index) {
                const auto* swatch=board->findChild<QLineEdit*>(QStringLiteral("BoardColor%1").arg(index));
                paletteReady=paletteReady && swatch && swatch->isReadOnly() && QColor(swatch->text()).isValid();
            }
            add("Capture current movie frame and compute color palette",paletteReady && rows->count()==1 &&
                title->text().contains("RobotPlate.mov") && palette->isVisible() && QColor(palette->text()).isValid(),
                {{"title",title->text()},{"firstColor",palette->text()}});
            const QString thought=QStringLiteral("冷暖对比 <script>alert(1)</script> & “蓝”");
            caption->setText(thought);
            openFile(mediaPath);
            const bool valid=until([&]{return playback->totalFrames()==144 && viewer->viewport()->hasDrawnSourceFrame();});
            playback->pause();
            playback->seekToFrame(25);settlePlaybackInteraction(370);
            click(board,"BoardCapture");
            add("Collect a second clip without losing the first",valid && rows->count()==2 &&
                title->text().contains(QFileInfo(mediaPath).fileName()));
            action("OpenPlaybackNotebook");
            add("Recover notes when revisiting media",until([&]{return count()==4;}));
            book->close();
            auto append=[&](const QString& image,int expected) {
                board->setProperty("automationImages",QStringList{image});
                return click(board,"BoardImport") && until([&]{return rows->count()==expected;});
            };
            add("Add standalone local image",append(fixture("images/frame_0030.png"),3));
            caption->setText(QStringLiteral("运动节奏    ·    手腕转折"));
            const bool moved=click(board,"BoardUp") && rows->currentRow()==1 && title->text().contains("0030");
            add("Reorder and restore removed cards",moved && click(board,"BoardDown") && rows->currentRow()==2 &&
                click(board,"BoardDelete") && rows->count()==2 && click(board,"BoardRestore") && rows->count()==3 &&
                caption->text().contains(QStringLiteral("手腕转折")) && saveWidget(board,"inspiration"));
            auto write=[&](const char* id,const QString& file) {
                const auto dest=output.filePath(file);
                board->setProperty("automationOutput",dest);
                return click(board,id) && until([&]{return status->text().startsWith(QStringLiteral("已保存")) &&
                    QFileInfo(dest).size()>100;});
            };
            const bool project=write("BoardSave","demo.cgboard");
            const bool png=write("BoardPng","grid.png");
            const bool html=write("BoardHtml","board.html");
            QFile page(output.filePath("board.html"));
            const auto body=page.open(QIODevice::ReadOnly) ? page.readAll() : QByteArray();
            add("Self contained HTML escapes text and excludes source paths",html &&
                body.count("data:image/jpeg;base64,")==3 && body.contains("&lt;script&gt;") &&
                !body.contains("<script>") && !body.contains(fixtureRoot.toUtf8()) && !body.contains("E:/"));
            add("Three-card contact sheet PNG",png && QImage(output.filePath("grid.png")).size()==QSize(1712,532));
            for (int i=0;i<3;++i) click(board,"BoardDelete");
            add("Editable local board round trip",project && rows->count()==0 &&
                append(output.filePath("demo.cgboard"),3) && caption->text()==thought);
            for (int i=0;i<3;++i) click(board,"BoardDelete");
            bool clean=rows->count()==0;
            int sequence=0;
            for (const auto& card : {qMakePair("images/frame_0001.png",QStringLiteral("起势   ·   手腕靠近画面上沿")),
                                     qMakePair("images/frame_0030.png",QStringLiteral("转折   ·   关注夹爪和发光标记")),
                                     qMakePair("images/frame_0048.png",QStringLiteral("收尾   ·   机位移开，底座离开画面"))}) {
                clean=append(fixture(card.first),++sequence) && clean;
                caption->setText(card.second);
            }
            add("Save a reusable three beat visual sequence",clean && write("BoardSave","movement.cgboard") &&
                write("BoardPng","movement.png") && write("BoardHtml","movement.html") && saveWidget(board,"movement-ui"));
            board->close();
        }
        return results;
    }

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
        // Match the actual control, independent of title spelling and locale.
        // Keep polling through any nested event loop used to prepare the dialog.
        connect(&closeDialog, &QTimer::timeout, &closeDialog, [&] {
            for (auto* widget : QApplication::topLevelWidgets()) {
                auto* dialog = qobject_cast<QDialog*>(widget);
                if (!dialog || !dialog->isVisible() || dialog->objectName() != QStringLiteral("OcioDisplayDialog")) continue;
                closeDialog.stop();
                opened = dialog->findChild<QComboBox*>("ocioInput") && dialog->findChild<QComboBox*>("ocioView");
                dialog->reject();
                break;
            }
        });
        closeDialog.start(40);
        const bool dispatched = _executeCommandId("ocio.settings");
        if (closeDialog.isActive()) settlePlaybackInteraction(100);
        closeDialog.stop();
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
            QJsonArray samples;
            timer.restart();
            while (timer.elapsed() < 3600) {
                settlePlaybackInteraction(80);
                const auto clock = native->getCurrentTime();
                const auto& ready = native->getCurrentVideo();
                const auto rendered = display->benchmarkDiagnostics();
                const double drawn = rendered["last_drawn_source_seconds"].toDouble(-1.);
                maxLag = std::max(maxLag, std::abs(drawn - clock.to_seconds()));
                double lead = -1.;
                for (const auto& range : native->observeCacheInfo()->get().video) {
                    if (range.contains(clock)) lead = (range.end_time_inclusive() - clock).to_seconds();
                }
                samples.append(QJsonObject{
                    {"elapsedMs", double(timer.elapsed())}, {"clock", clock.to_seconds()},
                    {"ready", ready.empty() ? -1. : ready.front().time.to_seconds()},
                    {"drawn", drawn}, {"cachedAhead", lead}, {"dropped", double(native->getDroppedFrames())},
                    {"drawAgeMs", rendered["drawn_source_age_ms"]}, {"paintMs", rendered["paint_cpu_total_ms"]}});
            }
            const double changes = display->benchmarkDiagnostics()["drawn_source_frame_changes"].toDouble() - initial;
            add("HEVC output follows playback after holding a distant frame",
                changes >= 54 && maxLag < .5 && native->getCacheOptions() == saved,
                {{"sourceFrameChanges", changes}, {"maxClockGapSeconds", maxLag},
                 {"cacheRestored", native->getCacheOptions() == saved}, {"samples", samples}});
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
