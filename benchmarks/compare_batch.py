# SPDX-License-Identifier: Apache-2.0
"""Time the three edit-distance provers and verify each proof with the CPU build."""

import argparse
import csv
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import perf_counter


BUILD = Path(__file__).resolve().parents[1] / "build"
GPU = BUILD / "batch-gpu"
CPU = BUILD / "batch"
OUT = GPU / "resident-comparison"
ARGS = ["--packing", "32768", "--instances", "100", "--workers", "8"]
MODES = {
    "cpu": ["--stage1", "cpu"],
    "stage1": ["--stage1", "webgpu"],
    "resident": ["--stage1", "webgpu", "--stage2", "webgpu", "--witness-cache", "device"],
}
METRICS = ["setup_s", "stage1_s", "stage2_s", "stage3_s", "stages_s",
           "incl_setup_s", "process_s", "proof_bytes", "cpu_verify_s"]


def timing(output, label):
    match = re.search(r"^" + re.escape(label) + r".*?([0-9]+\.[0-9]+) s$", output, re.M)
    if not match:
        raise ValueError(f"Missing timing for {label!r} in output:\n{output}")
    return float(match[1])


def measure(mode, trial):
    with TemporaryDirectory(dir=OUT) as tmp:
        proof = Path(tmp) / f"{mode}-100.pb"
        command = ["./instance_batch", "prove", *MODES[mode], *ARGS, "--proof", proof]
        start = perf_counter()
        prover = subprocess.check_output(command, cwd=GPU, text=True)
        elapsed = perf_counter() - start
        verify = ["./instance_batch", "verify", "--workers", "1", "--proof", proof]
        verifier = subprocess.check_output(verify, cwd=CPU, text=True)
        (OUT / f"{mode}-{trial}.log").write_text(prover + verifier)
        size = proof.stat().st_size
        proof.replace(OUT / proof.name)

    return [
        timing(prover, "WebGPU setup") if mode != "cpu" else 0.0,
        *(timing(prover, f"Stage {i}") for i in range(1, 4)),
        timing(prover, "Prover stages"), timing(prover, "Stages plus"),
        round(elapsed, 4), size, timing(verifier, "Batch verified in"),
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=5, help="trials per mode (default 5)")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    if (GPU / "edit_distance.wasm").read_bytes() != (CPU / "edit_distance.wasm").read_bytes():
        parser.error("WASM builds differ")

    OUT.mkdir(exist_ok=True)
    results = {mode: [] for mode in MODES}
    order = list(MODES)
    with (OUT / "timings.csv").open("w", newline="") as out:
        writer = csv.writer(out, lineterminator="\n")
        writer.writerow(["run", "backend", *METRICS])
        for trial in range(1, args.runs + 1):
            for mode in order:
                values = measure(mode, trial)
                results[mode].append(values)
                writer.writerow([trial, mode, *values])
                out.flush()
                elapsed = values[METRICS.index("incl_setup_s")]
                print(f"Trial {trial}, {mode} took {elapsed:.4f} s including setup", flush=True)
            order = order[1:] + order[:1]

    print(f"\nMedians over {args.runs} trials per mode")
    summary = csv.writer(sys.stdout)
    summary.writerow(["backend", *METRICS])
    for mode, rows in results.items():
        summary.writerow([mode, *(round(median(column), 5) for column in zip(*rows))])


if __name__ == "__main__":
    main()
