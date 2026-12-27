"""Paired encrypted release probe with disposable, matching Linux tools."""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import tempfile
from pathlib import Path

SOURCE = """@abstract
extends RefCounted
const LIMIT = 10
func helper() -> int:
    return 5
func other() -> int:
    return 6
@abstract func plain() -> void
@abstract func required(value: int) -> void
@abstract func literal(value: int = 7) -> void
@abstract func named(value: int = LIMIT) -> void
@abstract func collection(value: Array = [1, 2]) -> void
@abstract func multiple(x: int = 3, y: int = 4) -> void
@abstract func computed(value: int = helper() + 2) -> void
@abstract class Inner:
    @abstract func nested(value: int = 9) -> void
"""
PRESET = """[preset.0]
name="Linux"
platform="Linux"
runnable=true
export_filter="all_resources"
include_filter=""
exclude_filter=""
encryption_include_filters="*"
encryption_exclude_filters=""
encrypt_pck=true
encrypt_directory=true
script_export_mode=4
[preset.0.options]
binary_format/embed_pck=true
binary_format/architecture="x86_64"
texture_format/s3tc_bptc=true
"""
SCRIPT = "res://probe.gd"
COUNTS = ("words", "jumps", "constants", "names")


def require(condition: bool) -> None:
    if not condition:
        raise ValueError("Invalid declaration evidence")


def probe(editor: Path, templates: Path, root: Path, source: str, *, mixed: bool = False) -> tuple[dict, dict]:
    project = root / "project"
    project.mkdir(parents=True)
    home = root / "home"
    env = {"HOME": str(home), "PATH": os.environ["PATH"], "LANG": "C.UTF-8"}
    version = subprocess.check_output([editor, "--version"], env=env, stderr=subprocess.PIPE, text=True, timeout=30)
    match = re.match(r"\d+\.\d+\.\d+\.stable\b", version)
    if not match:
        raise ValueError("Expected stable Linux editor")
    target = home / ".local/share/godot/export_templates" / match[0]
    target.parent.mkdir(parents=True)
    target.symlink_to(templates, target_is_directory=True)
    (project / "project.godot").write_text(
        'config_version=5\n[application]\nconfig/name="Probe"\nrun/main_scene="res://main.tscn"\n'
    )
    (project / "main.tscn").write_text('[gd_scene format=3]\n\n[node name="Root" type="Node"]\n')
    (project / "probe.gd").write_text(source)
    (project / "export_presets.cfg").write_text(PRESET)

    def run(*args: str | Path) -> None:
        subprocess.run(
            [editor, "--headless", "--path", project, *args], env=env, check=True, capture_output=True, timeout=120
        )

    env["GDTEST_EDITOR_BIN"] = str(root / "no-worker")
    run("--import")
    run("--aot-plan", "Linux", root / "plan.json")
    plan = json.loads((root / "plan.json").read_text())
    selection = []
    if mixed:
        key = SCRIPT + "::helper"
        entry = {k: plan["functions"][key][k] for k in ("signature", "id")}
        data = {"context": plan["context"], "entries": {key: entry}, "build": "1" * 64}
        (root / "selection.json").write_text(json.dumps(data))
        selection = ["--aot-selection", root / "selection.json"]
    run(*selection, "--export-release", "Linux", root / "game.x86_64")
    report = root / "report.json"
    run("--aot-inspect", root / "game.x86_64", report)
    inspected = json.loads(report.read_text())
    require(inspected["encrypted"] is True and inspected["profile"] == plan["context"]["profile"])
    records = inspected["scripts"][SCRIPT]
    rows = {SCRIPT + "::" + row["member"]: row for row in records}
    require(len(rows) == len(records) and rows.keys() == plan["functions"].keys())
    if mixed:
        require(rows[key]["kind"] == "native")
    return plan["functions"], rows


def check(editor: Path, templates: Path) -> None:
    concrete = re.sub(r"(?m)^( *)@abstract func (.*)$", r"\1func \2:\n\1    pass", SOURCE)
    concrete = concrete.replace("@abstract\n", "").replace("@abstract class", "class")
    changed = SOURCE.replace("= 7)", "= 8)").replace("= helper()", "= other()")
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        functions, rows = probe(editor, templates, root / "mixed", SOURCE, mixed=True)
        again, ordinary = probe(editor, templates, root / "bytecode", SOURCE)
        _, controls = probe(editor, templates, root / "concrete", concrete)
        updated, altered = probe(editor, templates, root / "changed", changed)
        declarations = {k for k, v in functions.items() if v.get("unsupported") == "abstract"}
        require(len(declarations) == 8)
        for key in declarations:
            entry = functions[key]
            proof = entry["initialization"]
            require(entry["id"] == again[key]["id"] and proof == again[key]["initialization"])
            require(controls[key]["abstract"] is False and "initialization" not in controls[key])
            for row in (rows[key], ordinary[key]):
                require(row["abstract"] is True and row["kind"] == "bytecode")
                require(row["signature"] == entry["signature"] and row["defaults"] == entry["defaults"])
                require(row["initialization"] == proof["digest"] and all(row[k] == proof[k] for k in COUNTS))
        for member in ("literal", "computed"):
            key = SCRIPT + "::" + member
            require(all(rows[key][k] == altered[key][k] for k in COUNTS))
            require(rows[key]["initialization"] != altered[key]["initialization"])
            require(functions[key]["id"] != updated[key]["id"])
    print("Passed 8 declarations, mixed and ordinary bytecode, 8 concrete and 2 changed-default controls")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--editor", type=Path, required=True)
    parser.add_argument("--templates", type=Path, required=True)
    args = parser.parse_args()
    try:
        check(args.editor.resolve(), args.templates.resolve())
    except Exception:
        raise SystemExit("Encrypted declaration probe failed") from None
