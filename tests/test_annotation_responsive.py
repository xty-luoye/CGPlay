"""Exercise the real annotation panel in an invisible Qt window at splitter widths."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
OUT = Path(os.environ.get("CGPLAY_REVIEW_TEST_ARTIFACT", ROOT / "tests/artifacts/annotation-responsive"))
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)

RUNNER = r'''
#include "annotation/ReviewPanel.h"
#include "annotation/AnnotationToolbar.h"
#include "annotation/AnnotationManager.h"
#include <QApplication>
#include <QColorDialog>
#include <QInputDialog>
#include <QTimer>
#include <QDir>
#include <QFontDatabase>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScrollBar>
#include <QTest>
#include <QToolButton>
#include <QMenu>
#include <QVBoxLayout>
#include <cstdio>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace cgplay {
AnnotationItem* AnnotationManager::get(const QString&) {return nullptr;}
const AnnotationItem* AnnotationManager::get(const QString&) const {return nullptr;}
}

static int maxVisible = 0;
static void settle()
{
    for (int pass = 0; pass < 8; ++pass) {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
        int count = 0;
#ifdef Q_OS_WIN
        EnumWindows([](HWND h, LPARAM data) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == GetCurrentProcessId() && IsWindowVisible(h))
                ++*reinterpret_cast<int*>(data);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&count));
#endif
        maxVisible = qMax(count, maxVisible);
    }
}

int main(int argc, char** argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    app.setApplicationVersion("1.2.3.04");
    app.setProperty("cgplay.automationBackground", true);
#ifdef Q_OS_WIN
    const int font = QFontDatabase::addApplicationFont(
        qEnvironmentVariable("SystemRoot") + "/Fonts/msyh.ttc");
    if (font >= 0 && !QFontDatabase::applicationFontFamilies(font).isEmpty())
        app.setFont(QFont(QFontDatabase::applicationFontFamilies(font).first(), 9));
#endif
    QWidget host;
    host.setAttribute(Qt::WA_DontShowOnScreen);
    host.setAttribute(Qt::WA_ShowWithoutActivating);
    host.setStyleSheet("QWidget{background:#161d26;color:#e0e5ec;}QPushButton{padding:6px 12px;}");
    auto* layout = new QVBoxLayout(&host);
    layout->setContentsMargins(0,0,0,0);
    auto* panel = new cgplay::ReviewPanel(nullptr, &host);
    panel->setMinimumWidth(0);
    panel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    layout->addWidget(panel);
    auto* tools = new cgplay::AnnotationToolbar(panel);
    panel->setToolsWidget(tools);
    cgplay::AnnotationItem note;
    note.frame = 30;
    note.id = "first";
    note.comment = QStringLiteral("核对这一帧的高光和边缘");
    note.author = QStringLiteral("审阅人");
    note.createdTime = "2026-12-14 10:30";
    auto next = note;
    next.id = "second";
    next.frame = 75;
    next.comment = "Scene_001_very_long_path_to_review.mov";
    panel->refresh({note,next},30,30.);
    host.resize(435,690);
    host.show();
    settle();
    QJsonArray cases;
    bool passed = true;
    QString requestedNote;
    QObject::connect(panel, &cgplay::ReviewPanel::createNoteRequested,
        [&](const QString& text) { requestedNote = text; });
    int signalsSeen = 0, colorsSeen = 0;
    QObject::connect(tools, &cgplay::AnnotationToolbar::toolChanged, [&]{++signalsSeen;});
    QObject::connect(tools, &cgplay::AnnotationToolbar::colorChanged, [&]{++colorsSeen;});
    for (int width : {435, 294, 435, 266, 160, 144, 176, 220, 260, 320, 520, 160}) {
        const auto oldColor = tools->currentColor();
        const auto oldTool = tools->currentTool();
        host.resize(width,690);
        settle();
        panel->setCurrentTab(1);
        settle();
        panel->setCurrentTab(2);
        settle();
        bool versionMatches = false;
        for (auto* label : panel->findChildren<QLabel*>())
            versionMatches |= label->isVisible() && label->text().startsWith("CGPlay " + app.applicationVersion());
        panel->setCurrentTab(0);
        settle();
        const bool preserved = tools->currentTool() == oldTool && tools->currentColor() == oldColor;
        const auto buttons = tools->findChildren<QPushButton*>();
        QList<QRect> rects;
        bool fits = true, disjoint = true, hit = true, states = true;
        int toolCount = 0, swatchCount = 0, customCount = 0;
        for (auto* b : buttons) {
            QRect geo(b->mapTo(tools, QPoint()), b->size());
            fits &= tools->rect().contains(geo) && b->isVisible() &&
                    panel->rect().contains(QRect(b->mapTo(panel,QPoint()), b->size()));
            for (const auto& other : rects) disjoint &= !geo.intersects(other);
            rects.push_back(geo);
            const auto pt = b->mapTo(&host,b->rect().center());
            hit &= host.childAt(pt) == b;
            if (b->property("cgplay.annotationTool").isValid()) {
                const int before = signalsSeen;
                QTest::mouseClick(b, Qt::LeftButton);
                states &= b->isChecked() && signalsSeen == before + 1 &&
                    int(tools->currentTool()) == b->property("cgplay.annotationTool").toInt();
                ++toolCount;
            } else if (b->property("cgplay.annotationSwatch").isValid()) {
                const int before = colorsSeen;
                QTest::mouseClick(b, Qt::LeftButton);
                states &= tools->currentColor() == b->property("cgplay.annotationSwatch").value<QColor>() &&
                    colorsSeen == before + 1;
                ++swatchCount;
            } else if (b->text() == "+") {
                ++customCount;
            }
        }
        auto* palette=tools->findChild<QToolButton*>("ReviewPalette");
        auto* input=panel->findChild<QLineEdit*>("ReviewComposer");
        auto* send=panel->findChild<QPushButton*>("ReviewSend");
        auto* filter=panel->findChild<QToolButton*>("ReviewFilters");
        auto* close=panel->findChild<QToolButton*>("ReviewClosePanel");
        int plusActions=0;
        if (palette && palette->menu() && input && send && filter && close) {
            for (auto* button:{palette,filter,close})
                hit &= host.childAt(button->mapTo(&host,button->rect().center()))==button;
            for (auto* action:palette->menu()->actions()) {
                const auto swatch=action->property("cgplay.annotationSwatch");
                if (!swatch.isValid()) continue;
                const int before=colorsSeen;
                action->trigger();
                states &= tools->currentColor()==swatch.value<QColor>() && colorsSeen==before+1 && action->isChecked();
                ++swatchCount;
            }
            auto* custom=palette->menu()->findChild<QAction*>("ReviewCustomColor");
            const QColor chosen("#79b4cc");
            if (custom) {
                ++customCount;
                const int before=colorsSeen;
                QTimer::singleShot(20, [&] {
                    if (auto* picker=qobject_cast<QColorDialog*>(QApplication::activeModalWidget())) {
                        picker->setCurrentColor(chosen);
                        picker->accept();
                    }
                });
                custom->trigger();
                plusActions+=colorsSeen==before+1 && tools->currentColor()==chosen;
            }
            requestedNote.clear();
            input->setText(QStringLiteral("  复核批注  "));
            hit &= host.childAt(send->mapTo(&host,send->rect().center()))==send;
            QTest::mouseClick(send,Qt::LeftButton);
            plusActions+=requestedNote==QStringLiteral("复核批注") && input->text().isEmpty();
            if (!filter->isChecked()) QTest::mouseClick(filter,Qt::LeftButton);
            settle();
        }
        auto* area = panel->findChild<QScrollArea*>();
        int filters = 0;
        bool filterFit = true;
        for (auto* combo : panel->findChildren<QComboBox*>()) {
            if (!combo->isVisible()) continue;
            ++filters;
            filterFit &= combo->width() >= combo->minimumSizeHint().width();
        }
        if (filter && filter->isChecked()) QTest::mouseClick(filter,Qt::LeftButton);
        settle();
        bool cardFit = area && area->horizontalScrollBar()->maximum() == 0;
        bool longNoteFits = false;
        for (auto* label : panel->findChildren<QLabel*>()) {
            if (label->text() == next.comment) {
                longNoteFits = label->height() >= label->heightForWidth(label->width()) &&
                    (label->width() >= label->fontMetrics().horizontalAdvance(label->text()) ||
                     label->height() >= 2 * label->fontMetrics().height() - 2);
            }
        }
        int labels = 0;
        for (auto* tc : panel->findChildren<QLabel*>("annotationTimecode")) {
            ++labels;
            cardFit &= tc->width() >= tc->fontMetrics().horizontalAdvance(tc->text());
            auto* frame = tc->parentWidget();
            cardFit &= frame->rect().contains(tc->geometry());
            for (auto* b : frame->findChildren<QPushButton*>())
                cardFit &= !tc->geometry().intersects(b->geometry()) && frame->rect().contains(b->geometry());
        }
        const QString name = QStringLiteral("review_%1.png").arg(width);
        bool saved = host.grab().save(QDir(app.arguments().at(1)).filePath(name));
        bool ok = saved && versionMatches && preserved && fits && disjoint && hit && states && filters == 2 &&
            filterFit && toolCount == 7 && swatchCount == 8 && customCount == 1 && plusActions == 2 && cardFit &&
            labels == 2 && longNoteFits && panel->width() == width;
        cases.append(QJsonObject{{"width",width},{"toolsWidth",tools->width()},{"toolsHeight",tools->height()},
            {"buttonCount",buttons.size()},{"plusActions",plusActions},{"filterFit",filterFit},{"cardFit",cardFit},{"hit",hit},
            {"longNoteFits",longNoteFits},{"versionMatches",versionMatches},
            {"disjoint",disjoint},{"fits",fits},{"preserved",preserved},{"signals",states},
            {"image",name},{"saved",saved},{"passed",ok}});
        passed &= ok;
    }
    // Old widgets must stop painting and accepting input immediately. Running
    // settle() first would flush DeferredDelete and mask a stale card.
    const auto oldCards = panel->findChildren<QLabel*>("annotationTimecode");
    panel->selectById(note.id);
    const auto* edit = oldCards.isEmpty() ? nullptr : oldCards.first()->parentWidget()->findChild<QPushButton*>();
    const auto hitPoint = edit ? edit->mapTo(&host, edit->rect().center()) : QPoint();
    const bool canEdit = edit && host.childAt(hitPoint) == edit;
    panel->refresh({}, 30, 30.);
    bool cleared = canEdit && oldCards.size() == 2 && host.childAt(hitPoint) != edit;
    for (auto* tc : panel->findChildren<QLabel*>("annotationTimecode"))
        cleared &= tc->parentWidget()->isHidden();
    cleared &= host.grab().save(QDir(app.arguments().at(1)).filePath("review_cleared.png"));
    panel->refresh({next}, 30, 30.);
    settle();
    const auto remaining = panel->findChildren<QLabel*>("annotationTimecode");
    const bool restored = remaining.size() == 1 && remaining.first()->isVisible() &&
        remaining.first()->parentWidget()->property("annId").toString() == next.id;
    passed &= cleared && restored;
    // A selection may arrive in the same event loop pass as the new cards.
    // Check actual viewport coordinates, not isVisible() on scrolled children.
    host.resize(218,380);
    auto last = next;
    last.id = "last";
    last.frame = 100;
    panel->refresh({last,note,next},75,30.);
    panel->selectById(next.id);
    settle();
    auto* container=panel->findChild<QWidget*>("ReviewCards");
    auto* view=container ? container->parentWidget() : nullptr;
    auto revealed=[&](const QString& id) {
        for (auto* frame:panel->findChildren<QFrame*>("ReviewCard")) {
            if (!view || !frame->property("selected").toBool() || frame->property("annId").toString()!=id) continue;
            const int top=frame->mapTo(view,QPoint()).y();
            return top>=0 && top+qMin(frame->height(),view->height())<=view->height();
        }
        return false;
    };
    bool autoScroll=revealed(next.id);
    panel->selectById(last.id);
    settle();
    autoScroll &= revealed(last.id);
    host.resize(320,405);
    settle();
    autoScroll &= revealed(last.id);
    panel->selectById(note.id);
    settle();
    autoScroll &= revealed(note.id);
    passed &= autoScroll;
    // Restoring a project seeks before the service publishes its annotations.
    // Following a frame is visual only, so Delete must require a real selection.
    int selections = 0, jumps = 0, deletions = 0;
    QString deletedId;
    QObject::connect(panel,&cgplay::ReviewPanel::annotationSelected,[&]{ ++selections; });
    QObject::connect(panel,&cgplay::ReviewPanel::jumpToFrame,[&]{ ++jumps; });
    QObject::connect(panel,&cgplay::ReviewPanel::annotationDeleted,
        [&](const QString& id) { ++deletions; deletedId=id; });
    auto* details = panel->findChild<QLabel*>("ReviewAnnotationDetails");
    auto* remove = panel->findChild<QPushButton*>("annotationDeleteSelected");
    auto* search = panel->findChild<QLineEdit*>("ReviewSearch");
    auto* sort = panel->findChild<QComboBox*>("ReviewSort");
    auto highlighted = [&] {
        QStringList ids;
        for (auto* card : panel->findChildren<QFrame*>("ReviewCard"))
            if (!card->isHidden() && card->property("selected").toBool())
                ids.append(card->property("annId").toString());
        return ids.join(',');
    };
    panel->refresh({},0,30.);
    panel->setPlaybackFrame(75);
    panel->refresh({note,next,last},75,30.);
    panel->selectById({});
    settle();
    QJsonArray followFailures;
    auto checkFollow = [&](const char* step, bool ok) {
        if (!ok) followFailures.append(QJsonObject{{"step",step},{"highlight",highlighted()},
            {"details",details?details->text():QString{}},{"canDelete",remove && remove->isEnabled()},
            {"selections",selections},{"jumps",jumps},{"deletions",deletions}});
    };
    checkFollow("restored", details && remove && search && sort && revealed(next.id) &&
        highlighted()==next.id && !remove->isEnabled() && details->text().contains("00:00:02:15"));
    if (remove && search && sort && details) {
        remove->click();
        panel->refresh({note,next,last},100,30.);
        checkFollow("unchanged content", highlighted()==last.id && details->text().contains("00:00:03:10"));
        panel->setPlaybackFrame(99);
        checkFollow("no annotation", highlighted().isEmpty() && !details->text().contains("00:00:03:10"));
        auto sibling = next;
        sibling.id = "sibling";
        sibling.comment = "same frame alternate";
        sibling.createdTime = "2026-12-15 12:15";
        panel->refresh({note,next,sibling,last},75,30.);
        sort->setCurrentIndex(1);
        settle();
        checkFollow("same frame order", highlighted()==next.id && !remove->isEnabled());
        panel->selectById(sibling.id);
        checkFollow("explicit selection", highlighted()==sibling.id && remove->isEnabled());
        search->setText("Scene_001");
        settle();
        checkFollow("filtered", highlighted().isEmpty() && !remove->isEnabled());
        search->clear();
        settle(); // Newly laid-out cards are shown on the next Qt event pass.
        panel->setPlaybackFrame(30);
        checkFollow("other frame", highlighted()==note.id && !remove->isEnabled());
        panel->setPlaybackFrame(75);
        checkFollow("return to sibling", highlighted()==sibling.id && remove->isEnabled());
        panel->selectById({});
        checkFollow("clear selection", highlighted()==next.id && !remove->isEnabled() &&
            !selections && !jumps && !deletions);
        settle();
        for (auto* card:panel->findChildren<QFrame*>("ReviewCard")) {
            if (card->property("annId").toString()!=next.id) continue;
            QTest::mouseClick(card,Qt::LeftButton);
            break;
        }
        checkFollow("mouse click", selections==1 && jumps==1 && remove->isEnabled());
        remove->click();
        checkFollow("delete", deletions==1 && deletedId==next.id);
    }
    const bool followsFrame = followFailures.isEmpty();
    passed &= followsFrame;
    const bool background = host.testAttribute(Qt::WA_DontShowOnScreen) &&
        app.platformName() == QStringLiteral("offscreen");
    host.hide();
    settle();
    QJsonObject report{{"followFailures",followFailures},{"followsFrameSafely",followsFrame},{"selectedCardInView",autoScroll},{"clearedImmediately",cleared},{"restored",restored},{"cases",cases},{"visiblePlatformWindowsMax",maxVisible},{"backgroundMode",background},
        {"qt",qVersion()},{"passed",passed && background && maxVisible == 0}};
    std::puts(QJsonDocument(report).toJson(QJsonDocument::Compact).constData());
    return report["passed"].toBool() ? 0 : 1;
}
'''


class ResponsiveAnnotationTests(unittest.TestCase):
    def test_controls_cards_and_resize(self):
        source, build = OUT / "source", OUT / "build"
        source.mkdir(parents=True, exist_ok=True)
        qt = os.environ.get("CGPLAY_TEST_QT_ROOT") or os.environ.get("QT_ROOT")
        if not qt:
            cache = (ROOT / "build_win_full/CMakeCache.txt").read_text(encoding="utf-8")
            qt = str(Path(re.search(r"^Qt6_DIR:[^=]*=(.+)$", cache, re.M)[1].strip()).parents[2])
        (source / "runner.cpp").write_text(RUNNER, encoding="utf-8")
        files = " ".join(f'"{(ROOT / "src/features/annotation" / (name + ext)).as_posix()}"'
                         for name in ("ReviewPanel", "AnnotationToolbar") for ext in (".cpp", ".h"))
        (source / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.21)\nproject(ReviewLayout LANGUAGES CXX)\n"
            "set(CMAKE_CXX_STANDARD 20)\nset(CMAKE_AUTOMOC ON)\n"
            "find_package(Qt6 REQUIRED COMPONENTS Widgets Test)\n"
            f"add_executable(review_probe runner.cpp {files})\n"
            f'target_include_directories(review_probe PRIVATE "{ROOT.as_posix()}/src" "{ROOT.as_posix()}/src/features")\n'
            "target_compile_options(review_probe PRIVATE /utf-8)\n"
            "target_link_libraries(review_probe PRIVATE Qt6::Widgets Qt6::Test)\n", encoding="utf-8")
        for name, command in [
                ("configure", ["cmake", "-S", str(source), "-B", str(build), "-G", "Visual Studio 17 2022",
                               "-A", "x64", "-DCMAKE_PREFIX_PATH=" + qt]),
                ("build", ["cmake", "--build", str(build), "--config", "Release", "--parallel", "3"])]:
            result = subprocess.run(command, capture_output=True, creationflags=NO_WINDOW, timeout=240)
            (OUT / (name + ".log")).write_bytes(result.stdout + result.stderr)
            self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-2500:])
        for name in ("Core", "Gui", "Widgets", "Test"):
            shutil.copy2(Path(qt) / "bin" / f"Qt6{name}.dll", build / "Release")
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(Path(qt) / "plugins"))
        env["PATH"] = str(Path(qt) / "bin") + os.pathsep + env["PATH"]
        result = subprocess.run([str(build / "Release/review_probe.exe"), str(OUT)], env=env,
                                capture_output=True, creationflags=NO_WINDOW, timeout=30)
        (OUT / "runtime.log").write_bytes(result.stdout + result.stderr)
        self.assertTrue(result.stdout, (result.returncode, result.stderr[-2000:]))
        report = json.loads(result.stdout.decode("utf-8").splitlines()[-1])
        (OUT / "report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
        self.assertEqual(report["visiblePlatformWindowsMax"], 0)
        self.assertTrue(report["backgroundMode"])
        self.assertEqual(len(report["cases"]), 12)
        self.assertTrue(report["clearedImmediately"])
        self.assertTrue(report["restored"])
        self.assertTrue(report["followsFrameSafely"], report["followFailures"])
        self.assertEqual(result.returncode, 0, [case for case in report["cases"] if not case["passed"]])
        self.assertTrue(report["passed"])


if __name__ == "__main__":
    unittest.main()
