# Path-guided indirect call analysis

The tool extracts source fragments from KallGraph witness paths. Qwen 3.8 27B
predicts indirect call targets from those fragments. The comparison uses the
same LLVM inputs with [original KallGraph](https://github.com/seclab-ucr/KallGraph).

## Setup

Use x86-64 Linux with Ubuntu 24.04 development dependencies.

```sh
sudo apt install build-essential cmake curl git git-lfs python3 time \
  libz3-dev libffi-dev libtinfo-dev zlib1g-dev bison flex m4
git lfs install --local
git lfs pull
git submodule update --init
./scripts/setup.sh
```

Setup provisions LLVM and Clang 14.0.6 and builds the baseline, witness-enabled
KallGraph, and C++ fragment tool. `patches/` contains the build compatibility
and witness-recording patches. `src/` contains the C++ implementation.

## Evaluation

```sh
python3 experiments/experiment.py
python3 experiments/whole_program.py libevent
python3 experiments/whole_program.py xen
python3 experiments/whole_program.py qemu
```

Libevent and Xen build from the bundled sources. QEMU uses the archived
8.1.4 `x86_64-softmmu` capture.

Set `SOCLAAS_API_KEY` in the environment to run Qwen through NUS SoCLaaS. Add
`--llm` to run the small experiment with the model, or query a prepared
whole-program run as follows.

```sh
python3 experiments/whole_program.py qemu --resume runs/whole-qemu-EXAMPLE --llm
```

Use `experiments/sample_disagreements.py --output runs/review` with the three
completed run directories to generate review packets using the fixed prompt.

## Recorded results

`results/` contains the synthetic benchmark scores, input sizes, whole-program
target counts and timings, token counts, and the outcomes of the 25 sampled
call-site–target pairs. [The disagreement review](results/disagreement-review.json)
records each GPT verdict with its source evidence and links to the archived
fragment and Qwen response for that call site. Archived fragments retain the
call marker used in the reported experiments.

Under `results/`, Table 2 draws on `small.json`, Table 3 on `input-loc.json`,
Table 4 on the three project directories’ `summary.json` files and
`token-usage.json`, and Table 5 on `disagreement-review.json`.

To regenerate `input-loc.json` and `token-usage.json` from completed runs:

```sh
python3 experiments/summarize_results.py --output runs/aggregates \
  runs/whole-libevent-EXAMPLE runs/whole-xen-EXAMPLE runs/whole-qemu-EXAMPLE
```

To redraw the latency figure with Matplotlib installed:

```sh
python3 experiments/plot_latency_breakdown.py \
  results/libevent results/xen results/qemu --output runs/latency-breakdown.pdf
```

## Nondeterminism in KallGraph's analysis of QEMU

KallGraph exhibited nondeterministic behavior on QEMU, reporting 21, 4, 21, and 4 targets at softmmu/runstate.c:337 across four single-threaded runs on the same bitcode. One possible explanation is how SVF resolves duplicate function definitions across LLVM modules. The bundled bitcode contains both the callback-registering implementation of qemu_add_vm_change_state_handler in softmmu/runstate.c and a stub in stubs/change-state-handler.c. The paper reports the saved results in results/qemu/summary.json.

## AI Use Statement

I used Codex (GPT-6.1 Sol and GPT-6.2 Sol) to assist with implementation, running experiments, and revising the report. I also used Codex to draft parts of the report, and used GPT-6.2 Sol to assist in assessing the feasibility of sampled call targets. I designed the methodology, and wrote the initial draft of the report. I verified the implementation, the experiments and their results, and the revised text of the report.
