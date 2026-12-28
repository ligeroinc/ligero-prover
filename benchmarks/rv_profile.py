#!/usr/bin/env python3
"""Validate and collect the two 10M WebGPU profiles. Run after the benchmarks."""
import argparse
import csv
import json
import subprocess
import sys
from pathlib import Path

from rv_sweep import DATA, LIMIT, ROOT, results_path

WEB = Path("build/rv-web")
PASSES = ("commit", "reciprocal", "tests", "open")
STEPS = 10_000_000


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def profile(width, repeat=False):
    source = DATA.with_name("rv-results-device.csv") if width == 8 else results_path(DATA, width)
    with source.open() as f:
        rows = [r for r in csv.DictReader(f) if r["case"] == "10m" and r["backend"] == "webgpu"]
    native = rows[-1]
    check(native["status"] == "pass" and float(native["standalone_s"]) > 0, "native verifier")
    block = int(native["block"])
    tag = f"loop-{STEPS}-{block}-131072-8-8" + ("" if width == 8 else f"-range{width}")
    if repeat:
        tag += "-repeat"
    for ext in (".elf", ".txt"):
        check((WEB / (tag+ext)).read_bytes() == (ROOT / ("10m"+ext)).read_bytes(), "fixture mismatch")
    result = json.loads((WEB / (tag+".json")).read_text())
    check(result["verified"] and result["isolated"], "browser verification or isolation")
    check(result.get("rangeLimb", 8) == width and result["block"] == block, "layout")
    check(result["workers"] == int(native["workers"]) == 8 and
          result["k"] == int(native["packing"]) == 131072 and
          result["limb"] == int(native["limb"]) == 8, "configuration")
    stats = result["gpu"]
    check(stats.get("ntt", "base") == "base", "historical profile requires --ntt base")
    check(stats["timestamps"] and stats["invalidTimestamps"] == 0, "incomplete timestamps")
    check(stats["name"] == "apple / metal-3", "expected measured Metal backend")
    for peak in (result["peakFootprint"], result["peakRSS"], int(native["footprint"]), int(native["rss"])):
        check(0 < peak < LIMIT, "memory budget")
    metrics = result["metrics"]
    check((WEB / (tag+".rv")).stat().st_size == metrics["bytes"], "browser proof length")
    cost = json.loads(subprocess.check_output([
        "build/batch/rv_counts", "--steps", str(STEPS), "--packing", "131072",
        "--limb", "8", "--block", str(block), "--range-limb", str(width)
    ]))
    for key in ("retired", "fields", "triples", "queries", "base_rows", "aux_rows"):
        check(cost[key] == int(native[key]) == metrics[key], key)
    check(cost["equations"] == int(native["equations"]), "equation count")
    check(cost["retired"] == STEPS and cost["padding"] == int(native["padding"]), "retired count")
    check(sum(t["enabled"] for t in cost["by_tag"].values()) == cost["enabled_queries"], "events")
    check(sum(t["queries"] for t in cost["by_tag"].values()) == cost["queries"], "queries")
    for key in ("test", "gather", "invert"):
        check(stats["calls"][key] == 3 * (cost["blocks"] + 1), key)
    times = stats["gpuMs"]
    groups = {
        "commit_ntt": ("commit.ntt",),
        "tests_ntt": ("tests.ntt", "tests.coeffNtt"),
        "opening_ntt": ("gather.ntt", "gather.pruned"),
        "test_products": ("tests.dot",),
        "sha256": ("commit.sha256", "pair.sha256"),
        "inversion": ("invert.products", "invert.reciprocals"),
    }
    check(sorted(t for names in groups.values() for t in names) == sorted(times), "timestamp keys")
    seconds = {key: sum(times[t] for t in names)/1000 for key, names in groups.items()}
    four_pass = {name: sum(float(row[k]) for k in PASSES)
                 for name, row in [("native", native), ("chrome", metrics)]}
    # Three replays of the per-block and endpoint reciprocals. Each stripe
    # of at most 32 field elements also returns its product to the CPU.
    stripes = (cost["endpoints"]["queries"] + 31)//32
    block_queries = cost["slot"]["queries"]*block + cost["block_overhead"]["queries"]
    stripes += ((block_queries+31)//32)*cost["blocks"]
    inverse_readback = 3 * (cost["queries"] + stripes) * 32
    check(inverse_readback <= stats["bytesDownloaded"], "inverse traffic")
    return dict(range_limb=width, repeat=repeat, native_csv=str(source), layout=cost, browser=result,
                four_pass_seconds=four_pass, chrome_timestamp_seconds=seconds,
                chrome_inverse_readback_bytes=inverse_readback)


def control():
    """Counterbalance order in short, separately verified browser proofs."""
    steps = 300000
    runs = []
    for index, width in enumerate((8, 13, 13, 8), 1):
        block = 3444 if width == 8 else 3964
        label = f"control-{index}-range{width}"
        tag = f"loop-{steps}-{block}-131072-8-8" + ("" if width == 8 else "-range13")
        cmd = [sys.executable, "-B", "benchmarks/rv_browser.py", "--steps", str(steps),
               "--block", str(block), "--range-limb", str(width), "--packing", "131072",
               "--limb", "8", "--workers", "8", "--ntt", "base"]
        with (WEB / (label+".log")).open("w") as log:
            subprocess.run(cmd, stdout=log, check=True)
        data = json.loads((WEB / (tag+".json")).read_text())
        metrics, gpu = data["metrics"], data["gpu"]
        check(data["verified"] and metrics["retired"] == steps and gpu["timestamps"]
              and not gpu["invalidTimestamps"] and gpu["name"] == "apple / metal-3", label)
        check(0 < max(data["peakFootprint"], data["peakRSS"]) < LIMIT, "browser memory")
        row = dict(trial=index, steps=steps, range_limb=width, block=block, packing=data["k"],
                   fields=metrics["fields"], queries=metrics["queries"],
                   prove_s=metrics["prove"], passes_s=round(sum(metrics[k] for k in PASSES), 6),
                   gpu_s=round(sum(gpu["gpuMs"].values())/1000, 6),
                   stripe_s=round(gpu["wallMs"]["invert.stripes"]/1000, 6),
                   footprint=data["peakFootprint"], rss=data["peakRSS"], verified=data["verified"])
        runs.append(row)
        print(row, flush=True)
        (WEB / (label+".json")).write_text(json.dumps(data, indent=2)+"\n")
    with Path("docs/rv-chrome-control.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, list(runs[0]), lineterminator="\n")
        writer.writeheader()
        writer.writerows(runs)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--control", action="store_true", help="also run four short Chrome proofs")
    parser.add_argument("--repeats", action="store_true", help="validate the reverse-order runs too")
    args = parser.parse_args()
    if args.control:
        control()
    report = [profile(8), profile(13)]
    if args.repeats:
        report.extend([profile(13, True), profile(8, True)])
    for r in report:
        print(r["range_limb"], r["four_pass_seconds"], r["chrome_timestamp_seconds"])
    Path("docs/rv-10m-profile.json").write_text(json.dumps(report, indent=2)+"\n")
