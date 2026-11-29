#!/usr/bin/env python3
"""Plot decomposition and LLM shares of wall time from saved runs."""

import argparse
import json
import math
from pathlib import Path


def read_durations(run):
    resources = json.loads((run / "resources.json").read_text())
    decomposition = float(resources["decompose"]["wall_seconds"])
    if "llm" not in resources and "llm_wall_seconds" not in resources:
        raise ValueError("no LLM wall time recorded")
    llm = float(resources.get("llm", {"wall_seconds": 0})["wall_seconds"])
    # The original Libevent run logged its first LLM session separately.
    llm += float(resources.get("llm_wall_seconds", 0))
    if not all(math.isfinite(seconds) and seconds >= 0 for seconds in (decomposition, llm)):
        raise ValueError("expected finite, nonnegative wall times")
    if decomposition + llm == 0:
        raise ValueError("decomposition and LLM wall times sum to zero")
    return decomposition, llm


def plot_latency(projects, durations, output):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.ticker import PercentFormatter

    decomposition = [seconds / (seconds + llm_seconds) for seconds, llm_seconds in durations]
    llm = [1 - share for share in decomposition]
    rows = range(len(projects))
    figure, bars = plt.subplots(figsize=(6.5, 2.45), layout="constrained")
    bars.barh(rows, decomposition, height=0.47, color="#b7682c", label="Decomposition")
    bars.barh(rows, llm, left=decomposition, height=0.47, color="#2c6b9a", label="LLM")
    bars.set(yticks=rows, yticklabels=projects, ylim=(2.5, -0.5), xlim=(0, 1),
             xticks=(0, 0.25, 0.5, 0.75, 1), xlabel="Share of wall time")
    bars.xaxis.set_major_formatter(PercentFormatter(xmax=1, decimals=0))
    bars.set_axisbelow(True)
    bars.grid(axis="x", color="0.9")
    bars.tick_params(axis="y", length=0)
    bars.spines[["top", "right", "left"]].set_visible(False)

    plt.legend(loc="lower center", bbox_to_anchor=(0.5, 1), ncols=2, frameon=False)

    output.parent.mkdir(parents=True, exist_ok=True)
    figure.savefig(output, dpi=200)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("libevent", type=Path, help="Libevent run directory")
    parser.add_argument("xen", type=Path, help="Xen run directory")
    parser.add_argument("qemu", type=Path, help="QEMU run directory")
    parser.add_argument("--output", type=Path, default=Path("runs/latency-breakdown.pdf"),
                        help="output path, such as a PDF or PNG")
    args = parser.parse_args()

    durations = []
    for run in (args.libevent, args.xen, args.qemu):
        try:
            durations.append(read_durations(run))
        except (OSError, KeyError, TypeError, ValueError) as error:
            parser.error(f"{run / 'resources.json'}: {error}")
    plot_latency(("Libevent", "Xen", "QEMU"), durations, args.output)
    print(args.output)


if __name__ == "__main__":
    main()
