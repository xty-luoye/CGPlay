"""Exercise the real playlist panel and model with hidden Qt input events."""
import os
from pathlib import Path
import unittest

from tests.native_review_probe import build_and_run
from tests.test_review_metadata_repairs import ROOT, TL


PROBE = r'''
#include "playlist/PlaylistPanel.h"
#include "playlist/PlaylistModel.h"
#include "media/ThumbnailService.h"
#include "media/MediaProbe.h"
#include "annotation/ReviewExport.h"
#include "otio/OtioImporter.h"
#include "otio/OtioExporter.h"
#include <QApplication>
#include <QComboBox>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFontDatabase>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMimeData>
#include <QMouseEvent>
#include <QScrollBar>
#include <QThreadPool>
#include <QToolButton>
#include <QMenu>
#include <QUrl>

// Keep I/O out of the measurement. Real asynchronous probes are covered by
// test_playlist_async_contract and the application playback smoke.
namespace cgplay {
void OtioImporter::importAsync(const QString&, PlaylistModel*, std::function<void(bool)> done) {
    if (done) done(false);
}
void OtioExporter::exportAsync(const QString&, PlaylistModel*, std::function<void(QString)> done) {
    if (done) done(QStringLiteral("OTIO I/O disabled in panel test"));
}
bool ReviewExport::isStillImage(const QString& path) {return path.endsWith(".exr");}
bool MediaProbe::isVideoPath(const QString&) {return true;}
bool MediaProbe::isStillImagePath(const QString&) {return false;}
QString MediaProbe::mediaFileDialogFilter() {return {};}
int MediaInfo::effectiveFrameCount() const {return 1;}
MediaInfo MediaProbe::probe(const QString&, double, JobContext*) {return {};}
QImage ThumbnailService::makePlaylistImage(const QString&, const OcioManager::PreviewTransformSettings&,
                                           const MediaInfo*, JobContext*) {return {};}
}
using namespace cgplay;

struct TestPanel : PlaylistPanel {
    using PlaylistPanel::PlaylistPanel;
    using PlaylistPanel::dropEvent;
};

int main(int argc, char** argv) {
    QApplication app(argc,argv);
    QFontDatabase::addApplicationFont("C:/Windows/Fonts/msyh.ttc");
    QJsonObject result;
    QWidget host;
    host.setAttribute(Qt::WA_DontShowOnScreen);
    host.resize(520,540);
    TestPanel panel(nullptr,&host);
    panel.setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    panel.setMinimumWidth(0);
    panel.setAttribute(Qt::WA_DontShowOnScreen);
    panel.resize(435,540);
    auto* model = panel.model();
    auto* list = panel.findChild<QListView*>();
    auto* search = panel.findChild<QLineEdit*>("PlaylistSearch");
    auto* filter = panel.findChild<QComboBox*>("PlaylistFilter");
    if (!model || !list || !search || !filter) return 2;
    for (int i=0;i<5;++i) {
        ShotItem shot;
        shot.name = QString("Scene [A+B].v%1").arg(i);
        shot.path = shot.name + ".mp4";
        shot.format = "MP4";
        shot.fps = 23.976;
        shot.width = 3840;
        shot.height = 2160;
        shot.lastFrame = 239;
        shot.statusColor = QColor("#2ecc71");
        model->addShot(shot);
    }
    host.show();
    panel.show();
    app.processEvents();
    auto* proxy = list->model();
    search->setText("scene [a+b].v2");
    result["literalSearch"] = proxy->rowCount()==1 &&
        proxy->index(0,0).data(PlaylistModel::NameRole).toString()=="Scene [A+B].v2";
    search->clear();
    int activations=0;
    QObject::connect(&panel,&PlaylistPanel::shotActivated,[&](const QString&){++activations;});
    auto* area = list->viewport();
    const QPoint center = list->visualRect(proxy->index(1,0)).center();
    for (auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease,
                      QEvent::MouseButtonDblClick, QEvent::MouseButtonRelease}) {
        QMouseEvent mouse(type, center, area->mapToGlobal(center), Qt::LeftButton,
            type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(area,&mouse);
    }
    result["doubleClickRequests"]=activations;
    result["doubleClickOpensOnce"]=activations==1;
    QKeyEvent key(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(list,&key);
    result["enterRequests"]=activations-result["doubleClickRequests"].toInt();
    result["enterOpensOnce"]=activations==result["doubleClickRequests"].toInt()+1;
    filter->setCurrentIndex(1);
    auto* selection = list->selectionModel();
    selection->select(proxy->index(0,0), QItemSelectionModel::ClearAndSelect);
    selection->select(proxy->index(2,0), QItemSelectionModel::Select);
    QMetaObject::invokeMethod(&panel,"_onCycleStatus");
    result["filteredSelection"] = model->statusColorAt(0)==QColor("#f1c40f") &&
        model->statusColorAt(2)==QColor("#f1c40f") && model->statusColorAt(3)==QColor("#2ecc71")
        && proxy->rowCount()==3;
    result["hiddenCapture"]=panel.grab().save(QDir(QString::fromUtf8(argv[1])).filePath("playlist.png"));
    filter->setCurrentIndex(0);
    auto* title = panel.findChild<QLabel*>("PlaylistTitle");
    bool fits = title != nullptr;
    bool captures = true;
    QJsonArray layouts;
    // Vary both dimensions around the scrollbar thresholds. With four rows,
    // a viewport-based calculation would oscillate between 74 and 103 pixels.
    for (int width : {160, 187, 220, 320, 144, 435, 168, 174, 175, 205, 211, 212, 250, 254, 256, 257, 320}) {
        panel.resize(width,540);
        for (int pass=0;pass<5;++pass) app.processEvents();
        const QRect first = list->visualRect(proxy->index(0,0));
        const int available = list->viewport()->width();
        const int scroll = list->horizontalScrollBar()->maximum();
        const int titleWidth = title ? title->width() : 0;
        const int textWidth = title ? title->fontMetrics().horizontalAdvance(title->text()) : 1;
        QList<QRect> buttons;
        for (auto* button : panel.findChildren<QToolButton*>()) {
            if (button->isHidden() || button->parentWidget()==search) continue;
            const QRect rect(button->mapTo(&panel,QPoint()),button->size());
            for (const auto& prev : buttons) fits &= !rect.intersects(prev);
            fits &= rect.width()>=16 && panel.rect().contains(rect);
            buttons.append(rect);
        }
        fits &= panel.width()==width && buttons.size()==3 &&
            panel.findChild<QToolButton*>("PlaylistActions")->menu()->actions().size()>=9 &&
            panel.findChild<QToolButton*>("PlaylistSort")->menu()->actions().size()==2 && first.width()==available && scroll==0 &&
            titleWidth>=textWidth && search->width()>=90 && filter->width()>=80 &&
            first.height() == (list->width()<175 ? 162 : list->width()<212 ? 65 : list->width()<257 ? 74 : 103);
        const auto settledWidth = list->viewport()->width();
        const int settledRange = list->verticalScrollBar()->maximum();
        for (int pass=0;pass<5;++pass) app.processEvents();
        fits &= settledWidth == list->viewport()->width() && settledRange == list->verticalScrollBar()->maximum() &&
            first.height() == list->visualRect(proxy->index(0,0)).height();
        layouts.append(QJsonObject{{"width",panel.width()},{"rowWidth",first.width()},
             {"available",available},{"rowHeight",first.height()},{"scroll",scroll},
             {"title",titleWidth},{"text",textWidth},{"buttons",int(buttons.size())},
             {"search",search->width()},{"filter",filter->width()}});
        captures &= panel.grab().save(QDir(QString::fromUtf8(argv[1])).filePath(
            QString("playlist_%1.png").arg(width)));
    }
    result["panelWidths"]=layouts;
    result["fractionalRateIsRetrieved"]=proxy->index(0,0).data(Qt::UserRole+10).toDouble()==23.976;
    result["responsivePanelFits"]=fits;
    result["allWidthCaptures"]=captures;
    selection->setCurrentIndex(proxy->index(1,0), QItemSelectionModel::ClearAndSelect);
    model->setCurrentIndex(1);
    QPersistentModelIndex pending(model->index(1));
    model->sort(false);
    const bool desc=pending.isValid() && pending.row()==3 && model->currentIndex()==3 &&
        panel.currentShotIndex()==3 && model->shotAt(3).name.endsWith(".v1");
    model->sort(true);
    result["sortKeepsSelectionAndPendingOpen"]=desc && pending.isValid() && pending.row()==1 &&
        model->currentIndex()==1 && panel.currentShotIndex()==1;
    auto saved = model->toJson();
    model->clear();
    result["clearInvalidatesPendingOpen"]=!pending.isValid();
    // Session restore sets the playing row in a model reset. It must be in
    // view even if the narrow panel was hidden, without selecting or opening it.
    const int opensBeforeRestore = activations;
    auto settle = [&] { for (int pass=0; pass<5; ++pass) app.processEvents(); };
    auto inView = [&](int row) {
        const auto item = proxy->index(row,0);
        const auto rect = list->visualRect(item);
        return item.isValid() && rect.isValid() && list->viewport()->rect().contains(rect) &&
            item.data(Qt::BackgroundRole).isValid();
    };
    panel.resize(187,382);
    settle();
    saved["current_index"]=3;
    model->fromJson(saved);
    settle();
    result["restoredPlayingRowVisible"] = inView(3) && selection->selectedIndexes().isEmpty();
    list->scrollToTop();
    model->setStatusColor(3,QColor("#3498db"));
    settle();
    result["manualScrollPreserved"] = list->verticalScrollBar()->value()==0 && !inView(3);
    panel.hide();
    panel.resize(320,800);
    model->fromJson(saved);
    settle();
    panel.resize(187,382);
    panel.show();
    settle();
    result["reopenedPlayingRowVisible"] = inView(3) && selection->selectedIndexes().isEmpty();
    model->fromJson(saved);
    model->setCurrentIndex(0);
    settle();
    result["latestPlayingRowWins"] = inView(0) && activations==opensBeforeRestore;
    model->clear();
    int rowsAtSequence=-1;
    QObject::connect(&panel,&PlaylistPanel::sequenceImportRequested,[&](const QString&){
        rowsAtSequence=model->rowCount();
    });
    QMimeData mixed;
    mixed.setUrls({QUrl::fromLocalFile("E:/fixtures/before.mov"),
                   QUrl::fromLocalFile("E:/fixtures/render.0001.exr"),
                   QUrl::fromLocalFile("E:/fixtures/after.mov")});
    QDropEvent drop(QPointF(20,20),Qt::CopyAction,&mixed,Qt::LeftButton,Qt::NoModifier);
    panel.dropEvent(&drop);
    result["sequenceImportOrder"]=drop.isAccepted() && rowsAtSequence==1 && model->rowCount()==2 &&
        model->shotAt(0).path.endsWith("before.mov") && model->shotAt(1).path.endsWith("after.mov");
    model->clear();
    QMimeData remote;
    remote.setUrls({QUrl("https://example.invalid/movie.mp4")});
    result["remoteDropDeclined"]=!model->dropMimeData(&remote,Qt::CopyAction,-1,0,{});
    QMimeData files;
    QList<QUrl> urls;
    for(int i=0;i<5000;++i)
        urls.append(QUrl::fromLocalFile(QString("E:/fixtures/scene_%1.mp4").arg(i)));
    files.setUrls(urls);
    result["ignoreDropNoMutation"]=model->dropMimeData(&files,Qt::IgnoreAction,-1,0,{})
        && model->rowCount()==0;
    model->clear();
    int inserts=0,removes=0;
    QObject::connect(model,&QAbstractItemModel::rowsInserted,[&]{++inserts;});
    QObject::connect(model,&QAbstractItemModel::rowsRemoved,[&]{++removes;});
    QElapsedTimer timer;
    timer.start();
    const bool dropped=model->dropMimeData(&files,Qt::CopyAction,-1,0,{});
    result["dropMs"]=timer.nsecsElapsed()/1e6;
    result["insertSignals"]=inserts;
    result["bulkDrop"]=dropped && inserts==1 && model->shotCount()==5000 &&
        model->shotAt(4999).path.endsWith("scene_4999.mp4");
    model->setCurrentIndex(4950);
    selection->select(QItemSelection(proxy->index(100,0),proxy->index(4899,0)),
        QItemSelectionModel::ClearAndSelect);
    timer.restart();
    QMetaObject::invokeMethod(&panel,"_onRemove");
    result["removeMs"]=timer.nsecsElapsed()/1e6;
    result["removeSignals"]=removes;
    result["bulkRemove"]=removes==1 && model->shotCount()==200 && model->currentIndex()==150 &&
        model->shotAt(150).path.endsWith("scene_4950.mp4");
    model->clear();
    QThreadPool::globalInstance()->waitForDone();
    return finish(result);
}
'''


class PlaylistPanelBehavior(unittest.TestCase):
    def test_filtered_actions_activation_and_bulk_operations(self):
        out = Path(os.environ.get("CGPLAY_PANEL_TEST_ARTIFACT", ROOT / "tests/artifacts/playlist_panel"))
        sdk = ROOT.parent / "CGPlay-deps" / "engine_migration_1_0_8"
        headers = [sdk / "tlRender-0.27.1-cgplay-prefix/include", sdk / "ftk-0.19.0-prefix/include",
                   ROOT.parent / "CGPlay-deps/CGV_install/include", TL / "include"]
        includes = " ".join(f'"{p.as_posix()}"' for p in headers)
        build_and_run(out, PROBE, sources=[
            "src/features/playlist/PlaylistPanel.cpp", "src/features/playlist/PlaylistPanel.h",
            "src/features/playlist/PlaylistModel.cpp", "src/features/playlist/PlaylistModel.h",
            "src/common/jobs/JobSystem.cpp", "src/common/jobs/JobSystem.h",
        ], extra_cmake=f"target_include_directories(probe PRIVATE {includes})\n")


if __name__ == "__main__":
    unittest.main()
