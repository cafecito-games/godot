"""Check single-address operands with the Linux editor that will ship."""

from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def check_aot_plan(editor: Path) -> None:
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        project = root / "project"
        project.mkdir()
        (project / "project.godot").write_text("config_version=5\n", encoding="utf-8")
        (project / "export_presets.cfg").write_text(
            '[preset.0]\nname="Linux"\nplatform="Linux"\nexport_filter="all_resources"\n'
            'include_filter=""\nexclude_filter=""\nscript_export_mode=4\n'
            '[preset.0.options]\nbinary_format/architecture="x86_64"\n',
            encoding="utf-8",
        )
        (project / "probe.gd").write_text(
            "@abstract\nextends RefCounted\n@abstract func sample(value: int = 7) -> void\n"
            "static func either(a: bool, b: bool) -> bool:\n    return a or b\n",
            encoding="utf-8",
        )
        plan = root / "plan.json"
        command = [editor, "--headless", "--path", project]
        subprocess.run([*command, "--import"], check=True, timeout=60)
        subprocess.run([*command, "--aot-plan", "Linux", plan], check=True, timeout=60)
        functions = json.loads(plan.read_text(encoding="utf-8"))["functions"]
        declaration = functions["res://probe.gd::sample"]
        proof = declaration["initialization"]
        counts = {"words", "jumps", "constants", "names"}
        if (
            declaration["unsupported"] != "abstract"
            or declaration["defaults"] != 1
            or set(proof) != counts | {"digest"}
            or not re.fullmatch("[a-f0-9]{64}", proof["digest"])
            or any(type(proof[key]) is not int or proof[key] < 0 for key in counts)
        ):
            raise ValueError("Invalid abstract initialization evidence")
        operations = functions["res://probe.gd::either"]["ops"]
        expected = {"write_or_left_operand", "write_or_right_operand", "write_end_or"}
        for name, _, operands in operations:
            if name in expected:
                if len(operands) != 1 or not isinstance(operands[0], list) or len(operands[0]) != 3:
                    raise ValueError(f"{name} expected one nested address, got {operands!r}")
                expected.remove(name)
        if expected:
            raise ValueError(f"Missing AOT operations: {sorted(expected)}")


if __name__ == "__main__":
    check_aot_plan(Path(sys.argv[1]).resolve())
