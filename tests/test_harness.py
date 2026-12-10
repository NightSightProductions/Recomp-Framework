import importlib.util
import struct
import tempfile
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("test_harness", Path(__file__).resolve().parents[1] / "tools/test_harness.py")
harness = importlib.util.module_from_spec(spec)
spec.loader.exec_module(harness)


def bmp(path, w, h, pixel):
    """Write a 32-bit top-down BMP; pixel(x, y) -> (r, g, b)."""
    row = 4 * w
    body = bytearray()
    for y in range(h):
        for x in range(w):
            r, g, b = pixel(x, y)
            body += bytes((b, g, r, 255))
    header = bytearray(54)
    header[0:2] = b"BM"
    struct.pack_into("<I", header, 2, 54 + len(body))
    struct.pack_into("<I", header, 10, 54)
    struct.pack_into("<I", header, 14, 40)
    struct.pack_into("<i", header, 18, w)
    struct.pack_into("<i", header, 22, -h)   # top-down, like the runtime captures
    struct.pack_into("<H", header, 26, 1)
    struct.pack_into("<H", header, 28, 32)
    Path(path).write_bytes(bytes(header) + bytes(body))
    assert len(body) == row * h


class AnalyzeTests(unittest.TestCase):
    def test_black(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "b.bmp"
            bmp(p, 64, 64, lambda x, y: (0, 0, 0))
            f = harness.analyze(str(p))
            self.assertEqual(f.label, "black")
            self.assertLess(f.nonblack_pct, 1)

    def test_hud_only_center_black(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "h.bmp"
            # white frame border, black middle -> content only at the edges
            bmp(p, 64, 64, lambda x, y: (255, 255, 255) if x < 4 or x >= 60 or y < 4 or y >= 60 else (0, 0, 0))
            f = harness.analyze(str(p))
            self.assertEqual(f.label, "hud_only")

    def test_flat_fill(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "f.bmp"
            bmp(p, 64, 64, lambda x, y: (40, 40, 60))   # uniform non-black = a clear color
            f = harness.analyze(str(p))
            self.assertEqual(f.label, "flat")

    def test_scene_detail(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "s.bmp"
            bmp(p, 64, 64, lambda x, y: ((x * 4) % 256, (y * 4) % 256, ((x + y) * 2) % 256))
            f = harness.analyze(str(p))
            self.assertEqual(f.label, "scene")
            self.assertGreater(f.center_stddev, 8)

    def test_ppm(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "p.ppm"
            Path(p).write_bytes(b"P6\n2 1\n255\n" + bytes((10, 20, 30, 200, 100, 50)))
            w, h, rows = harness._load_pixels(str(p))
            self.assertEqual((w, h), (2, 1))
            self.assertEqual(rows[0][1], (200, 100, 50))


class ScriptTests(unittest.TestCase):
    def test_lines(self):
        s = harness.Script(origin=2.0)
        s.key("return").wait(0.5).pad("start").shot("/tmp/x.bmp")
        lines = s.text().strip().splitlines()
        self.assertEqual(lines[0], "t=2.000 key=return press hold=60")
        self.assertEqual(lines[1], "t=2.500 pad=start press hold=80")
        self.assertEqual(lines[2], "t=2.500 shot=/tmp/x.bmp")

    def test_monotonic(self):
        s = harness.Script()
        s.key("a", at=1).key("b", at=0.5)   # never goes backwards
        self.assertEqual(len(s.lines), 2)
        self.assertTrue(s.t >= 1.0)


if __name__ == "__main__":
    unittest.main()
