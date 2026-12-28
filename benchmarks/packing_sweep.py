# SPDX-License-Identifier: Apache-2.0
"""Measure prover memory and serialized proof sizes on macOS with WebGPU."""

import argparse
import csv
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import perf_counter

from compare_batch import CPU, GPU, timing


MEMORY_LIMIT = 2_000_000_000
FIELDS = ["run", "instances", "packing", "witness_rows", "cache_bytes", "max_rss_bytes",
          "peak_footprint_bytes", "proof_bytes", "setup_s", "stage1_s", "stage2_s", "stage3_s",
          "stages_s", "incl_setup_s", "process_s", "cpu_verify_s"]


def counter(output, label):
    # macOS /usr/bin/time -l reports both counters in bytes.
    match = re.search(r"^[ \t]*(\d+)[ \t]+" + re.escape(label) + r"$", output, re.M)
    if not match:
        raise ValueError(f"Missing {label!r} from /usr/bin/time -l. Check kernel counter access.")
    return int(match[1])


def measure(instances, packing, trial, directory, regenerate):
    cache = "regenerate" if regenerate else "device"
    prefix = "regenerate" if regenerate else "resident"
    stem = f"{prefix}-{instances}-k{packing}"
    log = directory / f"{stem}-run{trial}.log"
    options = {"stdout": subprocess.PIPE, "stderr": subprocess.STDOUT, "text": True}
    with TemporaryDirectory(dir=directory) as tmp:
        proof = Path(tmp) / f"{stem}.pb"
        args = ["--instances", str(instances), "--packing", str(packing), "--proof", proof]
        command = ["/usr/bin/time", "-l", "./instance_batch", "prove", "--workers", "8",
                   "--stage1", "webgpu", "--stage2", "webgpu", "--witness-cache", cache, *args]
        start = perf_counter()
        prover = subprocess.run(command, cwd=GPU, **options)
        elapsed = perf_counter() - start
        output = prover.stdout
        log.write_text(output)
        expected = "Witness cache: regenerate" if regenerate else "Encoded rows on GPU"
        if prover.returncode or expected not in output:
            raise RuntimeError(f"Prover failed or used the wrong cache mode. See {log}\n{output}")
        selected = re.search(r"^K=(\d+) ", output, re.M)
        if not selected or (packing != "auto" and int(selected[1]) != packing):
            raise ValueError(f"Missing or unexpected packing in {log}")
        actual_k = int(selected[1])
        rss = counter(output, "maximum resident set size")
        footprint = counter(output, "peak memory footprint")
        if regenerate and max(rss, footprint) >= MEMORY_LIMIT:
            raise RuntimeError(f"Prover peak must stay below {MEMORY_LIMIT:,} bytes. "
                               f"Footprint {footprint:,} bytes, RSS {rss:,} bytes. See {log}")
        layout = re.search(r"^Batch: (\d+) witness rows \+ (\d+) masks", output, re.M)
        if not layout:
            raise ValueError(f"Missing row counts in {log}")
        rows, masks = map(int, layout.groups())

        # Run verification outside the time wrapper and measure the actual protobuf file.
        verify = ["./instance_batch", "verify", "--workers", "1", *args]
        verifier = subprocess.run(verify, cwd=CPU, **options)
        log.write_text(output + verifier.stdout)
        if verifier.returncode:
            raise RuntimeError(f"CPU verification failed. See {log}\n{verifier.stdout}")
        size = proof.stat().st_size
        proof.replace(directory / proof.name)

    # Only encoded masks survive between stages in regeneration mode.
    cache_bytes = (masks if regenerate else rows + masks) * 4 * actual_k * 32
    return dict(run=trial, instances=instances, packing=actual_k, witness_rows=rows,
                cache_bytes=cache_bytes, max_rss_bytes=rss,
                peak_footprint_bytes=footprint, proof_bytes=size, setup_s=timing(output, "WebGPU setup"),
                stage1_s=timing(output, "Stage 1"), stage2_s=timing(output, "Stage 2"),
                stage3_s=timing(output, "Stage 3"), stages_s=timing(output, "Prover stages"),
                incl_setup_s=timing(output, "Stages plus"), process_s=round(elapsed, 6),
                cpu_verify_s=timing(verifier.stdout, "Batch verified in"))


def parse_packing(value):
    if value == "auto":
        return value
    k = int(value)
    if k < 256 or k & (k - 1):
        raise argparse.ArgumentTypeError("Use auto or a power of two of at least 256")
    return k


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=1, help="trials per case")
    parser.add_argument("--instances", type=int, nargs="+", default=[100, 200, 500])
    parser.add_argument("--regenerate", action="store_true",
                        help="Regenerate witnesses, use automatic packing by default and "
                             "require both peak memory counters to stay below 2 GB")
    parser.add_argument("--packings", type=parse_packing, nargs="+", metavar="K",
                        help="List of packings, including auto")
    args = parser.parse_args()
    if sys.platform != "darwin":
        parser.error("This sweep expects the macOS version of /usr/bin/time -l")
    if args.runs < 1:
        parser.error("--runs must be positive")
    if not all(1 <= n <= 1036 for n in args.instances):
        parser.error("The demo supports 1 through 1036 distinct inputs")
    packings = args.packings or (["auto"] if args.regenerate else [8192, 16384, 32768])
    # Resolve auto first so an explicit request for the same K is measured once.
    packings = sorted(dict.fromkeys(packings), key=lambda k: k != "auto")
    if (GPU / "edit_distance.wasm").read_bytes() != (CPU / "edit_distance.wasm").read_bytes():
        parser.error("WASM builds differ")

    directory = GPU / ("regeneration" if args.regenerate else "packing-sweep")
    directory.mkdir(exist_ok=True)
    with (directory / "results.csv").open("w", newline="") as out:
        writer = csv.DictWriter(out, fieldnames=FIELDS, lineterminator="\n")
        writer.writeheader()
        for n in args.instances:
            sizes = {}
            for trial in range(1, args.runs + 1):
                automatic = None
                for packing in packings:
                    if packing == automatic:
                        continue
                    row = measure(n, packing, trial, directory, args.regenerate)
                    k = row["packing"]
                    if packing == "auto":
                        automatic = k
                    writer.writerow(row)
                    out.flush()
                    sizes.setdefault(k, []).append(row["proof_bytes"])
                    print(f"{n} instances, K={k}, trial {trial}, {row['proof_bytes']:,} bytes, "
                          f"peak footprint {row['peak_footprint_bytes'] / 2**20:.1f} MiB, "
                          f"RSS {row['max_rss_bytes'] / 2**20:.1f} MiB, "
                          f"stages {row['stages_s']:.4f} s, CPU verified", flush=True)
            best = min(sizes, key=lambda k: median(sizes[k]))
            print(f"Smallest median proof tested for {n} instances at K={best} "
                  f"({median(sizes[best]):,} bytes)", flush=True)


if __name__ == "__main__":
    main()
