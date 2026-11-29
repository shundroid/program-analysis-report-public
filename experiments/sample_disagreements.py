#!/usr/bin/env python3
"""Sample disagreements from saved whole-program runs for independent review."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import random

from benchmarks import BUILD, ROOT, save
from whole_program import graph_rows, read


PER_DIRECTION = 5
DEFAULT_SEED = 20261128


def display(path):
    return str(path.relative_to(ROOT) if path.is_relative_to(ROOT) else path)


def source_paths(benchmark, run):
    if benchmark == "qemu":
        root = BUILD / "benchmarks/qemu"
        return root, root / "qemu", run / "compile_commands.json"
    work = BUILD / "benchmarks" / benchmark
    build = read(work / "build.json")
    return Path(build["root"]), Path(build["source"]), work / "compile_commands.json"


def candidate_pools(run, sites):
    baseline_by_key = defaultdict(list)
    for key, names in graph_rows(run / "standard"):
        baseline_by_key[key].append(set(names))
    site_counts = Counter(site["location"]["kallgraph_key"] for site in sites if site["location"])
    if baseline_by_key.keys() - site_counts.keys():
        raise ValueError(f"Standard KallGraph contains call sites missing from {run / 'sites.json'}")

    pools = {"llm_only": [], "kallgraph_only": []}
    excluded = Counter()
    for index, site in enumerate(sites):
        score_path = run / "llm" / f"{index}.json"
        if not score_path.is_file() or (result := read(score_path))["status"] != "answered":
            excluded["without_usable_llm_result"] += 1
            continue
        key = site["location"]["kallgraph_key"]
        records = baseline_by_key.get(key, [])
        # The baseline uses file:line keys. Shared keys can be used when
        # every site has the same set, or when the common set is empty.
        if records and (len(records) != site_counts[key] or any(s != records[0] for s in records)):
            excluded["ambiguous_baseline_site"] += 1
            continue
        kallgraph = records[0] if records else set()
        llm = set(result["targets"])
        pools["llm_only"].extend((index, name) for name in sorted(llm - kallgraph))
        pools["kallgraph_only"].extend((index, name) for name in sorted(kallgraph - llm))
    return pools, dict(excluded)


def sample_run(run, seed):
    benchmark = read(run / "baseline.json")["benchmark"]
    sites = read(run / "sites.json")
    fragments = read(run / "fragments/fragments.json")
    root, source, compile_commands = source_paths(benchmark, run)
    pools, excluded = candidate_pools(run, sites)

    selected = []
    for direction, pool in pools.items():
        rng = random.Random(f"{seed}:{benchmark}:{direction}")
        selected.extend((direction, *pair) for pair in rng.sample(pool, min(PER_DIRECTION, len(pool))))
    random.Random(f"{seed}:{benchmark}:review-order").shuffle(selected)

    review = {
        "project": benchmark,
        "source_root": display(source),
        "compilation_database": display(compile_commands),
        "cases": [],
    }
    manifest = {
        "run": display(run),
        "pool_sizes": {direction: len(pool) for direction, pool in pools.items()},
        "excluded_sites": excluded,
        "cases": [],
    }
    for order, (direction, index, target) in enumerate(selected, 1):
        site = sites[index]
        fragment = fragments[site["fragment_index"]]
        point = fragment["site"]
        file = root / point["file"]
        if not file.is_file() or not fragment["marked"]:
            raise ValueError(f"Missing marked source for site {index} in {run}")
        case_id = f"{benchmark}-{order:02}"
        review["cases"].append({
            "case_id": case_id,
            "file": display(file),
            "line": point["line"],
            "column": point["column"],
            "function": site["function"],
            "ir_module": display(Path(site["module"])),
            "indirect_call_ordinal": site["ordinal"],
            "candidate": target,
        })
        manifest["cases"].append({
            "case_id": case_id,
            "direction": direction,
            "site_index": index,
            "candidate": target,
        })
    return benchmark, review, manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", nargs="+", type=Path, help="Saved whole-program run directories")
    parser.add_argument("--output", required=True, type=Path, help="Directory for the review packets")
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED)
    args = parser.parse_args()
    prompt = Path(__file__).with_name("call-target-review-prompt.md").read_text().rstrip()
    manifests = {}
    packets = {}
    for run in args.runs:
        benchmark, review, manifest = sample_run(run.resolve(), args.seed)
        if benchmark in manifests:
            parser.error(f"Multiple runs supplied for {benchmark}")
        manifests[benchmark] = manifest
        packets[benchmark] = f"{prompt}\n\n## Cases\n\n```json\n{json.dumps(review, indent=2)}\n```\n"

    args.output.mkdir(parents=True)
    for benchmark, packet in packets.items():
        (args.output / f"{benchmark}.md").write_text(packet)
    save(args.output / "sampling-manifest.json",
         dict(seed=args.seed, per_direction=PER_DIRECTION, projects=manifests))


if __name__ == "__main__":
    main()
