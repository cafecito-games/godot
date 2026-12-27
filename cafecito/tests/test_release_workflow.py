"""Guard release toolchains, packaging and native crash symbolication.

Relink Kits must contain engine DWARF from compilation. Each final Windows
link needs its own companion, even when both links use the same kit.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
RELEASE_WORKFLOW = REPOSITORY_ROOT / ".github/workflows/release.yml"
ANDROID_DETECT = REPOSITORY_ROOT / "platform/android/detect.py"

SYMBOLICATED_JOBS = ("build-ios", "build-android", "build-windows")


def _job_blocks(workflow_text: str) -> dict[str, str]:
    """Split a workflow into its top-level job bodies, keyed by job name."""
    job_heading = re.compile(r"^  ([A-Za-z0-9_-]+):$")
    blocks: dict[str, list[str]] = {}
    current: list[str] | None = None
    in_jobs = False
    for line in workflow_text.splitlines():
        if line.startswith("jobs:"):
            in_jobs = True
            continue
        if not in_jobs:
            continue
        if line and not line.startswith(" "):
            break
        heading = job_heading.match(line)
        if heading is not None:
            current = blocks.setdefault(heading.group(1), [])
            continue
        if current is not None:
            current.append(line)
    return {name: "\n".join(lines) for name, lines in blocks.items()}


def _build_invocations(job_body: str) -> list[str]:
    """Return each `cafecito-build build` command in a job, backslash joins resolved."""
    joined = re.sub(r"\\\n\s*", " ", job_body)
    return [line.strip() for line in joined.splitlines() if re.search(r"cafecito-build build(?!-)", line)]


class LinuxReleaseWorkflowTest(unittest.TestCase):
    def test_editor_and_template_kits_use_clang_and_lld(self) -> None:
        jobs = _job_blocks(RELEASE_WORKFLOW.read_text(encoding="utf-8"))
        for job in ("build-linux-editor", "build-linux"):
            with self.subTest(job=job):
                body = jobs[job]
                (build,) = _build_invocations(body)
                self.assertIn("--extra-flag use_llvm=yes", build)
                self.assertIn("--extra-flag linker=lld", build)
                self.assertRegex(body, r'--manifest "bin/[^"]+\.llvm\.relink\.json"')


class ReleaseWorkflowDebugSymbolsTest(unittest.TestCase):
    """iOS, Android and Windows Relink Kits must be compiled with DWARF."""

    def setUp(self) -> None:
        self.jobs = _job_blocks(RELEASE_WORKFLOW.read_text(encoding="utf-8"))

    def test_windows_packages_each_final_link(self) -> None:
        body = self.jobs["build-windows"]
        self.assertIn("cafecito-build package-windows-template", body)
        self.assertIn("cafecito-build package-relink-kit", body)
        self.assertNotIn("mingw32-strip", body)

    def test_macos_release_keeps_dwarf_in_kit_and_strips_runtime(self) -> None:
        body = self.jobs["build-macos-arm64"]
        self.assertIn('if [[ "${{ matrix.target }}" == template_release ]]; then', body)
        self.assertIn("symbol_flags+=(--debug-symbols", body)
        self.assertIn("linkflags=-Wl,-dead_strip", body)
        self.assertIn('"${symbol_flags[@]}"', _build_invocations(body)[0])
        self.assertIn("if: matrix.target == 'template_release'", body)
        steps = ["package-relink-kit", "xcrun strip -S -x", "codesign --verify", "Upload macOS binary"]
        positions = [body.index(step) for step in steps]
        self.assertEqual(positions, sorted(positions))

    def test_symbolicated_jobs_exist(self) -> None:
        for job_name in SYMBOLICATED_JOBS:
            self.assertIn(job_name, self.jobs, f"{job_name} is no longer a release job")

    def test_builds_request_debug_symbols(self) -> None:
        for job_name in SYMBOLICATED_JOBS:
            invocations = _build_invocations(self.jobs[job_name])
            self.assertTrue(invocations, f"{job_name} no longer runs `cafecito-build build`")
            for invocation in invocations:
                self.assertIn(
                    "--debug-symbols",
                    invocation,
                    f"{job_name} builds a Relink Kit without DWARF: {invocation}",
                )


class AndroidBuildIdTest(unittest.TestCase):
    """An Android ELF debug ID is derived from `.note.gnu.build-id`."""

    def test_android_links_with_build_id(self) -> None:
        self.assertIn(
            "-Wl,--build-id",
            ANDROID_DETECT.read_text(encoding="utf-8"),
            "platform/android/detect.py no longer emits an ELF build ID",
        )


if __name__ == "__main__":
    unittest.main()
