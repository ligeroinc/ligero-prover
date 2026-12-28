#!/usr/bin/env python3
"""Validate the RV sweep CSV and render the local Markdown tables."""
import csv
from pathlib import Path

from rv_sweep import CASES, DATA, GRID, LIMIT, ROOT


def check(condition, msg):
    if not condition:
        raise RuntimeError(msg)


def read():
    with GRID.open() as f:
        selected = {r["case"]: r for r in csv.DictReader(f) if r["selected"] == "1"}
    with DATA.open() as f:
        measurements = list(csv.DictReader(f))
    check(len(measurements) >= 2*len(CASES), "incomplete measurement log")
    by_case = {}
    for r in measurements:
        case, backend = r["case"], r["backend"]
        steps, runs = CASES[case]
        check(r["status"] == "pass", "review unsuccessful attempts separately")
        for k in ("footprint", "rss"):
            check(0 < int(r[k]) < LIMIT, f"{case} {backend} memory: {k}")
        check(r["workers"] == "8" and int(r["retired"]) == steps*runs, "workload mismatch")
        cfg = selected[case]
        for k in ("steps", "runs", "block", "packing", "limb", "template_bytes"):
            check(r[k] == cfg[k], f"selected configuration mismatch {case} {k}")
        check(int(r["retired"]) + int(r["padding"]) == int(cfg["slots"]), "padded bound")
        check(int(r["base_rows"]) + int(r["aux_rows"]) == int(cfg["rows"]), "row count")
        size = int(r["bytes"])
        check(int(cfg["fixed_bytes"]) <= size <= int(cfg["upper_bytes"]), "proof length")
        check((size - int(cfg["fixed_bytes"])) % 64 == 0, "Merkle opening sizes")
        check(float(r["standalone_s"]) > 0, "verification time")
        check(abs(float(r["ips"])*float(r["wall_s"])-steps*runs) < 0.01*float(r["wall_s"])+1,
              "throughput mismatch")
        by_case.setdefault(case, {})[backend] = r

    for case in CASES:
        cpu, metal = (by_case[case][b] for b in ("cpu", "webgpu"))
        for key in ("retired", "padding", "fields", "equations", "triples", "queries",
                    "base_rows", "aux_rows", "block", "limb", "packing"):
            check(cpu[key] == metal[key], f"comparison mismatch {case} {key}")
        for r in (cpu, metal):
            tag = case + "-" + r["backend"]
            proof = ROOT / (tag + ".rv")
            log = ROOT / (tag + ".log")
            if proof.exists():
                check(proof.stat().st_size == int(r["bytes"]), "file length mismatch")
            if log.exists():
                check(log.read_text().count("verified=1") == 2, "missing verifier result")
    if ROOT.exists():
        elfs = [ROOT / f"x{n}.elf" for n in (100,200,500)]
        if all(x.is_file() for x in elfs):
            check(len({x.read_bytes() for x in elfs}) == 1, "different independent-run ELF")
    return by_case


def display(case):
    n, runs = CASES[case]
    return f"{n:,}" if runs == 1 else f"{runs} × {n}"


def main():
    data = read()
    rows = [data[case][b] for case in CASES for b in ("cpu", "webgpu")]
    report = [
        "# RV32IM CPU and WebGPU benchmarks",
        "",
        "The [10M WebGPU follow-up](rv-10m-profile.md) breaks down the circuit, compares native "
        "Dawn with Chrome, and measures the updated prover. The original benchmark results below are preserved.",
        "",
        "One serialized proof per workload and backend. All twelve proofs passed a separate "
        "CPU-only verifier. Each prover used eight CPU workers. The independent batches "
        "use one identical 64-instruction ELF and an ordered list of distinct input words.",
        "",
        "## Full command",
        "",
        "| Retired instructions | CPU s | Metal s | CPU / Metal | CPU insn/s | Metal insn/s | CPU proof bytes | Metal proof bytes |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for case in CASES:
        a, b = data[case]["cpu"], data[case]["webgpu"]
        cpu, gpu = float(a["wall_s"]), float(b["wall_s"])
        report.append(f'| {display(case)} | {cpu:,.3f} | {gpu:,.3f} | {cpu/gpu:.2f}× | '
                      f'{float(a["ips"]):,.0f} | {float(b["ips"]):,.0f} | '
                      f'{int(a["bytes"]):,} | {int(b["bytes"]):,} |')
    report += [
        "",
        "## Process memory and verification",
        "",
        f'The largest peak footprint was **{max(int(r["footprint"]) for r in rows):,} bytes**. '
        f'The largest maximum RSS was **{max(int(r["rss"]) for r in rows):,} bytes**. '
        "Each is below the decimal 2,000,000,000-byte ceiling. These overlapping macOS "
        "counters are reported separately. They include device setup, emulation, proof "
        "serialization and the built-in CPU check. The additional verifier runs afterward.",
        "",
        "| Workload | Backend | Peak footprint bytes | Max RSS bytes | Self-check s | Fresh verification s |",
        "| --- | --- | ---: | ---: | ---: | ---: |",
    ]
    for r in rows:
        report.append(f'| {display(r["case"])} | {r["backend"]} | {int(r["footprint"]):,} | '
                      f'{int(r["rss"]):,} | {float(r["verify"]):.3f} | {float(r["standalone_s"]):.3f} |')
    report += [
        "",
        "## Proving passes",
        "",
        "Preprocessing and emulation are in milliseconds. The four passes are in seconds. "
        "Preprocessing includes ELF validation and layout construction. Emulation "
        "prepares checkpoints. Base includes engine setup. Auxiliary includes "
        "reciprocal generation. Tests include reusable coefficient transforms. "
        "Opening includes sampling, witness regeneration and proof output.",
        "",
        "| Workload | Backend | Preprocess ms | Emulate ms | Base s | Auxiliary s | Tests s | Open s |",
        "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for r in rows:
        times = [float(r[k])*1000 for k in ("preprocess", "emulate")]
        times.extend(float(r[k]) for k in ("commit", "reciprocal", "tests", "open"))
        report.append(f'| {display(r["case"])} | {r["backend"]} | '
                      + " | ".join(f"{v:.3f}" for v in times) + " |")
    report += [
        "",
        "## Selected layouts",
        "",
        "Both backends used the same public shape. The counts include endpoint "
        "records and any inactive slots. Lookups count auxiliary triples including "
        "signed history events. Products include those triples. Linear counts "
        "include both tuple-binding equations per lookup and public bindings.",
        "",
        "| Workload | Padding | Slots/block | K | Logic bits | Base rows | Aux rows | Lookups | Products | Linear equations |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for case in CASES:
        r = data[case]["cpu"]
        keys = ("padding", "block", "packing", "limb", "base_rows", "aux_rows", "queries",
                "triples", "equations")
        report.append(f'| {display(case)} | ' + " | ".join(f"{int(r[k]):,}" for k in keys) + " |")
    report += [
        "",
        "The [packing search](rv-packing.csv) minimizes the fixed header, test vectors "
        "and sampled fields. It considers 4- and 8-bit lookup limbs, every block length "
        "from 1 to 4,096 and every power of two from 256 to 131,072. This maximum K "
        "keeps a complete set of three encoded rows within a 64 MiB dispatch. "
        "Ties prefer fewer allocated slots. Proof size has priority over speed. "
        "Randomness changes the number of shared Merkle siblings slightly. "
        "The CSV includes an authentication upper bound, the best block per K and "
        "logic width, and the starting grid where the template fits.",
        "",
        "The search derives counts per slot from the compiled one- and two-slot "
        "layouts for these even-length guests. A nondividing block adds the extra "
        "bound check to the shared shape. Each winner and the initial 8-bit grid "
        "are cross-checked against the actual compiled shape. Each proof uses one "
        "histogram, one set of aggregate masks and two roots for the entire batch.",
        "",
        "## Method and reproduction",
        "",
        "Apple M4 Max, macOS 27.0.1 (26A434), Apple Clang 21.0.0, arm64, C++20 "
        "Release with -O3 and NDEBUG, native Dawn 2dbf4a96 on Metal. "
        "The [raw CSV](rv-results.csv) includes all timings in seconds, field and "
        "constraint counts, replay window, checkpoint and template sizes, preflight "
        "disk availability, and the exact prove and verify commands. Both CPU "
        "and GPU commands were run sequentially using fresh randomness. Wall time "
        "covers command launch through exit, including self-verification. The "
        "separate verification time covers verifier preprocessing and checking. "
        "There is one observation per backend and workload. Speedups describe this "
        "machine and run and carry no estimate of run-to-run variation.",
        "",
        "The [protocol guide](rv-protocol.md) explains the build, workload and "
        "trust assumptions. The [coverage matrix](rv-machine.md#coverage-matrix) "
        "lists the tested instruction variants. The vector guest initializes a "
        "counter, loops over load, addition, XOR, store, pointer increment and wrap, "
        "decrement and branch, then retires the required number of NOPs and ECALL. "
        "The independent workloads have seven loop iterations per run. The native "
        "fixture computes the expected output from the input word and RAM image.",
        "",
        "Run from the worktree root after building both configurations. The "
        "measurement script appends to the CSV, keeps per-case proof files under "
        "the ignored build directory and checks both memory counters. The report "
        "uses the latest successful pair for each workload.",
        "",
        "~~~sh",
        "python3 -B benchmarks/rv_sweep.py --plan",
        "python3 -B benchmarks/rv_sweep.py --ntt base --cases 100k x100 x200 x500",
        "python3 -B benchmarks/rv_sweep.py --ntt base --cases 1m 10m",
        "python3 -B benchmarks/rv_report.py",
        "~~~",
        "",
        "These are measurements of the bounded public-I/O research implementation. "
        "No resource-limited attempt occurred in this benchmark series. The "
        "measurements do not establish security, privacy or a memory bound for "
        "unmeasured programs, configurations or driver versions.",
    ]
    Path("docs/rv-benchmarks.md").write_text("\n".join(report)+"\n")


if __name__ == "__main__":
    main()
