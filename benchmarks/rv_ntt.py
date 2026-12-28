#!/usr/bin/env python3
"""Measure full, freshly verified RV proofs, one hardware run at a time on macOS."""
import argparse
import csv
import json
import os
from pathlib import Path
import random
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time

from rv_browser import Monitor, NTT_TILES, WEB
from rv_sweep import CPU, GPU, LIMIT, counter, fields, run

# The two counts are per encoding dispatch sequence and its pruned prefix.
MODES = {"base": (22, 12), "shared512": (20, 10), "radix4": (11, 6), "radix8": (9, 5)}
GRID = [mode for mode in NTT_TILES if "-t" in mode]

BACKENDS = ("native", "chrome")
# Expected automatic selections for this runner's fixed K = 131072.
DEFAULTS = {"native": "r8-t2048", "chrome": "radix4"}
PASSES = ("commit", "reciprocal", "tests", "open")
PARAMS = ["--block", "3964", "--packing", "131072", "--limb", "8",
          "--workers", "8", "--range-limb", "13"]
STEPS = 10_000_000


def dispatches(mode):
    if mode in MODES:
        return MODES[mode]
    radix, tile = map(int, mode[1:].split("-t"))
    depth = radix.bit_length() - 1

    def passes(length):
        stages = length.bit_length() - 1
        return (stages + depth - 1) // depth

    prefix = passes(131072 // tile) + 2 + (tile == 256)
    return prefix + passes(524288 // max(512, tile)), prefix


def check(ok, msg):
    if not ok:
        raise RuntimeError(msg)


def native(folder, mode, args, automatic=False):
    tag = folder / ("native-" + mode)
    proof = tag.with_suffix(".rv")
    cmd = ["/usr/bin/time", "-l", GPU, "prove", *args, "--proof", str(proof),
           "--backend", "webgpu"]
    if not automatic:
        cmd.extend(["--ntt", mode])
    verify = [CPU, "verify", *args, "--proof", str(proof)]
    with tag.with_suffix(".log").open("w") as out, tag.with_suffix(".time").open("w") as err:
        print(shlex.join(cmd), file=out, flush=True)
        child = subprocess.Popen(cmd, stdout=out, stderr=err, start_new_session=True)
        try:
            guard = Monitor(child.pid)
            while child.poll() is None:
                guard.sample()
                try:
                    child.wait(timeout=0.05)
                except subprocess.TimeoutExpired:
                    pass
        finally:
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGTERM)
                child.wait()
        check(child.returncode == 0, f"native run failed, see {tag}.time")
    report = tag.with_suffix(".time").read_text()
    check("Apple M4 Max" in report and "Metal" in report, "expected the M4 Max Metal adapter")
    peaks = counter(report, "peak memory footprint"), counter(report, "maximum resident set size")
    stats = fields(tag.with_suffix(".log").read_text().splitlines()[1])
    check(stats["verified"] == "1" and stats["backend"] == "webgpu", "self-check or backend")
    check(stats["ntt"] == mode, "incorrect native NTT")
    dispatch = int(stats["ntt_dispatches"]), int(stats["opening_prefix"])
    start = time.monotonic()
    verified = run(verify)
    elapsed = time.monotonic() - start
    check(fields(verified)["verified"] == "1", "fresh CPU verifier failed")
    with tag.with_suffix(".log").open("a") as out:
        print(shlex.join(verify), verified, sep="\n", file=out)
    wall = float(re.search(r"([\d.]+)\s+real\b", report).group(1))
    return stats, proof, dispatch, peaks, wall, elapsed, {}


def chrome(folder, mode, args, automatic=False):
    label = folder.name + "-" + mode
    steps = args[5]
    name = f"loop-{steps}-3964-131072-8-8-range13-{label}"
    cmd = [sys.executable, "-B", "benchmarks/rv_browser.py", "--steps", steps,
           *PARAMS, "--label", label]
    if not automatic:
        cmd.extend(["--ntt", mode])
    with (folder / f"chrome-{mode}.log").open("w") as out:
        print(shlex.join(cmd), file=out, flush=True)
        subprocess.run(cmd, stdout=out, check=True)
    for key, ext in [(1, ".elf"), (3, ".txt")]:
        check((WEB / (name+ext)).read_bytes() == Path(args[key]).read_bytes(), "fixture changed")
    data = json.loads((WEB / (name+".json")).read_text())
    gpu = data["gpu"]
    check(data["verified"] and data["isolated"] and gpu["ntt"] == mode, "Chrome run mismatch")
    check(gpu["name"] == "apple / metal-3", "expected Chrome hardware Metal adapter")
    check(gpu["timestamps"] and gpu["invalidTimestamps"] == 0, "incomplete GPU timing")
    dispatch = gpu["nttDispatches"], gpu["openingPrefix"]
    peaks = data["peakFootprint"], data["peakRSS"]
    check(0 < gpu["gatherReadbacks"] < gpu["calls"]["gather"], "expected batched openings")
    durations = gpu["gpuMs"]
    times = dict(gpu_compute_s=round(sum(durations.values())/1000, 6),
                 gpu_ntt_s=round(sum(durations[k] for k in ("commit.ntt", "tests.ntt",
                     "tests.coeffNtt", "gather.ntt", "gather.pruned"))/1000, 6),
                 gpu_buffers=gpu["peakGPUBufferBytes"], samples=data["samples"],
                 gpu_aux_s=round(durations["aux.prepare"]/1000, 6),
                 upload_bytes=gpu["bytesUploaded"], readback_bytes=gpu["bytesDownloaded"],
                 gather_readbacks=gpu["gatherReadbacks"])
    return (data["metrics"], WEB / (name+".rv"), dispatch, peaks,
            data["browserWall"], data["nativeVerifyWall"], times)


def measure(folder, backend, mode, steps, args, shape, automatic=False):
    check(shutil.disk_usage(folder).free > int(shape["fixed_bytes"]) + (2 << 30), "disk space")
    print(time.strftime("%T"), "starting", backend, mode, steps, flush=True)
    runner = native if backend == "native" else chrome
    # Record a discrepancy (e.g. machine sleep) separately from the prover clock.
    offset = time.time() - time.monotonic()
    stats, proof, dispatch, peaks, wall, verify_time, times = runner(folder, mode, args, automatic)
    clock_gap = time.time() - time.monotonic() - offset
    check(dispatch == dispatches(mode), "NTT dispatch count mismatch")
    check(all(0 < x < LIMIT for x in peaks), "memory budget exceeded")
    check(int(stats["retired"]) == steps and verify_time > 0, "retirement or verification")
    for k in ("fields", "queries", "triples", "base_rows", "aux_rows"):
        check(int(stats[k]) == int(shape[k]), f"shape changed: {k}")
    size = proof.stat().st_size
    siblings = size - int(shape["fixed_bytes"])
    check(int(stats["bytes"]) == size and 0 <= siblings <= 2*192*19*32 and
          siblings % 64 == 0, "unexpected proof length")
    passes = sum(float(stats[k]) for k in PASSES)
    row = dict(backend=backend, field=shape["field"], ntt=mode, steps=steps,
               test_repetitions=int(shape["test_repetitions"]),
               lookup_repetitions=int(shape["lookup_repetitions"]), packing=131072, block=3964,
               limb=8, range_limb=13, workers=8, window=int(stats["window"]),
               dispatches=dispatch[0], opening_prefix=dispatch[1])
    for field in ("preprocess", "emulate", *PASSES):
        row[field] = float(stats[field])
    row.update(passes_s=round(passes, 6), ips=round(steps/passes, 2), wall_s=round(wall, 6),
               verify_s=round(verify_time, 6), proof_bytes=size, footprint=peaks[0], rss=peaks[1],
               gpu_compute_s="", gpu_ntt_s="", gpu_buffers="", samples="", gpu_aux_s="", upload_bytes="", readback_bytes="",
               gather_readbacks="",
               clock_gap_s=round(clock_gap, 3), verified=True)
    row.update(times)
    (folder / f"{backend}-{mode}.json").write_text(json.dumps(row, indent=2)+"\n")
    print(time.strftime("%T"), row, flush=True)


def main():
    cli = argparse.ArgumentParser()
    work = cli.add_mutually_exclusive_group()
    work.add_argument("--steps", type=int, default=STEPS)
    work.add_argument("--smoke", action="store_true", help="use ten blocks at full packing")
    cli.add_argument("--backend", choices=BACKENDS, nargs="+", default=BACKENDS)
    modes = cli.add_mutually_exclusive_group()
    modes.add_argument("--grid", choices=("forward", "reverse"),
                       help="run all 16 configurations in a fixed shuffled order or its reverse")
    modes.add_argument("--defaults", action="store_true",
                       help="omit --ntt and check each backend's automatic selection")
    modes.add_argument("--ntt", choices=NTT_TILES, nargs="+", default=list(MODES))
    cli.add_argument("--label", default="ntt", help="isolate additional trials")
    opt = cli.parse_args()
    check(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9-]*", opt.label), "invalid run label")
    steps = 39640 if opt.smoke else opt.steps
    suffix = "smoke" if opt.smoke else "10m" if steps == STEPS else str(steps)
    folder = Path("build/rv-ntt") / f"{opt.label}-{suffix}"
    folder.mkdir(parents=True, exist_ok=True)
    args = ["--elf", str(folder / "loop.elf"), "--io", str(folder / "loop.txt"),
            "--steps", str(steps)]
    run([CPU, "fixture", *args])
    args.extend(PARAMS)
    shape = fields(run([CPU, "describe", *args]))
    check(shape["field"] == "goldilocks" and
          shape["test_repetitions"] == shape["lookup_repetitions"] == "2", "wrong field or tests")
    check(int(shape["template_bytes"]) <= 256 << 20 and
          int(shape["checkpoint_bytes"]) <= 192 << 20, "oversized job")
    if opt.grid:
        opt.ntt = GRID.copy()
        random.Random(3964).shuffle(opt.ntt)
        if opt.grid == "reverse":
            opt.ntt.reverse()
    rows = []
    for backend in opt.backend:
        selected = [DEFAULTS[backend]] if opt.defaults else opt.ntt
        for mode in selected:
            measure(folder, backend, mode, steps, args, shape, opt.defaults)
            rows.append(json.loads((folder / f"{backend}-{mode}.json").read_text()))
            with (folder / "results.csv").open("w", newline="") as f:
                writer = csv.DictWriter(f, fieldnames=list(rows[0]), lineterminator="\n")
                writer.writeheader()
                writer.writerows(rows)


if __name__ == "__main__":
    main()
