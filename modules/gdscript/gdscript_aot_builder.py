"""Generate a forwarding observer for the typed compiler interface, never for a script."""

import json
import re
from pathlib import Path


def make_capture(target, source, env):
    with open(str(source[0]), encoding="utf-8") as interface:
        text = interface.read()
        methods = re.findall(r"virtual void (\w+)\(([^\n]*)\) = 0;", text)
        schema = json.loads((Path(str(source[0])).parent / "aot/schema.json").read_text())
        declared = set(re.findall(r"virtual void ((?:write_|start_for|start_while)\w*)\(", text)) - {
            "write_start",
            "write_newline",
        }
        if declared != set(schema["operations"]) or not declared.issubset(dict(methods)):
            raise ValueError("AOT capture and compiler schema disagree")
    with open(str(target[0]), "w", encoding="utf-8") as output:
        for name, parameters in methods:
            if name in ("write_start", "write_newline") or not name.startswith(("write_", "start_for", "start_while")):
                continue
            parameters = parameters.split(" = ")[0]
            args = [p.split()[-1].lstrip("*&") for p in parameters.split(", ") if p]
            payload = ", ".join(f"operand({arg})" for arg in args)
            if name in ("write_assign", "write_assign_with_conversion", "write_assign_default_parameter", "write_for"):
                payload = payload.replace("operand(", "destination(", 1)
            output.write(f"void {name}({parameters}) override {{\n")
            output.write(f'if (!forwarding) record("{name}", make_operands({payload}));\n')
            output.write("const bool previous = forwarding; forwarding = true;\n")
            output.write(f"GDScriptByteCodeGenerator::{name}({', '.join(args)});\n")
            output.write("forwarding = previous;\n}\n")
