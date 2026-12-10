import importlib.util
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("precheck", Path(__file__).resolve().parents[1] / "tools/precheck.py")
precheck = importlib.util.module_from_spec(spec)
spec.loader.exec_module(precheck)


class MappingTests(unittest.TestCase):
    def test_32bit_symbols(self):
        # win32 shim symbols drop ".dll" and lower-case the DLL; the CRT DLLs collapse to "crt".
        self.assertEqual(precheck.imp_sym("KERNEL32.dll!Sleep"), "kernel32_Sleep")
        self.assertEqual(precheck.imp_sym("XINPUT1_3.dll!#2"), "xinput1_3_ord2")
        self.assertEqual(precheck.imp_sym("KERNEL32.dll!GetTickCount64"), "kernel32_GetTickCount64")
        self.assertEqual(precheck.imp_sym("VCRUNTIME140.dll!memcpy"), "crt_memcpy")
        self.assertEqual(precheck.imp_sym("api-ms-win-crt-runtime-l1-1-0.dll!_initterm"), "crt__initterm")

    def test_64bit_symbols(self):
        # the 64-bit shim keeps the ".dll" and the case of the function name.
        self.assertEqual(precheck.cname("ole32.dll!CoInitialize"), "ole32_dll_CoInitialize")
        self.assertEqual(precheck.cname("d3d11.dll!D3D11CreateDeviceAndSwapChain"),
                         "d3d11_dll_D3D11CreateDeviceAndSwapChain")
        self.assertEqual(precheck.cname("XINPUT1_3.dll!#2"), "XINPUT1_3_dll__2")


class ScanTests(unittest.TestCase):
    def test_runtime_symbols_expands_macros(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d) / "win32/runtime"
            root.mkdir(parents=True)
            (root / "kernel32.c").write_text(
                "// I_comment should be ignored\n"
                "SHIM(kernel32_Sleep, 1) { return 0; }\n"
                "RAWSHIM(kernel32_GetTickCount64) { c->eax = 0; }\n"
                "CSHIM(crt__initterm) { return 0; }\n"
                "void I_user32_MessageBoxA(CPU *c) { }\n")
            symbols = precheck.runtime_symbols(Path(d), 32)
            self.assertIn("I_kernel32_Sleep", symbols)
            self.assertIn("I_kernel32_GetTickCount64", symbols)
            self.assertIn("I_crt__initterm", symbols)
            self.assertIn("I_user32_MessageBoxA", symbols)
            self.assertNotIn("I_comment", symbols)

    def test_project_symbols_accepts_own_shims(self):
        with tempfile.TemporaryDirectory() as d:
            project = Path(d)
            (project / "game.c").write_text("void I_d3dx11_43_dll_D3DX11GetImageInfoFromMemory(CPU *c) { }\n")
            generated = project / "gen"
            generated.mkdir()
            (generated / "tables.c").write_text(
                '__attribute__((weak)) void I_kernel32_dll_Missing(CPU *c) { unimpl_import(c, "x"); }\n')
            symbols = precheck.project_symbols(project)
            self.assertIn("I_d3dx11_43_dll_D3DX11GetImageInfoFromMemory", symbols)
            self.assertNotIn("I_kernel32_dll_Missing", symbols)   # generated weak stub is not a real shim

    def test_module_symbols_are_strong_only(self):
        with tempfile.TemporaryDirectory() as d:
            project = Path(d)
            module = project / "gen_d3d11"
            module.mkdir()
            (module / "tables.c").write_text(
                '__attribute__((weak)) void I_d3d11_dll_Missing(CPU *c) { unimpl_import(c, "x"); }\n'
                "void I_d3d11_dll_D3D11CreateDeviceAndSwapChain(CPU *c) { rt_module_call(c, 0, 0); }\n")
            symbols = precheck.module_symbols(project)
            self.assertIn("I_d3d11_dll_D3D11CreateDeviceAndSwapChain", symbols)
            self.assertNotIn("I_d3d11_dll_Missing", symbols)


if __name__ == "__main__":
    unittest.main()
