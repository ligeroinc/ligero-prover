#!/usr/bin/env python3
"""Check each verified RV benchmark artifact and export operation and byte counts."""
import argparse
import csv
import json
from pathlib import Path
import re
import struct

from rv_browser import WEB
from rv_ntt import PARAMS, PASSES, check
from rv_sweep import CPU, SAMPLES, ceil, fields, run, save


def components(path, shape, length):
    k = shape["packing"]
    with path.open("rb") as proof:
        magic, packing = struct.unpack("<QQ", proof.read(16))
    check(magic == 0x02474D4932335652 and packing == k, "wrong RV proof header")
    check(path.stat().st_size == length, "proof file changed")
    width = k - SAMPLES
    blocks = ceil(shape["steps"], shape["block"])
    reps = shape["lookup_repetitions"]
    rows = dict(wires=blocks * ceil(shape["wires0"], width),
                products=blocks * 3 * ceil(shape["products0"], width),
                endpoint_base=ceil(shape["wires1"], width) + 3 * ceil(shape["products1"], width),
                histogram=ceil(shape["tables"], width), masks=3 * shape["test_repetitions"])
    check(sum(rows.values()) == shape["base_rows"], "base row layout")
    rows.update(logup=blocks * 3 * ceil(reps * shape["lookups0"], width),
                endpoint_logup=3 * ceil(reps * shape["lookups1"], width))
    check(rows["logup"] + rows["endpoint_logup"] == shape["aux_rows"], "lookup row layout")
    parts = dict(version_and_packing=16, roots=64)
    for name in ("code", "linear", "quadratic"):
        parts[name] = 8 * 4 * k * shape["test_repetitions"]
    parts.update({name: count * SAMPLES * 8 for name, count in rows.items()})
    check(sum(parts.values()) == shape["fixed_bytes"], "fixed proof length")
    # The independent verifier authenticated both paths at identical positions.
    siblings, remainder = divmod(length - sum(parts.values()), 64)
    check(0 <= siblings <= SAMPLES * 19 and not remainder, "Merkle lists")
    parts.update(base_path=32 * siblings, logup_path=32 * siblings)
    check(sum(parts.values()) == length, "total proof length")
    return dict(**parts, total=length, siblings_per_tree=siblings)


def artifacts(folder, row, shape):
    mode = row["ntt"]
    gpu = {stage: {} for stage in PASSES}
    worker = {}
    # At this fixed packing every block and the endpoint have one base and
    # one auxiliary tile. The histogram and pre-encoded masks are base only.
    aux = ceil(shape["steps"], shape["block"]) + 1
    base = aux + 1
    both = base + aux
    if row["backend"] == "native":
        tag = folder / ("native-" + mode)
        stats = fields(tag.with_suffix(".log").read_text().splitlines()[1])
        host = json.loads(stats.get("controller", "[]"))
        report = tag.with_suffix(".time").read_text()
        calls = {}
        for stage, op, ns, count in re.findall(r"gpu_time (\w+)\.(\w+) (\d+) (\d+)", report):
            calls[stage + "." + op] = int(count)
            gpu[stage][op] = int(ns) / 1e9
        if calls:
            expected = {"commit.ntt": base, "commit.sha256": base + 1, "commit.pair": base,
                        "reciprocal.ntt": aux, "reciprocal.sha256": aux, "reciprocal.pair": aux - 1,
                        "reciprocal.prepare": aux, "tests.prepare": aux, "open.prepare": aux,
                        "tests.ntt": both, "tests.dot": both, "open.ntt": both, "open.pruned": both}
            check(calls == expected, "missing native GPU timestamps")
    else:
        tag = WEB / f"loop-{shape['steps']}-3964-131072-8-8-range13-{folder.name}-{mode}"
        data = json.loads(tag.with_suffix(".json").read_text())
        host = data["metrics"].get("controller", [])
        expected = {"commit.ntt": both, "commit.sha256": both + 1, "pair.sha256": both - 1,
                    "aux.prepare": 3 * aux, "tests.coeffNtt": 5, "tests.ntt": both,
                    "tests.dot": both, "gather.ntt": both, "gather.pruned": both}
        check(data["gpu"]["gpuPasses"] == expected, "missing Chrome GPU timestamps")
        for stage, timings in data["gpu"]["stageGpuMs"].items():
            worker[stage] = round(sum(data["gpu"]["stageWallMs"][stage].values()) / 1000, 6)
            for key, ms in timings.items():
                op = "pair" if key == "pair.sha256" else key.split(".")[1]
                gpu[stage][op] = ms / 1000
        seconds = sum(sum(group.values()) for group in gpu.values())
        check(abs(seconds - float(row["gpu_compute_s"])) < 1e-6, "timestamp accounting")
    check(row["verified"] == "True", "unverified run")
    parts = components(tag.with_suffix(".rv"), shape, int(row["proof_bytes"]))
    return host, gpu, worker, parts


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("folders", type=Path, nargs="+")
    parser.add_argument("--out", type=Path, required=True, help="prefix for output CSVs")
    parser.add_argument("--summary-only", action="store_true", help="only export the run-level CSV")
    opts = parser.parse_args()
    runs, operations, sizes = [], [], []
    for folder in opts.folders:
        with (folder / "results.csv").open() as source:
            rows = list(csv.DictReader(source))
        body = run([CPU, "describe", "--elf", str(folder / "loop.elf"), "--io",
                    str(folder / "loop.txt"), "--steps", rows[0]["steps"], *PARAMS])
        shape = {k: int(v) for k, v in fields(body).items() if v.isdigit()}
        for row in rows:
            host, gpu, worker, parts = artifacts(folder, row, shape)
            key = dict(run=folder.name, backend=row["backend"], ntt=row["ntt"])
            sizes.append({**key, **parts})
            timed = any(gpu.values())
            if timed:
                check(all("ntt" in gpu[s] for s in PASSES), "missing GPU profile")
                row["gpu_compute_s"] = round(sum(sum(stage.values()) for stage in gpu.values()), 6)
                for field, ops in [("gpu_ntt_s", ("ntt", "coeffNtt", "pruned")), ("gpu_aux_s", ("prepare",))]:
                    row[field] = round(sum(stage.get(op, 0) for stage in gpu.values() for op in ops), 6)
            runs.append({"run": folder.name, **row})
            if opts.summary_only:
                continue
            check(len(host) == len(PASSES), "incomplete host profile")
            for stage, profile in zip(PASSES, host):
                remaining = float(row[stage]) - sum(profile.values())
                check(remaining > -0.0001, "overlapping controller times")
                profile["device_calls"] = profile.pop("backend")
                detail = dict(**key, stage=stage, seconds=row[stage], **profile, other=round(remaining, 6))
                detail["chrome_worker"] = worker.get(stage, "")
                for op in ("ntt", "prepare", "sha256", "pair", "coeffNtt", "dot", "pruned"):
                    detail["gpu_" + op] = round(gpu[stage].get(op, 0), 6) if timed else ""
                operations.append(detail)
    save(opts.out.with_suffix(".csv"), runs)
    if operations:
        save(opts.out.with_name(opts.out.name + "-ops.csv"), operations)
        save(opts.out.with_name(opts.out.name + "-bytes.csv"), sizes)


if __name__ == "__main__":
    main()
