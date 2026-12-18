# Copyright (c) Bentley Systems, Incorporated. All rights reserved.
# See LICENSE.md in the repository root for full copyright notice.

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ADDON = Path(__file__).resolve().parents[1] / "iModelJsNodeAddon"
TOOLS = ("clang-cl", "llvm-lib", "llvm-rc", "lld-link", "llvm-readobj")


@unittest.skipUnless(os.name == "nt" and all(map(shutil.which, TOOLS)), "requires Windows and LLVM tools")
class WindowsStaticLinkTest(unittest.TestCase):
    def test_explicit_exports_only(self):
        with tempfile.TemporaryDirectory(prefix="WindowsStatic test ") as directory:
            root = Path(directory)

            def run(*args):
                return subprocess.check_output(args, cwd=root, text=True)

            (root / "shim.c").write_text("__declspec(dllexport) int shim(void) { return 7; }\n")
            (root / "archive.c").write_text(
                '#pragma comment(linker, "/include:retained")\n'
                "__declspec(dllimport) int shim(void);\n"
                "__declspec(dllexport) int archive_export(void) { return shim(); }\n"
            )
            (root / "retained.c").write_text("int retained(void) { return 1; }\n")
            (root / "addon.c").write_text(
                "int archive_export(void);\n"
                "__declspec(dllexport) int object_export(void) { return 1; }\n"
                "int _register_iModelJsNative_(void) { return archive_export(); }\n"
            )
            run("clang-cl", "/c", "/Zl", "shim.c", "archive.c", "retained.c", "addon.c")
            run("lld-link", "/dll", "/noentry", "/nodefaultlib", "/out:iTwinNapi.dll", "shim.obj")
            (root / "version.rc").write_text("1 RCDATA { 7 }\n")
            run("llvm-rc", "/fo", "version.res", "version.rc")
            run("llvm-lib", "/out:static input.lib", "archive.obj", "retained.obj", "version.res")
            inputs = ("addon.obj", "static input.lib", "iTwinNapi.lib")
            originals = {name: (root / name).read_bytes() for name in inputs}
            (root / "link.rsp").write_text(
                f'/dll /noentry /nodefaultlib /def:"{ADDON / "IModelJsNative-WindowsStatic.def"}"\n'
                '/out:imodeljs.node /map:imodeljs.map addon.obj "static input.lib" iTwinNapi.lib\n',
                encoding="utf-8",
            )

            run(sys.executable, str(ADDON / "linkWindowsStatic.py"), "lld-link", "@link.rsp")
            run(sys.executable, str(Path(__file__).with_name("ValidateWindowsAddonPackage.py").resolve()),
                str(root), "--external-napi", "--export", "_register_iModelJsNative_")
            self.assertIn("retained", (root / "imodeljs.map").read_text())
            for name, original in originals.items():
                self.assertEqual(original, (root / name).read_bytes(), name)


if __name__ == "__main__":
    unittest.main()
