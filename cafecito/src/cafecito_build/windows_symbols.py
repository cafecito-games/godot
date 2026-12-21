# Copyright (c) 2026 Cafecito Games LLC
# SPDX-License-Identifier: MIT
"""Split one final MinGW template link and verify the runtime and its PE companion."""

from __future__ import annotations

import os
import re
import subprocess
import tempfile
from pathlib import Path

_PREFIX = "x86_64-w64-mingw32-"


def _identity(path: Path) -> str:
    # Stream the potentially large unwind table. Require the debug directory itself
    # to point to a single CodeView record, even after objcopy moves its file data.
    ids = []
    with subprocess.Popen(
        [_PREFIX + "objdump", "-p", path], stdout=subprocess.PIPE, env={**os.environ, "LC_ALL": "C"}
    ) as process:
        assert process.stdout is not None
        for line in process.stdout:
            if b"RSDS" in line:
                ids.extend(re.findall(rb"format RSDS signature ([0-9a-f]{32}) ", line))
        if process.wait() or len(ids) != 1 or int(ids[0], 16) == 0:
            raise RuntimeError(f"{path.name} needs a single nonzero RSDS build ID")
    return ids[0].decode("ascii")


def _sections(path: Path) -> set[str]:
    headers = subprocess.check_output([_PREFIX + "objdump", "-h", path], text=True)
    if "file format pei-x86-64" not in headers:
        raise RuntimeError(f"Expected a Windows x86_64 template in {path.name}")
    return set(re.findall(r"^\s*\d+\s+(\.\S+)\s+", headers, re.MULTILINE))


def _verify_engine_line(binary: Path, companion: Path) -> None:
    # The CRT can supply its own DWARF even when every engine object lacks it.
    symbols = subprocess.check_output([_PREFIX + "nm", "--defined-only", binary])
    entry = re.search(rb"^([0-9a-f]+) T _Z13widechar_mainiPPw$", symbols, re.MULTILINE)
    if not entry:
        raise RuntimeError(f"Missing widechar_main in {binary.name}")
    frame = subprocess.check_output(
        [_PREFIX + "addr2line", "-f", "-C", "-i", "-e", companion, entry[1].decode("ascii")], text=True
    )
    if "widechar_main(" not in frame or not re.search(r"godot_windows\.cpp:[1-9]\d*", frame):
        raise RuntimeError(f"Cannot resolve widechar_main to godot_windows.cpp in {companion.name}")


def extract_windows_debug_symbols(binary: Path) -> Path:
    """Replace a linked EXE with its stripped copy only after the pair passes verification."""
    build_id = _identity(binary)
    destination = binary.with_name(binary.name + ".debug")
    with tempfile.TemporaryDirectory(dir=binary.parent) as work:
        stripped = Path(work) / binary.name
        companion = Path(work) / destination.name
        subprocess.run([_PREFIX + "objcopy", "-p", "--only-keep-debug", binary, companion], check=True)
        subprocess.run([_PREFIX + "strip", "-p", "--strip-all", "-o", stripped, binary], check=True)
        subprocess.run([_PREFIX + "objcopy", "-p", f"--add-gnu-debuglink={companion}", stripped], check=True)

        if _identity(companion) != build_id or _identity(stripped) != build_id:
            raise RuntimeError(f"RSDS build ID changed while splitting {binary.name}")
        runtime = _sections(stripped)
        if not {".pdata", ".xdata", ".gnu_debuglink"} <= runtime or any(s.startswith(".debug_") for s in runtime):
            raise RuntimeError(f"Expected a stripped EXE with unwind tables and a debug link in {binary.name}")
        if not {".debug_info", ".debug_line"} <= _sections(companion):
            raise RuntimeError(f"Missing DWARF in {companion.name}")
        _verify_engine_line(binary, companion)
        companion.replace(destination)
        stripped.replace(binary)
    return destination
