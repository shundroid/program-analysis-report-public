#!/usr/bin/env python3
"""Regenerate input-loc.json and token-usage.json from whole-program runs."""

import argparse
from pathlib import Path
from statistics import median

from benchmarks import dependency_sets, prepare, save
from whole_program import distribution, qemu_capture, read


def input_loc(benchmark, run):
    build = qemu_capture()[0] if benchmark == "qemu" else prepare(benchmark)
    dependencies = dependency_sets(build)
    files = set().union(*dependencies.values())
    lines = {file: len(file.read_bytes().splitlines()) for file in files}
    include_sizes = {source: sum(lines[file] for file in inputs)
                     for source, inputs in dependencies.items()}

    modules = {}
    if benchmark != "libevent":
        # QEMU's standalone configure probe has no translation unit to replay.
        compiled = (module for module in build.modules if not module.name.startswith("qemu-conf-"))
        modules = {module.name: Path(command["file"]).resolve()
                   for module, command in zip(compiled, build.commands, strict=True)}

    fragments = read(run / "fragments/fragments.json")
    include_loc, fragment_loc = [], []
    for site in read(run / "sites.json"):
        if "fragment" not in site:
            raise ValueError(f"Missing marked fragment for {site['function']} at {site['location']}")
        if benchmark == "libevent":
            # Libevent links its C files into one bitcode module. Its evaluated
            # sites have a source location in the owning C translation unit.
            file = site["location"]["kallgraph_key"].rsplit(":", 1)[0]
            source = (build.root / file).resolve()
        else:
            # A call may be written in a header or .inc file. Use the C file
            # compiled into the call's IR module to select its include set.
            source = modules[Path(site["module"]).name]
        include_loc.append(include_sizes[source])
        fragment_loc.append(fragments[site["fragment_index"]]["loc"])

    loc = dict(whole_build=sum(lines.values()), files=len(files),
               compilation_commands=len(build.commands), sites=len(include_loc))
    pairs = list(zip(fragment_loc, include_loc, strict=True))
    for name, sizes in (("include", include_loc), ("fragment", fragment_loc)):
        loc[f"{name}_median"] = median(sizes)
        loc[f"{name}_min"] = min(sizes)
        loc[f"{name}_max"] = max(sizes)
    loc["median_fraction"] = median(fragment / include for fragment, include in pairs)
    loc["smaller"] = sum(fragment < include for fragment, include in pairs)
    for name, sizes in (("include", include_loc), ("fragment", fragment_loc)):
        stats = distribution(sizes)
        loc[f"{name}_distribution"] = {key: stats[key] for key in ("q1", "q2", "q3", "q4", "average")}
    return loc


def token_usage(run):
    totals = dict.fromkeys(("prompt_tokens", "completion_tokens", "total_tokens"), 0)
    responses = 0
    # Include any response carrying usage, even if its answer failed validation.
    for score in (run / "llm").glob("*.json"):
        if score.stem.isdecimal() and (usage := read(score).get("usage")):
            for key in totals:
                totals[key] += usage[key]
            responses += 1
    return dict(totals, responses_with_usage=responses)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="+", help="Saved whole-program run directories")
    parser.add_argument("--output", type=Path, required=True, help="Directory for the two JSON files")
    args = parser.parse_args()

    loc, tokens = {}, {}
    for run in args.runs:
        try:
            benchmark = read(run / "baseline.json")["benchmark"]
            if benchmark not in {"libevent", "xen", "qemu"} or benchmark in loc:
                raise ValueError(f"Unexpected or repeated benchmark: {benchmark}")
            loc[benchmark] = input_loc(benchmark, run)
            tokens[benchmark] = token_usage(run)
        except (OSError, ValueError, KeyError) as error:
            parser.error(f"{run}: {error}")

    args.output.mkdir(parents=True, exist_ok=True)
    save(args.output / "input-loc.json", loc)
    save(args.output / "token-usage.json", tokens)


if __name__ == "__main__":
    main()
