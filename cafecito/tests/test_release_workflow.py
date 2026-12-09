"""Guards the release workflow invariants that native-crash symbolication depends on.

Server-side symbolication resolves an engine frame by matching the crashing
image's debug ID to DWARF from an uploaded debug file. DWARF cannot be added
after compilation, and `godot-ext` only performs the final link against the
prebuilt objects a Relink Kit ships -- so if these builds ever compile without
debug symbols again, every engine frame in an iOS or Android crash report
silently degrades to a hex address. The same is true of the ELF build ID that an
Android debug ID is derived from. Both are one-line settings that nothing else
in the build fails without, which is why they are asserted here.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
RELEASE_WORKFLOW = REPOSITORY_ROOT / ".github/workflows/release.yml"
ANDROID_DETECT = REPOSITORY_ROOT / "platform/android/detect.py"

SYMBOLICATED_JOBS = ("build-ios", "build-android")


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


class ReleaseWorkflowDebugSymbolsTest(unittest.TestCase):
    """iOS and Android Relink Kits must be compiled with DWARF."""

    def setUp(self) -> None:
        self.jobs = _job_blocks(RELEASE_WORKFLOW.read_text(encoding="utf-8"))

    def test_symbolicated_jobs_exist(self) -> None:
        for job_name in SYMBOLICATED_JOBS:
            self.assertIn(job_name, self.jobs, f"{job_name} is no longer a release job")

    def test_ios_and_android_builds_request_debug_symbols(self) -> None:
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
