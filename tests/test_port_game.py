import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("port_game", Path(__file__).resolve().parents[1] / "tools/port_game.py")
port = importlib.util.module_from_spec(spec)
spec.loader.exec_module(port)


class PortTests(unittest.TestCase):
    def image(self, path, machine):
        data = bytearray(128)
        data[:2] = b"MZ"
        struct.pack_into("<I", data, 60, 64)
        data[64:68] = b"PE\0\0"
        struct.pack_into("<H", data, 68, machine)
        path.write_bytes(data)

    def test_architecture_and_selection(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            game = root / "Game With Spaces.EXE"
            self.image(game, 0x14c)
            self.image(root / "unins000.exe", 0x14c)
            (root / "redist").mkdir()
            self.image(root / "redist/vcredist.exe", 0x8664)
            self.assertEqual(port.choose_exe(root), game)
            self.assertEqual(port.pe_machine(game), 0x14c)
            self.image(game, 0x8664)
            self.assertEqual(port.pe_machine(game), 0x8664)
            self.assertEqual(port.choose_exe(root, game.name), game.resolve())

    def test_invalid_file(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "bad.exe"
            p.write_bytes(b"not executable")
            with self.assertRaises(ValueError):
                port.pe_machine(p)
            with self.assertRaises(ValueError):
                port.choose_exe(Path(d))

    def test_module_fragment(self):
        # no translated modules needed
        self.assertEqual(port.module_fragment(["kernel32.dll", "user32.dll"]), "")
        # DXVK pair
        frag = port.module_fragment(["d3d11.dll"])
        self.assertIn("MODULE_RULES,d3d11,dxvk-x64/d3d11.dll,gen_d3d11,--rebase 160000000", frag)
        self.assertIn("MODULE_RULES,dxgi,dxvk-x64/dxgi.dll,gen_dxgi,--rebase 161400000", frag)
        self.assertIn("EXTRA_LIBS_FORCE += $(BUILD)/libd3d11.a $(BUILD)/libdxgi.a", frag)
        # the VC++ 2012 CRT is only translated when both DLLs are imported
        self.assertEqual(port.module_fragment(["msvcr110.dll"]), "")
        crt = port.module_fragment(["msvcr110.dll", "msvcp110.dll"])
        self.assertIn("MODULE_RULES,msvcr110,crt110/msvcr110.dll,gen_msvcr110,--rebase 162000000 --table-targets", crt)
        self.assertIn("MODULE_RULES,msvcp110,crt110/msvcp110.dll,gen_msvcp110,--rebase 162800000", crt)
        self.assertNotIn("d3d11", crt)
        # a game importing both gets one APP_FLAGS line
        both = port.module_fragment(["d3d11.dll", "msvcr110.dll", "msvcp110.dll"])
        self.assertEqual(both.count("APP_FLAGS +="), 1)
        self.assertEqual(port.needed_modules(["d3d11.dll", "msvcr110.dll", "msvcp110.dll"])[0][0], "d3d11")

    def test_find_redist(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            redist = root / "_CommonRedist/vcredist/2012"
            redist.mkdir(parents=True)
            (redist / "vcredist_x64.exe").write_bytes(b"MZ")
            (redist / "vcredist_x86.exe").write_bytes(b"MZ")
            self.assertEqual(port.find_redist(root, 64), redist / "vcredist_x64.exe")
            self.assertEqual(port.find_redist(root, 32), redist / "vcredist_x86.exe")
            (redist / "vcredist_x64.exe").unlink()
            (redist / "vcredist_x86.exe").unlink()
            self.assertIsNone(port.find_redist(root, 64))

    def test_makefile_text_quotes_space_paths(self):
        # the project Makefile must run from a directory whose name has spaces: the interpreter is quoted, and the
        # framework recipe quotes --project "$(CURDIR)" so it stays one argument.
        text = port.makefile_text("SKBurstReNewal", "senran-kagura-burst-re-newal", 64, ["d3d11.dll"])
        self.assertIn('PYTHON = "$(CURDIR)/.venv/bin/python"', text)
        self.assertIn("include $(FW)/recomp.mk", text)
        self.assertIn("MODULE_RULES,d3d11", text)
        text32 = port.makefile_text("SKGame", "senran-kagura-shinovi-versus", 32, [])
        self.assertIn("include $(FW)/win32/win32.mk", text32)
        self.assertNotIn("MODULE_RULES", text32)
        # a 32-bit build points FFMPEG_OUT at a space-free shared directory, before the framework include
        text32b = port.makefile_text("SKGame", "senran-kagura-shinovi-versus", 32, [], ffmpeg_out="/cache/ffmpeg")
        self.assertIn("FFMPEG_OUT = /cache/ffmpeg", text32b)
        self.assertLess(text32b.index("FFMPEG_OUT"), text32b.index("include $(FW)"))

    def test_cstr_escapes_game_paths(self):
        # game.c embeds the game folder (which contains spaces) through cstr, so it must stay a valid C string.
        self.assertEqual(port.cstr("/Users/chris/games/SENRAN KAGURA Burst Re Newal"),
                         '"/Users/chris/games/SENRAN KAGURA Burst Re Newal"')

    def test_no_deleted_skb_port_dependency(self):
        # the old ../SKB-port inputs are gone; DXVK comes from the pinned release and everything else from the cache
        source = Path(port.__file__).read_text()
        self.assertNotIn("SKB-port", source)
        self.assertIn("dxvk-2.7.1", port.DXVK_URL)
        with tempfile.TemporaryDirectory() as d:
            cache = port.shared_cache(Path(d) / "shared")
            self.assertTrue(cache.is_dir())

    def test_game_source_is_self_contained(self):
        # 64-bit: the app reads <app>/Contents/Resources/game and has no compiled-in Windows path / env constructor
        g64 = port.game_source_64("SENRAN KAGURA Burst Re Newal", "SKBurstReNewal.exe",
                                  "senran-kagura-burst-re-newal", "SKBurstReNewal", "SKBURSTRENEWAL", 889510)
        self.assertIn(".bundle_data = 1", g64)
        self.assertIn('.steam_app_id = 889510', g64)
        self.assertNotIn("setenv", g64)
        self.assertNotIn("games/Windows", g64)
        # 32-bit: rt_resolve_bundle_dir() points rt_game_dir at the bundle and the image is loaded from there
        g32 = port.game_source_32("Senran Kagura Shinovi Versus", "SKShinoviVersus.exe",
                                  "senran-kagura-shinovi-versus", "SKShinoviVersus", 411830)
        self.assertIn("rt_game.bundle_data = 1", g32)
        self.assertIn("rt_resolve_bundle_dir();", g32)
        self.assertIn('rt_game.image = "game/SKShinoviVersus.exe"', g32)
        self.assertNotIn("games/Windows", g32)

    def test_makefile_text_bundles_game_data(self):
        text = port.makefile_text("App", "app", 64, [],
                                  game_data="/Users/chris/games/Windows/My Game=game", app_sign="code")
        self.assertIn("GAME_DATA = /Users/chris/games/Windows/My Game=game", text)
        self.assertIn("APP_SIGN = code", text)

    def test_dxvk_x64_inputs_reuses_cache(self):
        with tempfile.TemporaryDirectory() as d:
            cache = Path(d)
            dest = cache / "dxvk-x64"
            dest.mkdir()
            for name in ("d3d11", "dxgi"):
                (dest / (name + ".dll")).write_bytes(b"cached")
            def explode(url, path):
                raise AssertionError("must not download when the cache is populated")
            self.assertEqual(port.dxvk_x64_inputs(cache, opener=explode), dest)

    def test_dxvk_x64_inputs_downloads_and_extracts(self):
        import io
        import tarfile
        with tempfile.TemporaryDirectory() as d:
            cache = Path(d)
            def fake_download(url, dest):
                self.assertEqual(url, port.DXVK_URL)
                buf = io.BytesIO()
                with tarfile.open(fileobj=buf, mode="w:gz") as tar:
                    for name in ("d3d11", "dxgi"):
                        payload = ("payload-" + name).encode()
                        info = tarfile.TarInfo("dxvk-%s/x64/%s.dll" % (port.DXVK_VERSION, name))
                        info.size = len(payload)
                        tar.addfile(info, io.BytesIO(payload))
                Path(dest).write_bytes(buf.getvalue())
            out = port.dxvk_x64_inputs(cache, opener=fake_download)
            self.assertEqual((out / "d3d11.dll").read_bytes(), b"payload-d3d11")
            self.assertEqual((out / "dxgi.dll").read_bytes(), b"payload-dxgi")

    def test_kosmickrisp_reuses_cached_stage(self):
        # a cached driver is copied into the project instead of building Mesa again
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            cached = root / "cache" / "kosmickrisp"
            cached.mkdir(parents=True)
            (cached / "libvulkan_kosmickrisp.dylib").write_bytes(b"driver")
            project = root / "SENRAN KAGURA Burst Re Newal"
            project.mkdir()
            stage = port.kosmickrisp_stage(project, root / "cache", project / "build.log", {})
            self.assertTrue((stage / "libvulkan_kosmickrisp.dylib").is_file())

    def test_kosmickrisp_existing_project_stage_wins(self):
        with tempfile.TemporaryDirectory() as d:
            project = Path(d) / "My Game"
            stage = project / "build/kosmickrisp"
            stage.mkdir(parents=True)
            (stage / "libvulkan_kosmickrisp.dylib").write_bytes(b"driver")
            def explode(*a, **k):
                raise AssertionError("must not rebuild when the project already has the stage")
            self.assertEqual(port.kosmickrisp_stage(project, Path(d) / "cache", project / "build.log", {}), stage)


if __name__ == "__main__":
    unittest.main()
