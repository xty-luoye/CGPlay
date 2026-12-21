"""CGPlay inspection contracts and independent checks of native player receipts.

Run the player in an isolated --automation-background profile with
CGPLAY_SMOKE_GROUPS=playback-interaction and CGPLAY_INSPECTION_FIXTURES
set to the local test media directory. Use the six-second 24 fps source
clip and CGPLAY_SMOKE_EVIDENCE_DIR for the output directory. Run
python -B tests/test_review_inspection.py --verify <output directory>
to check the actual pixels, shot report, note text and offline board.
"""
import base64
import csv
from html.parser import HTMLParser
import json
from pathlib import Path
import re
import struct
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"
TESTS = ROOT / "tests"


def read(path):
    return path.read_text(encoding="utf-8-sig")


def manifest():
    return json.loads(read(TESTS / "automation_coverage_manifest.json"))["inspectionWorkspace"]


def require(condition, description):
    if not condition:
        raise AssertionError(description)


def png_size(data):
    require(data[:8] == b"\x89PNG\r\n\x1a\n" and data[12:16] == b"IHDR", "invalid PNG")
    return struct.unpack(">II", data[16:24])


class Page(HTMLParser):
    def __init__(self):
        super().__init__()
        self.images = []
        self.swatches = 0

    def handle_starttag(self, tag, attrs):
        require(tag not in {"script", "link", "iframe", "form", "object", "embed", "base"}, tag)
        require(not any(k.startswith("on") or k in {"href", "srcset"} for k, _ in attrs), tag)
        if tag == "img":
            source = dict(attrs)["src"]
            prefix = "data:image/jpeg;base64,"
            require(source.startswith(prefix), "board references external asset")
            image = base64.b64decode(source[len(prefix):], validate=True)
            require(image.startswith(b"\xff\xd8") and image.endswith(b"\xff\xd9"), "invalid JPEG")
            self.images.append(image)
        if tag == "span":
            self.swatches += 1


def verify(directory):
    native = json.loads(read(directory / "report.json"))
    process = json.loads(read(directory / "process.json"))
    require(process["backgroundMode"] and process["visibleAutomationWindowsMax"] == 0 and
            process["exitCode"] == 0 and not process["timedOut"], "native process")
    require(native["automation"]["background"] and native["automation"]["visiblePlatformWindows"] == 0,
            "native window visibility")
    rows = native["results"]
    require(native["summary"] == {"pass": len(rows), "fail": 0, "skip": 0}, "failed or skipped")
    found = {row["name"]: row["details"] for row in rows if row["status"] == "PASS"}
    for area in manifest()["areas"].values():
        for name in area["checks"]:
            data = found[name]
            require(data["background"] and data["nativeVisibleWindows"] == 0, name)
    for channel, value in zip("RGBA", (191, 115, 32, 128)):
        colors = [row["details"]["color"] for row in rows if row["name"] == "Native grayscale Channel" + channel]
        require(len(colors) == (2 if channel == "R" else 1), channel)
        for color in colors:
            actual = bytes.fromhex(color.lstrip("#"))
            require(len(actual) == 3 and max(abs(n-value) for n in actual) <= 3, color)
    with (directory / "framing.csv").open(encoding="utf-8", newline="") as stream:
        frames = list(csv.DictReader(stream))
    require(len(frames) == 48, "missing scan samples")
    for i, row in enumerate(frames, 1):
        require(int(row["source_frame"]) == int(row["plate_frame"]) == i, row)
        require(int(row["meshes"]) == 35 and int(row["vertices"]) == 8674, row)
        inside = int(row["inside"])
        require(0 <= inside <= 8674 and abs(float(row["inside_percent"]) - inside * 100 / 8674) < .00051, row)
    require(int(frames[0]["inside"]) == 8663 and int(frames[-1]["inside"]) == 1923, "projected vertex counts")
    require(int(frames[-1]["fully_outside"]) == 17 and frames[-1]["status"] == "mesh_out", frames[-1])
    require(sum(row["status"] != "in" for row in frames) == 27, "framing transitions")
    with (directory / "beacon.csv").open(encoding="utf-8", newline="") as stream:
        path = list(csv.DictReader(stream))
    require(len(path) == 48 and all(row["meshes"] == "1" for row in path), "motion path rows")
    for row, expected in ((path[0],(.51584846,.23264539)), (path[23],(.57637709,.42586458)), (path[-1],(.11582009,.13607216))):
        require(max(abs(float(row[key])-value) for key,value in zip(("center_x","center_y"), expected)) < .00001, row)
    for name in ("RobotReview", "Offset"):
        setup = json.loads(read(directory / "review-assets" / (name+".cgshot")))
        require(setup["format"] == "CGPlayShot/1" and setup["model"] == "RobotShot.abc", setup)
        require(setup["plate"] == "RobotPlate.mov" and setup["filter"] == "Beacon", setup)
        require(setup["offset"] == (3 if name == "Offset" else 0), setup)
        require(setup["tick"] == (17 if name == "Offset" else 23), setup)
    lights = json.loads(read(directory / "key.cglight"))
    require(lights["format"] == "CGPlayLights/1" and len(lights["layers"])==3, "lights")
    require([a["name"] for a in lights["layers"] if a["solo"] and a["ev"]==1] == ["Key"], lights)
    require(png_size((directory / "key-mix.png").read_bytes()) == (512,288), "light proxy")
    require(png_size((directory / "full-mix.png").read_bytes()) == (512,288), "light proxy")
    anchor = found["Shot anchor"]
    require(anchor["frame"] == 15 and "参考片第 33 帧" in anchor["info"], anchor)
    require(found["Shot restores camera comparison after reviewing outside"]["orange"] > 500, "frustum mask")
    saved = json.loads(read(directory / "demo.cgboard"))
    require(saved["format"] == "CGPlayBoard/1" and len(saved["cards"]) == 3, "editable board")
    for card in saved["cards"]:
        require(set(card) == {"title", "note", "image"}, "unexpected metadata")
        require(not re.search(r"[/\\]", card["title"]), "leaked path")
        size = png_size(base64.b64decode(card["image"], validate=True))
        require(0 < min(size) <= max(size) <= 1080, "invalid proxy")
    page = read(directory / "board.html")
    parser = Page()
    parser.feed(page)
    parser.close()
    require(len(parser.images) == 3 and parser.swatches >= 9 and "&lt;script&gt;" in page, "offline HTML")
    require("default-src 'none'" in page and "img-src data:" in page, "offline policy")
    showcase = read(directory / "movement.html")
    clean = Page()
    clean.feed(showcase)
    clean.close()
    require(len(clean.images) == 3 and "手腕" in showcase and "夹爪" in showcase and "底座" in showcase, "visual sequence")
    require(all(text not in showcase for text in ("&lt;script","D:/","E:/","file://")), "unexpected showcase data")
    require(png_size((directory / "grid.png").read_bytes()) == (1712, 532), "contact sheet")
    require("00:00:01:09    检查相机视角" in read(directory / "notes.txt"), "note timecode")
    for shot in ("paired", "outside", "overlay", "wipe", "skin", "ocio", "layer-browser",
                 "light-mix", "light-wipe", "light-recipe", "scope-heat", "scope-refresh", "inspiration", "notebook",
                 "trajectory", "path_overlay", "dense", "trajectory-proof", "movement", "reopened"):
        require(min(png_size((directory / (shot + ".png")).read_bytes())) >= 200, shot)
    return {"backgroundMode": True, "visiblePlatformWindowsMax": 0, "native": len(rows),
            "framingRows": len(frames), "offlineCards": len(parser.images)}


class ReviewInspectionTests(unittest.TestCase):
    def test_registered_evidence_is_implemented(self):
        cfg = manifest()
        source = read(ROOT / cfg["native"])
        self.assertIn('qApp->property("cgplay.automationBackground").toBool()', source)
        self.assertIn('startsWith(QStringLiteral("CGPlayAutomation_"))', source)
        for name, area in cfg["areas"].items():
            self.assertIn(f'runPart("{name}")', source)
            for check in area["checks"]:
                if check.startswith("Shot ") and len(check.split()) == 2:
                    self.assertIn('shot("' + check[5:] + '"', source)
                elif check.startswith("Native grayscale "):
                    self.assertIn('"' + check.split()[-1] + '"', source)
                elif check.startswith("Set sleep timer"):
                    self.assertIn("Set sleep timer %1 min", source)
                else:
                    self.assertIn(check, source)
        for key in ("test", "launchTest"):
            self.assertIn(cfg["settings"][key], read(SRC / "ui/app/MainWindowAutomationSettings.cpp"))

    def test_viewer_is_built_in_both_executables(self):
        source = read(SRC / "CMakeLists.txt")
        for name in ("LightMixer", "ReviewInspector", "FrameScope"):
            self.assertEqual(source.count(f"ui/viewer/{name}.cpp"), 2)
        for name in ("ShotWorkspace", "ShotModel", "InspirationBoard", "PlaybackTools"):
            self.assertEqual(source.count(f"ui/app/{name}.cpp"), 1)
        quicklook = source.split("set(CGPLAY_QUICKLOOK_SOURCES", 1)[1].split("if(CGPLAY_ENABLE_AGENT_CONSOLE)", 1)[0]
        self.assertNotIn("AnnotationOverlay.cpp", quicklook)
        self.assertEqual(source.count("features/annotation/AnnotationOverlay.cpp"), 2)
        self.assertIn("CGPLAY_SHOT_SDK", source)
        self.assertIn("CGPLAY_SHOT_IO", source)

    def test_shot_pairing_and_scanning_share_the_evaluator(self):
        source = read(SRC / "ui/app/ShotWorkspace.cpp")
        self.assertIn("sources.evaluate(seconds,*pair.pose)", source)
        self.assertIn("sources.evaluate(i/fps,pose)", source)
        self.assertIn("if (ticket != revision)", source)
        self.assertIn("pair.stats = checkFrustum", source)
        self.assertNotIn("checkFrustum(", source.split("void updateInfo()",1)[1].split("void refreshAudit()",1)[0])
        self.assertIn("previous.reference.lock() == sources.movie", source)
        self.assertIn("if (serial != serials[which])", source)
        self.assertIn("if (promise.isCanceled())", source)
        self.assertIn("QSaveFile out(file)", source)
        self.assertNotIn("->seekToFrame(", source)
        self.assertNotIn("->openFile(", source)

    def test_geometry_and_reference_are_local(self):
        source = read(SRC / "ui/app/ShotModel.cpp")
        for marker in ("AbcCoreOgawa", "ufbx_evaluate_scene", "ufbx_triangulate_face",
                       "evaluate_skinning", "opts.load_external_files = false",
                       '"protocol_whitelist", "file"', "av_seek_frame", "avcodec_flush_buffers"):
            self.assertIn(marker, source)
        self.assertNotIn("QProcess", source)

    def test_ocio_dialog_smoke_matches_a_stable_control(self):
        smoke = read(SRC / "ui/app/MainWindowAutomationPlayback.cpp")
        dialog = read(SRC / "services/ocio/OcioManager.cpp")
        self.assertIn('dlg.setObjectName(QStringLiteral("OcioDisplayDialog"))', dialog)
        self.assertIn('dialog->objectName() != QStringLiteral("OcioDisplayDialog")', smoke)
        self.assertNotIn('windowTitle().contains("OCIO")', smoke)

    def test_local_setup_and_native_shortcuts(self):
        code = read(SRC / "ui/app/ShotWorkspace.cpp")
        for value in ("canonicalFilePath()", "CGPlayShot/1", "openSetup", "sourceTime",
                      "modelScale", "QSaveFile output", "setupTicket", "drawTrail", "pose.cameras"):
            self.assertIn(value, code)
        for keys, check in manifest()["areas"]["shot"]["localShortcuts"].items():
            self.assertIn(check, manifest()["areas"]["shot"]["checks"])
            for key in keys.split():
                self.assertIn("Qt::Key_"+key, code)
                self.assertIn("playbackInteractionKey(canvas,Qt::Key_"+key+")", read(ROOT / manifest()["native"]))

    def test_color_and_data_layers(self):
        source = read(SRC / "ui/viewer/ViewerWidget.cpp")
        self.assertIn("ftk::AlphaBlend::Premultiplied", source)
        self.assertIn("ftk::AlphaBlend::None", source)
        inspector = read(SRC / "ui/viewer/ReviewInspector.cpp")
        self.assertIn("dataLayer() || _channel == Channel::Alpha", inspector)
        self.assertIn("player->setVideoLayer(index)", inspector)
        self.assertIn("!player->getCompare().empty()", inspector)

    def test_additive_scene_linear_order_and_budget(self):
        code = read(SRC / "ui/viewer/LightMixer.cpp")
        self.assertIn("96*1024*1024", code)
        self.assertIn("timeline->cancelRequests", code)
        self.assertIn("QtConcurrent::run", code)
        self.assertLess(code.index("sum.rgb[i] +="), code.index("out.peak ="))
        self.assertLess(code.index("out.peak ="), code.index("v *= exposure"))
        self.assertIn("std::isfinite(value)", code)

    def test_untrusted_note_is_plain_text(self):
        code = read(SRC / "ui/app/InspirationBoard.cpp")
        for marker in ("card.caption.toHtmlEscaped()", "card.title.toHtmlEscaped()", "QSaveFile",
                       "guard.matches(card.path)", "QByteArray::AbortOnBase64DecodingErrors",
                       "default-src 'none'", "const int limit", "maxFile"):
            self.assertIn(marker, code)
        parser = Page()
        with self.assertRaises(AssertionError):
            parser.feed("<img src='file:///unknown.png'>")
        with self.assertRaises(AssertionError):
            Page().feed("<script>alert(1)</script>")

    def test_notebook_async_result_binding(self):
        source = read(SRC / "ui/app/PlaybackTools.cpp")
        self.assertIn("generation!=ticket || !valid()", source)
        self.assertIn("notes[path]", source)
        self.assertIn("12*1024*1024", source)
        self.assertIn("timer->setSingleShot(true)", source)
        self.assertEqual(re.findall(r"SubtitleGenerationService::(\w+)", source), ["readSubtitleFile"])
        self.assertNotIn("QNetwork", source)

    def test_capture_does_not_run_continuously(self):
        source = read(SRC / "ui/viewer/FrameScope.cpp")
        self.assertIn("hasDrawnSourceFrame()", source)
        self.assertIn("captureVisiblePicture(view)", source)
        self.assertEqual(source.count("scopePicture(_view)"), 2)
        self.assertIn("populate(modes->currentIndex())", source)
        self.assertNotIn("currentFrameChanged", source)
        self.assertNotIn("QTimer", source)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--verify":
        print(json.dumps(verify(Path(sys.argv[2]))))
    else:
        unittest.main()
