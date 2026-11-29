#!/usr/bin/env python3
"""Run a native Clang build and save -O0 -g bitcode for its C compilation steps."""

import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path


def main():
    clang = os.environ["KALLGRAPH_CLANG"]
    args = sys.argv[1:]
    result = subprocess.run([clang, *args])
    if result.returncode or "-c" not in args or "-o" not in args:
        return result.returncode

    sources = [argument for argument in args if not argument.startswith("-")
               and argument.endswith(".c") and Path(argument).is_file()]
    if len(sources) != 1:
        return 0

    destination = Path(os.environ["KALLGRAPH_CAPTURE_DIR"])
    destination.mkdir(parents=True, exist_ok=True)
    output_index = args.index("-o") + 1
    obj = Path(args[output_index]).resolve()
    digest = hashlib.sha256(os.fsencode(obj)).hexdigest()[:12]
    prefix = destination / f"{obj.stem.replace('.', '_')}-{digest}"
    bitcode = prefix.with_suffix(".bc")
    temporary = prefix.with_suffix(".bc.part")

    ir_args = []
    arguments = iter(args)
    for arg in arguments:
        if arg in {"-MF", "-MT", "-MQ", "-MJ", "-o"}:
            next(arguments)
        elif arg in {"-M", "-MM", "-MD", "-MMD", "-MP", "-MG"}:
            continue
        elif not arg.startswith(("-Wp,-M", "-flto")):
            ir_args.append(arg)
    command = [clang, *ir_args, "-O0", "-g", "-Wno-error", "-emit-llvm", "-o", str(temporary)]
    with prefix.with_suffix(".log").open("w") as log:
        replay = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT)
    prefix.with_suffix(".json").write_text(json.dumps({
        "cwd": str(Path.cwd()),
        "source": str(Path(sources[0]).resolve()),
        "bitcode": str(bitcode),
        "status": replay.returncode,
        "command": command,
    }, indent=2) + "\n")
    if replay.returncode == 0:
        temporary.replace(bitcode)
    else:
        temporary.unlink(missing_ok=True)
        bitcode.unlink(missing_ok=True)
        print(f"Bitcode capture failed for {sources[0]}; see {prefix.with_suffix('.log')}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
