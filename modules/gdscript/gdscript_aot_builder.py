"""Generate a forwarding observer for the typed compiler interface, never for a script."""

import re


def make_capture(target, source, env):
    with open(str(source[0]), encoding="utf-8") as interface:
        methods = re.findall(r"virtual void (\w+)\(([^)]*)\) = 0;", interface.read())
    with open(str(target[0]), "w", encoding="utf-8") as output:
        for name, parameters in methods:
            if name in ("write_start", "write_newline") or not name.startswith(("write_", "start_for", "start_while")):
                continue
            parameters = parameters.split(" = ")[0]
            args = [p.split()[-1].lstrip("*&") for p in parameters.split(", ") if p]
            payload = ", ".join(f"operand({arg})" for arg in args)
            if name in ("write_assign_with_conversion", "write_assign_default_parameter", "write_for"):
                payload = payload.replace("operand(", "destination(", 1)
            output.write(f"void {name}({parameters}) override {{\n")
            output.write(f'if (!forwarding) record("{name}", make_operands({payload}));\n')
            output.write("const bool previous = forwarding; forwarding = true;\n")
            output.write(f"GDScriptByteCodeGenerator::{name}({', '.join(args)});\n")
            output.write("forwarding = previous;\n}\n")
