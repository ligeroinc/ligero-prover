#!/usr/bin/env python3
"""Goldilocks RV32IM size search and sequential macOS measurements. Run at worktree root."""
import argparse
import csv
import re
import shlex
import shutil
import subprocess
import time
from pathlib import Path

from rv_browser import NTT_TILES

CPU = "build/batch/riscv_batch"
GPU = "build/batch-gpu/riscv_batch"
ROOT = Path("build/rv-goldilocks-measure")
DATA = Path("docs/rv-goldilocks-results.csv")
GRID = Path("docs/rv-goldilocks-packing.csv")
LIMIT = 2_000_000_000
# Match zkp/rv/ntt.hpp. Goldilocks cells take 8 bytes and SHA-256 digests take 32.
FIELD_BYTES, DIGEST_BYTES = 8, 32
SAMPLES = 192
LOOKUP_REPETITIONS, TEST_REPETITIONS = 2, 2
TEST_ROWS = 3 * TEST_REPETITIONS
CASES = {"100k": (100000, 1), "1m": (1000000, 1), "10m": (10000000, 1),
         "x100": (64, 100), "x200": (64, 200), "x500": (64, 500)}


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout


def fields(s):
    return dict(re.findall(r"(\w+)=([^\s]+)", s))


def fixture(case):
    steps, runs = CASES[case]
    ROOT.mkdir(exist_ok=True, parents=True)
    args = ["--elf", str(ROOT / (case + ".elf")), "--io", str(ROOT / (case + ".txt")),
            "--steps", str(steps)]
    run([CPU, "fixture", *args, "--runs", str(runs)])
    return args


def layout(args, block, k, limb, range_limb=8):
    config = [*args, "--block", str(block), "--packing", str(k), "--limb", str(limb)]
    if range_limb != 8:
        config.extend(["--range-limb", str(range_limb)])
    out = fields(run([CPU, "describe", *config]))
    return {key: int(v) for key, v in out.items() if v.isdigit()}


def ceil(n, k):
    return (n + k - 1) // k


def frame_bytes(wires, products, queries):
    return FIELD_BYTES * (1 + wires + 3 * products + 2 * LOOKUP_REPETITIONS * queries)


def candidates(case, args, range_limb=8):
    steps, runs = CASES[case]
    for bits in (4, 8):
        one, two = (layout(args, b, 8192, bits, range_limb) for b in (1, 2))
        endpoint_frame = frame_bytes(one["wires1"], one["products1"], one["lookups1"])
        for k in [256 << i for i in range(10)]:
            width = k - SAMPLES
            rows = lambda x: ceil(x, width)
            endpoint_rows = rows(one["wires1"]) + 3 * rows(one["products1"])
            endpoint_rows += 3 * rows(LOOKUP_REPETITIONS * one["lookups1"])
            by_size = []
            for b in range(1, 4097):
                def count(key):
                    return one[key] + (b - 1) * (two[key] - one[key])
                blocks = ceil(steps, b)
                wires = count("wires0")
                products = count("products0") + bool(steps % b)
                queries = count("lookups0")
                base = rows(wires) + 3 * rows(products)
                # Repetition triples are interleaved before the row boundary.
                aux = 3 * rows(LOOKUP_REPETITIONS * queries)
                frame = max(frame_bytes(wires, products, queries), endpoint_frame)
                template = FIELD_BYTES * TEST_REPETITIONS * 4 * k * max(base + aux, endpoint_rows)
                if template > 256 << 20 or frame > 128 << 20:
                    continue
                total = runs * (blocks * (base + aux) + endpoint_rows) + TEST_ROWS + rows(one["tables"])
                fixed = 80 + FIELD_BYTES * (TEST_ROWS * 4 * k + SAMPLES * total)
                upper = fixed + 2 * SAMPLES * DIGEST_BYTES * ((4*k).bit_length()-1)
                info = dict(case=case, steps=steps, runs=runs, limb=bits, packing=k,
                            block=b, slots=runs*blocks*b, rows=total, template_bytes=template,
                            fixed_bytes=fixed, upper_bytes=upper, best_block=0, selected=0)
                by_size.append(info)
            if not by_size:
                continue
            best = min(by_size, key=lambda r: (r["fixed_bytes"], r["slots"], -r["block"]))
            best["best_block"] = 1
            for row in by_size:
                if row is best or (k in (8192, 16384, 32768) and row["block"] in (256,512,1024,2048)):
                    yield row


def save(path, rows):
    with path.open("w", newline="") as f:
        w = csv.DictWriter(f, list(rows[0]), lineterminator="\n")
        w.writeheader()
        w.writerows(rows)


def plan(range_limb=8):
    grid = []
    for case in CASES:
        args = fixture(case)
        rows = list(candidates(case, args, range_limb))
        best = min(rows, key=lambda r: (r["fixed_bytes"], r["slots"], -r["limb"]))
        best["selected"] = 1
        for row in rows:
            if row is best or (row["limb"] == 8 and row["packing"] in (8192,16384,32768)
                               and row["block"] in (256,512,1024,2048)):
                actual = layout(args, row["block"], row["packing"], row["limb"], range_limb)
                for k in ("slots", "fixed_bytes", "template_bytes"):
                    if actual[k] != row[k]:
                        raise RuntimeError(f"layout mismatch {k} {row} vs {actual}")
        print(best, flush=True)
        grid.extend(rows)
    save(results_path(GRID, range_limb), grid)


def counter(s, name):
    match = re.search(r"^\s*(\d+)\s+" + name, s, re.MULTILINE)
    if not match:
        raise RuntimeError("missing time -l counter " + name)
    return int(match.group(1))


def results_path(path, range_limb):
    if range_limb == 8:
        return path
    return path.with_name(f"{path.stem}-range{range_limb}{path.suffix}")


def measure(config, backend, range_limb=8, label="", ntt=None):
    case = config["case"]
    base = fixture(case)
    tag = case + "-" + backend + ("" if range_limb == 8 else f"-range{range_limb}")
    output = results_path(DATA, range_limb)
    if label:
        if not re.fullmatch(r"[A-Za-z0-9_-]+", label):
            raise ValueError("Expected a simple filename label")
        tag += "-" + label
        output = output.with_name(f"{output.stem}-{label}.csv")
    log = ROOT / (tag + ".log")
    proof = ROOT / (tag + ".rv")
    args = [*base, "--block", config["block"], "--packing", config["packing"],
            "--limb", config["limb"], "--workers", "8", "--proof", str(proof)]
    if range_limb != 8:
        args.extend(["--range-limb", str(range_limb)])
    meta = fields(run([CPU, "describe", *args]))
    if (meta["fixed_bytes"] != config["fixed_bytes"]
            or int(meta["template_bytes"]) > 256 << 20
            or int(meta["checkpoint_bytes"]) > 192 << 20):
        raise RuntimeError("invalid preflight")
    free = shutil.disk_usage(ROOT).free
    if free < int(config["upper_bytes"]) + (1 << 30):
        raise RuntimeError("insufficient free space")
    p = ["/usr/bin/time", "-l", CPU if backend == "cpu" else GPU,
         "prove", *args, "--backend", backend]
    if backend == "webgpu" and ntt is not None:
        p.extend(["--ntt", ntt])
    v = [CPU, "verify", *args]
    print(time.strftime("%T"), "starting", tag, "free", free, "upper", config["upper_bytes"],
          flush=True)
    with log.open("w") as out:
        print(shlex.join(p), file=out, flush=True)
        start = time.monotonic()
        result = subprocess.run(p, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        elapsed = time.monotonic() - start
        print(result.stdout, result.stderr, file=out, flush=True)
        result.check_returncode()
        data = fields(result.stdout)
        footprint = counter(result.stderr, "peak memory footprint")
        rss = counter(result.stderr, "maximum resident set size")
        if backend == "webgpu" and ("Apple M4 Max" not in result.stderr or "Metal" not in result.stderr):
            raise RuntimeError("native Metal adapter required")
        size = proof.stat().st_size
        if (int(data["bytes"]) != size or size > int(config["upper_bytes"])
                or data.get("verified") != "1"
                or int(data["retired"]) != int(config["steps"]) * int(config["runs"])):
            raise RuntimeError("wrong proof or workload")
        print(shlex.join(v), file=out, flush=True)
        check = run(v)
        print(check, file=out)
        standalone = fields(check)
        if standalone.get("verified") != "1":
            raise RuntimeError("fresh CPU verifier failed")
    row = dict(case=case, backend=backend, steps=data["steps"], runs=data["runs"],
               retired=data["retired"], padding=int(data["slots"])-int(data["retired"]))
    for k in ("block", "packing", "limb", "workers", "window", "checkpoint_bytes",
              "template_bytes", "base_rows", "aux_rows", "queries", "fields", "triples",
              "equations", "preprocess", "emulate", "commit", "reciprocal", "tests",
              "open", "verify", "total", "bytes"):
        row[k] = data[k]
    row.update(wall_s=round(elapsed, 6), ips=round(int(data["retired"])/elapsed, 2),
               footprint=footprint, rss=rss, standalone_s=standalone["total"],
               disk_free=free, status="pass" if max(footprint, rss)<LIMIT else "over budget",
               command=shlex.join(p), verifier=shlex.join(v))
    with output.open("a", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(row), lineterminator="\n")
        if f.tell() == 0:
            w.writeheader()
        w.writerow(row)
    print(time.strftime("%T"), tag, row["status"], "bytes", size, "wall", row["wall_s"],
          "peak", footprint, "rss", rss, "fresh CPU", standalone["total"], flush=True)
    if row["status"] != "pass":
        raise RuntimeError("process memory exceeded budget")


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument("--plan", action="store_true", help="regenerate the public shape search")
    cli.add_argument("--cases", nargs="+", choices=CASES)
    cli.add_argument("--backends", nargs="+", choices=("cpu", "webgpu"), default=["cpu", "webgpu"])
    cli.add_argument("--ntt", choices=NTT_TILES,
                     help="override the native WebGPU NTT")
    cli.add_argument("--range-limb", type=int, choices=(8, 13), default=8)
    cli.add_argument("--label", default="", help="append a label to proof, log and result names")
    opt = cli.parse_args()
    if opt.plan:
        plan(opt.range_limb)
        if not opt.cases:
            return
    with results_path(GRID, opt.range_limb).open() as f:
        selected = {r["case"]: r for r in csv.DictReader(f) if r["selected"]=="1"}
    for case in opt.cases or CASES:
        for backend in opt.backends:
            measure(selected[case], backend, opt.range_limb, opt.label, opt.ntt)


if __name__ == "__main__":
    main()
