"""Pixel-level checks for the CGPlay review overlay in the export runtime."""
import os
from pathlib import Path
import sys
import unittest


class ReviewOverlayTests(unittest.TestCase):
    def test_argb_and_legacy_pixels(self):
        root = Path(__file__).resolve().parents[1]
        sys.path.insert(0, os.environ.get("CGPLAY_TOOLS_ROOT", str(root / "tools")))
        try:
            import numpy as np
            from cgplay.export.export_job import _render_annotations
        finally:
            sys.path.pop(0)

        for dtype in (np.uint8, np.float32):
            for color, expected in (("#20ff0000", 32), ("#00ff0000", 0),
                                    ("#ffff0000", 255), ("#ff0000", 220)):
                with self.subTest(dtype=dtype, color=color):
                    frame = np.zeros((64, 64, 3), dtype=dtype)
                    _render_annotations(frame, 1, [{
                        "frame": 1, "type": 4, "color": color,
                        "points": [{"x": 4, "y": 32}, {"x": 60, "y": 32}],
                    }])
                    factor = 255 if dtype == np.float32 else 1
                    np.testing.assert_allclose(frame[32, 32] * factor, [0, 0, expected], atol=0.01)
                    self.assertFalse(frame[2, 2].any())


if __name__ == "__main__":
    unittest.main()
