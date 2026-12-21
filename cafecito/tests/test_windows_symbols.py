# Copyright (c) 2026 Cafecito Games LLC
# SPDX-License-Identifier: MIT
"""Exercise the release split with real cross-binutils, including negative inputs."""

from __future__ import annotations

import shutil
import struct
import subprocess
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path
from unittest.mock import patch

from cafecito_build import windows_symbols
from cafecito_build.cli import build_argument_parser

CXX = "x86_64-w64-mingw32-g++"


@unittest.skipUnless(shutil.which(CXX), "requires the x86_64 MinGW toolchain")
class WindowsSymbolsTest(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "bin").mkdir()
        self.binary = self.root / "bin/godot.windows.template_release.x86_64.exe"
        self.companion = self.binary.with_suffix(".exe.debug")
        self.source = self.root / "godot_windows.cpp"
        self.source.write_text(
            "int widechar_main(int argc, wchar_t **) { return argc; }\n"
            "int main() { return widechar_main(0, nullptr); }\n",
            encoding="ascii",
        )

    def build(self, debug: bool = True, build_id: bool = True) -> None:
        flags = ["-gdwarf-5", "-g1"] if debug else ["-g0"]
        if build_id:
            flags.append("-Wl,--build-id,--no-insert-timestamp")
        subprocess.run([CXX, "-O2", *flags, self.source, "-o", self.binary], check=True)

    def test_split_keeps_identity_and_strips_runtime(self) -> None:
        self.build()
        identity = windows_symbols._identity(self.binary)
        self.assertEqual(windows_symbols.extract_windows_debug_symbols(self.binary), self.companion)
        for path in (self.binary, self.companion):
            self.assertEqual(windows_symbols._identity(path), identity)
        self.assertNotIn(".debug_info", windows_symbols._sections(self.binary))
        self.assertIn(".debug_info", windows_symbols._sections(self.companion))
        link = self.companion.name.encode() + b"\0"
        crc = struct.pack("<I", zlib.crc32(self.companion.read_bytes()))
        self.assertIn(link + bytes(-len(link) % 4) + crc, self.binary.read_bytes())

    def test_rejects_a_kit_without_engine_dwarf_even_if_the_crt_has_symbols(self) -> None:
        self.build(debug=False)
        with self.assertRaisesRegex(RuntimeError, "DWARF|widechar_main"):
            windows_symbols.extract_windows_debug_symbols(self.binary)
        self.assertFalse(self.companion.exists())

    def test_rejects_missing_id(self) -> None:
        self.build(build_id=False)
        with self.assertRaisesRegex(RuntimeError, "RSDS"):
            windows_symbols.extract_windows_debug_symbols(self.binary)
        self.assertFalse(self.companion.exists())

    def test_mismatch_does_not_replace_input_or_publish_companion(self) -> None:
        self.build()
        original = self.binary.read_bytes()
        with patch.object(windows_symbols, "_identity", side_effect=["a", "a", "b"]):
            with self.assertRaisesRegex(RuntimeError, "RSDS"):
                windows_symbols.extract_windows_debug_symbols(self.binary)
        self.assertEqual(self.binary.read_bytes(), original)
        self.assertFalse(self.companion.exists())

    def test_runtime_and_symbols_are_separate_for_each_target(self) -> None:
        self.build()
        original = self.binary.read_bytes()
        output = self.root / "out"
        for target in ("template_debug", "template_release"):
            name = f"godot.windows.{target}.x86_64.exe"
            (self.root / "bin" / name).write_bytes(original)
            command = build_argument_parser().parse_args([
                "--repo-root",
                str(self.root),
                "package-windows-template",
                "--target",
                target,
                "--output-dir",
                str(output),
            ])
            self.assertEqual(command.handler(command), 0)
            self.assertEqual((self.root / "bin" / name).read_bytes(), original)
            for suffix, member in (("", name), ("-native-symbols", name + ".debug")):
                with zipfile.ZipFile(output / f"windows-{target}{suffix}.zip") as archive:
                    self.assertEqual(archive.namelist(), [member])
                    self.assertIsNone(archive.testzip())
