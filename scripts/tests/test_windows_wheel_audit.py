"""Check deployment failures by changing an actual built Windows wheel."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import re
import sys
import tempfile
import unittest
import zipfile

_WHEEL: Path | None = None
_spec = importlib.util.spec_from_file_location(
    "audit_wheel", Path(__file__).resolve().parents[1] / "audit_wheel.py"
)
assert _spec is not None and _spec.loader is not None
_audit = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_audit)


@unittest.skipUnless(sys.platform == "win32", "Windows PE deployment audit")
class WindowsWheelAuditTest(unittest.TestCase):
    def setUp(self):
        if _WHEEL is None:
            self.skipTest("Pass an actual Windows wheel to this script")
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        with zipfile.ZipFile(_WHEEL) as archive:
            archive.extractall(self.root)
        self.native = next((self.root / "a11").glob("_native*.pyd"))
        tag = re.search(
            r"-cp(\d+)-cp\d+-(win_amd64|win_arm64)\.whl$", _WHEEL.name
        )
        assert tag is not None, _WHEEL
        self.abi, self.arch = tag.groups()

    def test_built_wheel_has_resolvable_native_dependencies(self):
        for path in self.root.rglob("*"):
            if path.suffix.lower() in {".pyd", ".dll", ".exe"}:
                _audit._audit_windows(path, self.arch, self.abi)
        _audit._audit_vendored_symbols(self.native)

    def test_removing_cpp_runtime_is_rejected(self):
        runtime = next(
            path
            for path in self.native.parent.iterdir()
            if path.name.lower() == "msvcp140.dll"
        )
        runtime.unlink()
        with self.assertRaisesRegex(RuntimeError, "(?i)unbundled.*msvcp140"):
            _audit._audit_windows(self.native, self.arch, self.abi)

    def test_foreign_architecture_is_rejected(self):
        other = "win_amd64" if self.arch == "win_arm64" else "win_arm64"
        with self.assertRaisesRegex(RuntimeError, "wrong PE architecture"):
            _audit._audit_windows(self.native, other, self.abi)

    def test_wrong_python_abi_is_rejected(self):
        with self.assertRaisesRegex(RuntimeError, "(?i)unbundled.*python"):
            _audit._audit_windows(self.native, self.arch, "399")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_windows_wheel_audit.py WHEEL")
    _WHEEL = Path(sys.argv.pop()).resolve()
    unittest.main()
