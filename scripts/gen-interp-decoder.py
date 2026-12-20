#!/usr/bin/env python3
"""Split a decodetree decoder and optionally add typed instruction replay."""

import argparse
from pathlib import Path
import re
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("decoder", type=Path)
    parser.add_argument("--part", choices=("declarations", "body"), required=True)
    parser.add_argument("--no-cache", action="store_true")
    parser.add_argument("--pc-handlers", default="", help="handlers that select the successor PC")
    args = parser.parse_args()
    pc_handlers = set(filter(None, args.pc_handlers.split(",")))
    lines = args.decoder.read_text().splitlines(keepends=True)
    # Decodetree emits argument types and handler prototypes before its
    # field extractors. Handlers in separate C files share that prelude.
    first_extractor = next(
        (i for i, line in enumerate(lines) if re.match(r"^static void \w+_extract_", line)),
        None,
    )
    if first_extractor is None:
        parser.error(f"{args.decoder} has no field extractor")
    declarations, body = lines[:first_extractor], lines[first_extractor:]
    prototype = re.compile(r"^static bool trans_(\w+)\(DisasContext \*ctx, (arg_\w+) \*a\);$")
    handlers = {m[1] for line in declarations if (m := prototype.match(line))}
    missing = pc_handlers - handlers
    if missing:
        parser.error(f"unknown PC handlers: {', '.join(sorted(missing))}")
    if args.part == "declarations":
        for line in declarations:
            if match := prototype.match(line):
                if match[1] in pc_handlers:
                    line = line.replace("DisasContext *ctx", "InterpInsnContext *step")
                line = line.replace("static ", '__attribute__((visibility("hidden"))) ', 1)
            sys.stdout.write(line)
        return
    if args.no_cache:
        sys.stdout.writelines(body)
        return

    decoder = re.compile(r"^static bool (\w+)\(DisasContext \*ctx, uint\d+_t insn\)$")
    name = next((match[1] for line in body if (match := decoder.match(line))), None)
    if name is None:
        parser.error(f"{args.decoder} has no decode entry point")

    for line in declarations:
        if match := prototype.match(line):
            handler, operands = match.groups()
            replay = "DECODE_REPLAY" if handler in pc_handlers else "DECODE_ENV_REPLAY"
            print(f"{replay}({name}_replay_{handler}, {operands}, trans_{handler})")

    handler_call = re.compile(r"^(\s*)if \(trans_(\w+)\(ctx, (.*)\)\) return true;$")
    body_lines = iter(body)
    for line in body_lines:
        if decoder.match(line):
            line = line.replace("DisasContext *ctx", "InterpInsnContext *step")
            sys.stdout.write(line.replace(" insn)", " insn, DecodedInsn *slot)"))
            sys.stdout.write(next(body_lines))  # opening brace
            line = "    DisasContext *ctx = step->env;\n"
        elif match := handler_call.match(line):
            indent, handler, operands = match.groups()
            print(f"{indent}if (decoded_insn_execute(slot, step, insn, {name}_replay_{handler},")
            size = f"sizeof(*({operands}))"
            line = f"{indent}        {size} ? {operands} : NULL, {size})) return true;\n"
        sys.stdout.write(line)


if __name__ == "__main__":
    main()
