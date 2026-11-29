#!/usr/bin/env python3
"""Run the synthetic indirect call benchmarks."""
import argparse
from collections import defaultdict
from contextlib import ExitStack
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

from benchmarks import BUILD, ENV, ROOT, dependency_sets, prepare, save
import soclaas

TOOL = BUILD / "tool/callgraph-tool"


def read(path):
    return json.loads(path.read_text())


def choose_sites(inventory, labels, source):
    by_location = defaultdict(list)
    by_key = defaultdict(list)
    for site in inventory:
        if loc := site["location"]:
            by_location[(Path(loc["file"]).resolve(), loc["line"])].append(site)
            by_key[loc["kallgraph_key"]].append(site)
    selected = {}
    for label in labels:
        file, line = (source / label["file"]).resolve(), label["line"]
        matches = by_location[file, line]
        if len(matches) != 1:
            raise ValueError(f"Expected one LLVM indirect call at {file}:{line}; found {len(matches)}")
        site = matches[0]
        key = site["location"]["kallgraph_key"]
        if len(by_key[key]) != 1:
            raise ValueError(f"KallGraph file:line selector is ambiguous: {key}")
        selected[key] = (label, site)
    return selected


def command(args, build, log, timeout=360, *, show_output=False):
    start = time.perf_counter()
    with ExitStack() as resources:
        mirror = None
        if show_output:
            mirror = resources.enter_context(subprocess.Popen(
                ["tee", str(log)], stdin=subprocess.PIPE, stdout=sys.stderr,
            ))
            output = mirror.stdin
        else:
            output = resources.enter_context(log.open("w"))
        try:
            subprocess.run(args, cwd=build.source, env=ENV, stdout=output,
                           stderr=subprocess.STDOUT, timeout=timeout, check=True)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
            raise RuntimeError(f"{Path(args[0]).name} failed; see {log}") from error
    if mirror and mirror.returncode:
        raise RuntimeError(f"Could not save command output to {log}")
    return round(time.perf_counter() - start, 3)


def graph_mode(mode, selected, build, output):
    directory = output / mode
    directory.mkdir()
    args = [BUILD / f"kallgraph-{mode}/bin/KallGraph", f"@{output / 'modules.txt'}",
            f"-SpecifyInput={output / 'sites.txt'}", f"-OutputDir={directory}", "-ThreadNum=4"]
    if mode == "witness":
        args.append(f"-WitnessOutput={output / 'witnesses.json'}")
    seconds = command(args, build, directory / "build.log")
    graph, = directory.glob("*/callgraph0")
    result = {}
    for block in graph.read_text().split("\n\n"):
        if not block.strip():
            continue
        site, count, *names = block.strip().splitlines()
        if site not in selected or int(count) != len(names) or site in result:
            raise ValueError(f"Unexpected KallGraph output at {site}")
        result[site] = set(names)
    return result, seconds


def witness_input(output, selected, graph):
    raw = read(output / "witnesses.json")
    sites = {}
    for site in raw["sites"]:
        loc = site["location"]
        key = (Path(loc["file"]).resolve(), loc["line"], loc["column"], loc["function"])
        if key in sites:
            raise ValueError(f"Duplicate witness site {key}")
        sites[key] = site
    normalized = []
    for key, (_, entry) in selected.items():
        loc = dict(entry["location"], function=entry["function"])
        identity = (Path(loc["file"]).resolve(), loc["line"], loc["column"], loc["function"])
        data = sites.pop(identity, dict(location=loc, targets=[]))
        if {target["name"] for target in data["targets"]} != graph.get(key, set()):
            raise ValueError(f"Witness candidates differ from the call graph at {key}")
        normalized.append(data)
    if sites:
        raise ValueError("Unexpected sites in witness JSON")
    destination = output / "decompose-input.json"
    save(destination, dict(sites=normalized))
    return destination


def score(label, targets):
    expected = set(label["targets"])
    return {
        "targets": sorted(targets), "known_targets": sorted(expected),
        "tp": len(expected & targets), "fn": len(expected - targets),
        "missing_known_targets": sorted(expected - targets),
        "fp": len(targets - expected) if label["complete"] else None,
        "extra_targets": sorted(targets - expected) if label["complete"] else None,
        "exact": targets == expected if label["complete"] else None,
    }


def evaluate_fragment(label, code, output, key):
    payload = soclaas.request(code)
    save(output / "fragment-request.json", payload)
    if key is None:
        return {"status": "not_requested"}
    result = soclaas.complete(key, payload, output / "fragment-response.json")
    if result["status"] == "answered":
        result.update(score(label, set(result["targets"])))
    save(output / "fragment-score.json", result)
    return result


def measure(files, build):
    return {
        "loc": sum(len(file.read_bytes().splitlines()) for file in files),
        "files": sorted(str(file.relative_to(build.root)) for file in files),
    }


def evaluate_fixture(build, labels, output, api_key):
    if any(any(ch.isspace() for ch in str(module)) for module in build.modules):
        raise ValueError("KallGraph requires bitcode paths without whitespace")
    modules = output / "modules.txt"
    modules.write_text("".join(f"{file}\n" for file in build.modules))
    inventory_seconds = command([TOOL, "list-sites", modules], build, output / "inventory.json")
    inventory = read(output / "inventory.json")["sites"]
    chosen = choose_sites(inventory, labels, build.source)
    (output / "sites.txt").write_text("".join(f"{key}\n" for key in chosen))

    standard, standard_seconds = graph_mode("standard", chosen, build, output)
    witness, witness_seconds = graph_mode("witness", chosen, build, output)
    if standard != witness:
        raise ValueError("Witness instrumentation changed the baseline candidate sets")
    data = witness_input(output, chosen, standard)
    fragments = output / "fragments"
    decompose_seconds = command([
        TOOL, "decompose", data, build.root, build.work / "compile_commands.json", fragments
    ], build, output / "decompose.log", timeout=900, show_output=True)

    dependencies = dependency_sets(build)
    whole = set().union(*dependencies.values())
    rows = []
    for (key, (label, entry)), fragment in zip(chosen.items(), read(fragments / "fragments.json"), strict=True):
        call = entry["location"]
        targets = standard.get(key, set())
        if "kallgraph" in label and targets != set(label["kallgraph"]):
            raise ValueError(f"Small benchmark baseline disagrees with its fixture at {key}")
        if (fragment["site"]["line"] != call["line"] or fragment["site"]["column"] != call["column"]
                or fragment["site"]["function"] != entry["function"]):
            raise ValueError(f"Fragment site differs from its inventory location at {key}")
        if not fragment["marked"]:
            raise ValueError(f"Could not find a source range for {key}")
        case = output / f"site-{len(rows):02d}"
        case.mkdir()
        code = (fragments / fragment["file"]).read_text()
        rows.append({
            "file": label["file"], "line": label["line"], "column": call["column"],
            "function": entry["function"], "complete_labels": label["complete"],
            "fragment": fragment,
            "kallgraph": dict(status="answered", **score(label, targets)),
            "llm_fragment": evaluate_fragment(label, code, case, api_key),
        })
        print(f"{key}: {len(targets)} candidates, {fragment['loc']} fragment LoC", flush=True)
    return {
        "modules": len(build.modules), "indirect_sites": len(inventory),
        "sites_without_debug_location": sum(not row["location"] for row in inventory),
        "seconds": dict(inventory=inventory_seconds, kallgraph=standard_seconds,
                        witness=witness_seconds, decomposition=decompose_seconds),
        "whole": measure(whole, build), "sites": rows,
    }


def aggregate(rows, name):
    answered = [row[name] for row in rows if row[name]["status"] == "answered"]
    complete = [answers for answers in answered if answers["exact"] is not None]
    tp = sum(item["tp"] for item in complete)
    fp = sum(item["fp"] for item in complete)
    fn = sum(item["fn"] for item in complete)
    return dict(
        attempted=sum(row[name]["status"] != "not_requested" for row in rows),
        answered=len(answered), complete_answered=len(complete),
        complete_sites=sum(row["complete_labels"] for row in rows),
        exact=sum(item["exact"] for item in complete),
        tp=tp, fp=fp, fn=fn, precision=tp / (tp + fp) if tp + fp else None,
        recall=tp / (tp + fn) if tp + fn else None,
        partial_known_fn=sum(item["fn"] for item in answered if item["exact"] is None),
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--site", metavar="FILE:LINE", help="Run one site instead of all synthetic sites")
    parser.add_argument("--llm", action="store_true", help="Send requests to NUS SoCLaaS (default: prepare only)")
    args = parser.parse_args()
    if not TOOL.is_file():
        parser.error("Run scripts/setup.sh first")
    labels = read(ROOT / "benchmarks/small/sites.json")
    if args.site:
        labels = [label for label in labels if f"{label['file']}:{label['line']}" == args.site]
        if not labels:
            parser.error(f"Unknown labeled site: {args.site}")
    key = soclaas.api_key() if args.llm else None
    results = ROOT / "runs"
    results.mkdir(exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="small-", dir=results))
    print(f"Results: {output}", flush=True)
    cases = {}
    for filename in dict.fromkeys(label["file"] for label in labels):
        folder = output / Path(filename).stem
        folder.mkdir()
        group = [label for label in labels if label["file"] == filename]
        cases[filename] = evaluate_fixture(prepare("small", filename), group, folder, key)
    rows = [row for case in cases.values() for row in case["sites"]]
    save(output / "summary.json", {
        "benchmark": "small", "model": soclaas.MODEL if key else None,
        "fragment_loc_median": statistics.median(row["fragment"]["loc"] for row in rows),
        "metrics": {name: aggregate(rows, name)
                    for name in ("kallgraph", "llm_fragment")},
        "builds": cases,
    })


if __name__ == "__main__":
    main()
