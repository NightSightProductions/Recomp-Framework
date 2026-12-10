import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

MAKE_APP = Path(__file__).resolve().parents[1] / "tools/make_app.py"


def tiny_png(w=2, h=2, rgb=(200, 30, 30)):
    """A minimal RGB PNG, so the test does not depend on a real game icon."""
    def chunk(tag, data):
        body = tag + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)
    raw = b"".join(b"\x00" + bytes(rgb) * w for _ in range(h))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw))
            + chunk(b"IEND", b""))


class MakeAppTests(unittest.TestCase):
    def run_app(self, root, extra):
        binary = root / "boot"
        binary.write_bytes(b"#!/bin/sh\ntrue\n")
        game_exe = root / "Game.exe"
        game_exe.write_bytes(b"MZ")
        icon = root / "icon.png"
        icon.write_bytes(tiny_png())
        app = root / "TestApp.app"
        cmd = [sys.executable, str(MAKE_APP), str(binary), str(game_exe), str(app),
               "--name", "TestApp", "--display-name", "Test App", "--bundle-id", "com.test.app",
               "--sign", "none", "--no-vulkan", "--icon", str(icon)] + extra
        out = subprocess.run(cmd, capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr)
        return app, out.stdout

    def test_game_data_is_bundled_and_preserved(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            src = root / "Game With Spaces"
            (src / "sub").mkdir(parents=True)
            (src / "a.txt").write_text("hello")
            (src / "sub" / "b.txt").write_text("world")
            app, out = self.run_app(root, ["--game-data", "%s=game" % src])
            bundled = app / "Contents/Resources/game"
            self.assertEqual((bundled / "a.txt").read_text(), "hello")
            self.assertEqual((bundled / "sub" / "b.txt").read_text(), "world")
            self.assertTrue((app / "Contents/MacOS/TestApp").is_file())
            # --sign none must not create a code signature
            self.assertFalse((app / "Contents/_CodeSignature").exists())
            self.assertIn("bundled game data", out)
            inode = (bundled / "a.txt").stat().st_ino
            # a rebuild keeps the already-bundled folder (no re-copy of gigabytes)
            _, out2 = self.run_app(root, ["--game-data", "%s=game" % src])
            self.assertIn("kept bundled game data", out2)
            self.assertEqual((bundled / "a.txt").stat().st_ino, inode)
            self.assertEqual((bundled / "a.txt").read_text(), "hello")

    def test_rejects_bad_sign_mode(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "boot").write_bytes(b"x")
            (root / "Game.exe").write_bytes(b"MZ")
            (root / "icon.png").write_bytes(tiny_png())
            out = subprocess.run([sys.executable, str(MAKE_APP), str(root / "boot"), str(root / "Game.exe"),
                                  str(root / "X.app"), "--sign", "sometimes", "--icon", str(root / "icon.png")],
                                 capture_output=True, text=True)
            self.assertNotEqual(out.returncode, 0)
            self.assertIn("--sign", out.stderr + out.stdout)


if __name__ == "__main__":
    unittest.main()
