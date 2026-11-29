#!/usr/bin/env python3
"""Measure indirect call target distributions on every IR call in a build."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import json
import math
import os
from pathlib import Path
import re
import resource
import statistics
import subprocess
import tarfile
import tempfile
import threading
import time
from zipfile import ZipFile

from benchmarks import BUILD, ENV, LLVM, ROOT, Build, prepare, save
import soclaas


def read(path):
    return json.loads(path.read_text())


def checkpoint(path, data):
    temporary = path.with_suffix(f".{os.getpid()}.part")
    save(temporary, data)
    temporary.replace(path)


def timed(command, cwd, log):
    resource_file = log.with_suffix(".time")
    reading = log.with_suffix(f".{os.getpid()}.time.part")
    with log.open("w") as out:
        subprocess.run(["/usr/bin/time", "-f", "%U %S %e %M", "-o", reading, *command],
                       cwd=cwd, env=ENV, stdout=out, stderr=subprocess.STDOUT,
                       timeout=3600, check=True)
    reading.replace(resource_file)
    return read_timing(resource_file)


def read_timing(path):
    user, system, wall, rss = map(float, path.read_text().split())
    return dict(cpu_hours=(user + system) / 3600, wall_seconds=wall, peak_rss_kib=int(rss))


def qemu_capture():
    captured = BUILD / "benchmarks/qemu"
    if not captured.is_dir():
        captured.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=captured.parent) as temporary:
            unpacked = Path(temporary) / "capture"
            with ZipFile(ROOT / "benchmarks/qemu.zip") as bundle:
                bundle.extractall(unpacked)
            archive = unpacked / "qemu-8.1.4.tar.xz"
            with tarfile.open(archive) as source_archive:
                # The release includes an absolute macOS X11 symlink in EDK2.
                # Firmware is outside the captured Linux translation units.
                members = (member for member in source_archive
                           if not member.name.startswith("qemu-8.1.4/roms/"))
                source_archive.extractall(unpacked, members, filter="data")
            (unpacked / "qemu-8.1.4").rename(unpacked / "qemu")
            archive.unlink()
            unpacked.rename(captured)

    metadata = read(captured / "capture.json")
    source = captured / "qemu"
    headers = captured / "qemu-headers"
    headers.mkdir(exist_ok=True)
    # The archived build used the x86 kernel headers for <asm/...> includes.
    asm = headers / "asm"
    if not asm.is_symlink():
        asm.symlink_to("../qemu/linux-headers/asm-x86", target_is_directory=True)
    modules = [captured / path for path in metadata["modules"]]
    commands = [dict(file=str(captured / entry["file"]),
                     directory=str(captured / "qemu-build"),
                     arguments=[str(LLVM / "clang"), "-isystem", str(headers),
                                *(arg.replace("{capture}", str(captured)) for arg in entry["arguments"])])
                for entry in metadata["commands"]]
    # Preserve the original IR and translate its embedded debug paths at read time.
    return Build(captured, source, captured, commands, modules), (metadata["debug_root"], str(captured))


def site_id(site):
    return site["module"], site["function"], site["ordinal"]


def qemu_macro_positions(source):
    # IR ordinals and FileOperations field indices identify these calls. The
    # spelling lines distinguish tokens sharing a single macro expansion.
    positions = {}
    for group in read(ROOT / "benchmarks/qemu/source-sites.json"):
        file = source / group["file"]
        lines = file.read_text().splitlines()
        for ordinal, line, member in group["calls"]:
            key = (str(file), group["function"], group["expansion_line"], group["column"], ordinal)
            column = lines[line - 1].index(f"->{member}(") + 3
            positions[key] = dict(file=str(file), function=group["function"], line=line, column=column)
    return positions


def macro_position_key(point, ordinal):
    return point["file"], point["function"], point["line"], point["column"], ordinal


def graph_rows(directory):
    graphs = [p for p in directory.glob("*/callgraph*") if p.name[9:].isdigit()]
    graph = max(graphs, key=lambda p: int(p.name[9:]))
    for block in graph.read_text().split("\n\n"):
        if block.strip():
            key, count, *names = block.strip().splitlines()
            if int(count) != len(names):
                raise ValueError(f"Incomplete KallGraph record for {key}")
            yield key, tuple(sorted(names))


def distribution(sizes):
    sizes = sorted(sizes)
    if not sizes:
        return None
    covered = sum(size > 0 for size in sizes)
    return dict(icalls=len(sizes), with_target=covered, with_target_pct=100 * covered / len(sizes),
                target_edges=sum(sizes), q1=sizes[math.ceil(len(sizes) / 4) - 1],
                q2=sizes[math.ceil(len(sizes) / 2) - 1],
                q3=sizes[math.ceil(3 * len(sizes) / 4) - 1], q4=sizes[-1], average=statistics.mean(sizes))


def graph_distribution(records, total, *, by_name=False):
    sizes = [len(set(names) if by_name else names) for (_, names), count in records.items()
             for _ in range(count)]
    if len(sizes) > total:
        raise ValueError("KallGraph reports more calls than the LLVM inventory")
    return distribution(sizes + [0] * (total - len(sizes)))


def witness_sites(path):
    # The streaming writer starts each top-level site with its module field.
    # Find those boundaries before decoding to avoid re-parsing a large site
    # for each new chunk. Nested records use neither this field nor delimiter.
    chunk_size = 1024 * 1024
    separator = ',{"module":'
    with path.open() as source:
        buffer = source.read(chunk_size)
        header = re.match(r'\s*\{\s*"sites"\s*:\s*\[', buffer)
        if header is None:
            raise ValueError("Expected a witness sites array")
        buffer = buffer[header.end():]
        if not buffer.startswith('{"module":'):
            # Older runs serialized a small, pretty-printed JSON document.
            source.seek(0)
            yield from json.load(source)["sites"]
            return
        start = 0
        while True:
            if (end := buffer.find(separator, start)) != -1:
                yield json.loads(buffer[:end])
                buffer = buffer[end + 1:]
                start = 0
                continue
            chunk = source.read(chunk_size)
            if not chunk:
                final = buffer.rstrip()
                if not final.endswith("]}"):
                    raise ValueError("Incomplete witness sites array")
                yield json.loads(final[:-2])
                return
            start = max(0, len(buffer) - len(separator) + 1)
            buffer += chunk


def compact_targets(targets, relocation):
    # Decomposition takes the union of debug positions. Keep the original
    # trace on disk and avoid handing the AST tool repeated path positions.
    def point(location):
        if location and relocation:
            return dict(location, file=location["file"].replace(*relocation))
        return location

    compact = []
    for target in targets:
        positions = {}
        for path in target["paths"]:
            for step in path:
                for field in ("from_location", "to_location", "location", "call_site"):
                    if loc := point(step.get(field)):
                        positions[loc["file"], loc["line"], loc["column"], loc["function"]] = loc
        paths = [[{"location": loc} for loc in positions.values()]] if target["paths"] else []
        compact.append(dict(name=target["name"], definition=point(target["definition"]),
                            truncated=target["truncated"], paths=paths))
    return compact


def prepare_run(benchmark, run):
    if benchmark == "qemu":
        build, relocation = qemu_capture()
        compdb = run / "compile_commands.json"
        save(compdb, build.commands)
    else:
        build, relocation = prepare(benchmark), None
        compdb = build.work / "compile_commands.json"
    modules = run / "modules.txt"
    modules.write_text("".join(f"{path}\n" for path in build.modules))
    tool = BUILD / "tool/callgraph-tool"
    with (run / "inventory.json").open("w") as output:
        subprocess.run([tool, "list-sites", modules], cwd=build.source, env=ENV, stdout=output, check=True)
    inventory = read(run / "inventory.json")["sites"]
    by_id = {site_id(site): site for site in inventory}
    if len(by_id) != len(inventory):
        raise ValueError("Repeated IR site identity")
    print(f"{benchmark}: {len(inventory)} indirect calls in {len(build.modules)} IR modules", flush=True)

    resources = {}
    for mode in ("standard", "witness"):
        args = [BUILD / f"kallgraph-{mode}/bin/KallGraph", f"@{modules}",
                f"-OutputDir={run / mode}", "-ThreadNum=4"]
        if mode == "witness":
            args.append(f"-WitnessOutput={run / 'witnesses.json'}")
        timing = run / f"{mode}.time"
        complete = any("[analysis done]" in log.read_text() for log in (run / mode).glob("*/log"))
        if complete and timing.is_file() and (mode == "standard" or (run / "witnesses.json").is_file()):
            resources[mode] = read_timing(timing)
        else:
            resources[mode] = timed(args, build.source, run / f"{mode}.log")
        if mode == "standard":
            baseline = Counter(graph_rows(run / mode))
            save(run / "baseline.json", dict(benchmark=benchmark, modules=len(build.modules),
                                             kallgraph=graph_distribution(baseline, len(inventory)),
                                             kallgraph_names=graph_distribution(baseline, len(inventory), by_name=True),
                                             resources=resources[mode]))
        else:
            recorded = Counter(graph_rows(run / mode))
            save(run / "graph_comparison.json", dict(standard_only=sum((baseline - recorded).values()),
                                                     witness_only=sum((recorded - baseline).values())))

    witnesses = {}
    for index, site in enumerate(witness_sites(run / "witnesses.json"), 1):
        witnesses[site_id(site)] = compact_targets(site["targets"], relocation)
        if index % 500 == 0:
            print(f"{index} witness sites compacted", flush=True)
    if missing := witnesses.keys() - by_id.keys():
        raise ValueError(f"KallGraph sites absent from the LLVM inventory: {list(missing)[:3]}")
    # Calls in different IR modules can share a source location. Calls sharing
    # even the module and source coordinates cannot be marked individually.
    def source_id(site):
        loc = site["location"]
        return site["module"], site["function"], loc["file"], loc["line"], loc["column"]

    source_counts = Counter(source_id(site) for site in inventory if site["location"])
    macro_positions = qemu_macro_positions(build.source) if benchmark == "qemu" else {}
    selected, rows = [], []
    for site in inventory:
        loc = site["location"]
        targets = witnesses.get(site_id(site), [])
        row = dict(site, kallgraph=sorted({target["name"] for target in targets}))
        rows.append(row)
        if not loc or not loc["line"]:
            row["source_status"] = "no_debug_location"
            continue
        point = dict(loc, function=site["function"])
        if relocation:
            point["file"] = point["file"].replace(*relocation)
        if source_counts[source_id(site)] != 1:
            point = macro_positions.get(macro_position_key(point, site["ordinal"]))
            if point is None:
                row["source_status"] = "ambiguous_source_location"
                continue
            row["analysis_location"] = point
        if Path(point["file"]).is_file():
            row["fragment_index"] = len(selected)
            selected.append(dict(location=point, targets=targets))
        else:
            row["source_status"] = "source_file_unavailable"
    with (run / "decompose-input.json").open("w") as output:
        json.dump(dict(sites=selected), output, separators=(",", ":"))
    del selected, witnesses
    save(run / "sites.json", rows)
    resources["decompose"] = timed([tool, "decompose", run / "decompose-input.json", build.root,
                                      compdb, run / "fragments"], build.source, run / "decompose.log")
    record_fragments(run, rows, resources)


def record_fragments(run, rows, resources):
    fragments = read(run / "fragments/fragments.json")
    for row in rows:
        if "fragment_index" in row:
            fragment = fragments[row["fragment_index"]]
            if fragment["marked"]:
                row["fragment"] = fragment["file"]
            else:
                row["source_status"] = "source_call_not_marked"
    checkpoint(run / "sites.json", rows)
    checkpoint(run / "resources.json", resources)


def summarize(run):
    rows = read(run / "sites.json")
    resources = read(run / "resources.json")
    statuses = Counter()
    sizes, paired_sizes = [], []
    for index, row in enumerate(rows):
        score = run / "llm" / f"{index}.json"
        if score.is_file():
            result = read(score)
            statuses[result["status"]] += 1
            if result["status"] == "answered":
                sizes.append(len(result["targets"]))
                paired_sizes.append(len(row["kallgraph"]))
        else:
            statuses[row.get("source_status", "pending")] += 1
    result = dict(baseline=read(run / "baseline.json"),
                  witness_names=distribution(len(row["kallgraph"]) for row in rows),
                  witness_names_on_answered_sites=distribution(paired_sizes),
                  graph_comparison=read(run / "graph_comparison.json"),
                  llm_answered=distribution(sizes), llm_statuses=dict(statuses),
                  llm_with_target_over_all_pct=100 * sum(size > 0 for size in sizes) / len(rows),
                  resources=resources)
    # Once every site has an outcome, compare delivered targets on the full
    # denominator. Failed responses contribute no usable targets.
    if not statuses["pending"]:
        result["llm_delivered"] = distribution(sizes + [0] * (len(rows) - len(sizes)))
    checkpoint(run / "summary.json", result)
    return result


def run_llm(run):
    key = soclaas.api_key()
    output = run / "llm"
    output.mkdir(exist_ok=True)
    gate = threading.Lock()
    next_request = 0.0
    stop = threading.Event()
    consecutive_transport_errors = 0

    def evaluate(item):
        nonlocal next_request, consecutive_transport_errors
        index, row = item
        score = output / f"{index}.json"
        if stop.is_set() or "fragment" not in row:
            return
        previous_attempt = read(score) if score.is_file() else None
        if previous_attempt and previous_attempt["status"] != "api_error":
            return
        with gate:
            if stop.is_set():
                return
            time.sleep(max(0, next_request - time.monotonic()))
            next_request = time.monotonic() + 0.8
        code = (run / "fragments" / row["fragment"]).read_text()
        # Large prompts may take longer to receive a response. This changes
        # only the client's read deadline when retrying a failed transport.
        timeout = 150 if previous_attempt else 85
        result = soclaas.complete(key, soclaas.request(code), output / f"{index}-response.json",
                                  timeout=timeout)
        checkpoint(score, result)
        with gate:
            if result["status"] == "api_error" and result.get("http_status") is None:
                consecutive_transport_errors += 1
            else:
                consecutive_transport_errors = 0
            if consecutive_transport_errors >= 3 or result.get("http_status") in {401, 403, 429}:
                stop.set()

    def usage():
        samples = [resource.getrusage(who) for who in (resource.RUSAGE_SELF, resource.RUSAGE_CHILDREN)]
        return sum(s.ru_utime + s.ru_stime for s in samples), max(s.ru_maxrss for s in samples)

    start = time.perf_counter()
    cpu_start, _ = usage()
    resources = read(run / "resources.json")
    previous = resources.get("llm", {})

    def save_resources():
        cpu_end, rss = usage()
        resources["llm"] = dict(cpu_hours=previous.get("cpu_hours", 0) + (cpu_end - cpu_start) / 3600,
                                wall_seconds=previous.get("wall_seconds", 0) + time.perf_counter() - start,
                                peak_rss_kib=max(previous.get("peak_rss_kib", 0), rss))
        checkpoint(run / "resources.json", resources)

    rows = read(run / "sites.json")
    ready = [(i, row) for i, row in enumerate(rows) if "fragment" in row]
    ready.sort(key=lambda item: (run / "fragments" / item[1]["fragment"]).stat().st_size)
    try:
        with ThreadPoolExecutor(max_workers=8) as workers:
            try:
                for index, _ in enumerate(workers.map(evaluate, ready), 1):
                    if stop.is_set():
                        print("Paused after a transport or access failure; results are saved.", flush=True)
                        break
                    if index % 50 == 0:
                        print(f"{index} site records processed", flush=True)
                        save_resources()
                        summarize(run)
            except KeyboardInterrupt:
                stop.set()
                raise
    finally:
        save_resources()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark", choices=("libevent", "xen", "qemu"))
    parser.add_argument("--resume", type=Path, help="Reuse a prepared run and its saved LLM results")
    parser.add_argument("--llm", action="store_true", help="Send fragments directly to SoCLaaS")
    args = parser.parse_args()
    results = ROOT / "runs"
    results.mkdir(exist_ok=True)
    run = args.resume or Path(tempfile.mkdtemp(prefix=f"whole-{args.benchmark}-", dir=results))
    run = run.resolve()
    print(f"Results: {run}", flush=True)
    if (run / "baseline.json").is_file() and read(run / "baseline.json")["benchmark"] != args.benchmark:
        parser.error("The run directory belongs to a different benchmark")
    if not (run / "resources.json").is_file():
        prepare_run(args.benchmark, run)
    if args.llm:
        run_llm(run)
    print(json.dumps(summarize(run), indent=2), flush=True)


if __name__ == "__main__":
    main()
