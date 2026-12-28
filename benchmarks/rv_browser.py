#!/usr/bin/env python3
"""Run the RV prover inside an isolated, hardware-accelerated Chrome instance."""
import argparse
import ctypes as ct
import http.server
import json
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import tempfile
import time

BASE = Path(__file__).resolve().parents[1]
WEB = BASE / "build/rv-web"
ASSETS = BASE / "browser"
NATIVE = BASE / "build/batch/riscv_batch"
CHROME = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
LIMIT = 2_000_000_000
NTT_SIZES = (256, 512, 1024, 2048)
NTT_TILES = {
    "base": 256, "shared512": 512, "radix4": 512, "radix8": 512,
    **{f"r{r}-t{t}": t for r in (2, 4, 8, 16) for t in NTT_SIZES},
}


class Monitor:
    """Sample the dedicated browser tree with the macOS libproc counters."""
    def __init__(self, pid):
        self.lib = ct.CDLL("/usr/lib/libproc.dylib")
        self.pid = pid
        self.pids = {pid}
        self.scan = 0
        self.peak = [0, 0]
        self.idle = None
        self.count = 0

    def sample(self):
        now = time.monotonic()
        if now >= self.scan:
            self.scan = now + 0.25
            todo = [self.pid]
            self.pids = set()
            while todo:
                pid = todo.pop()
                if pid in self.pids:
                    continue
                self.pids.add(pid)
                children = (ct.c_int * 128)()
                self.lib.proc_listchildpids(pid, children, ct.sizeof(children))
                todo.extend(x for x in children if x > 0)
        current = [0, 0]
        for pid in self.pids:
            # rusage_info_v0 contains UUID followed by 10 64-bit values.
            info = (ct.c_uint64 * 12)()
            if self.lib.proc_pid_rusage(pid, 0, info) == 0:
                current[0] += info[9]  # ri_phys_footprint
                current[1] += info[8]  # ri_resident_size
        self.peak = [max(a, b) for a, b in zip(self.peak, current)]
        self.count += 1
        if max(self.peak) >= LIMIT - 60_000_000:
            raise RuntimeError(f"approaching memory ceiling: {self.peak}")
        return current


def launch(opts, params, guest_args, proof):
    key = secrets.token_hex(20)
    result = {}
    assets = {
        "/": (ASSETS / "index.html", "text/html"),
        "/guest.elf": (Path(guest_args[1]), "application/octet-stream"),
        "/io.txt": (Path(guest_args[3]), "text/plain"),
        "/rv.mjs": (WEB / "rv.mjs", "text/javascript"),
        "/rv.wasm": (WEB / "rv.wasm", "application/wasm"),
    }
    for path in ASSETS.glob("*.js"):
        assets["/" + path.name] = path, "text/javascript"
    for name in ("rv_sha256", "rv_tests", *(f"rv_ntt{t}" for t in NTT_SIZES)):
        assets[f"/shader/{name}.wgsl"] = BASE / f"build/batch-gpu/shader/{name}.wgsl", "text/plain"

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def headers_for(self, kind, size):
            self.send_response(200)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(size))
            self.send_header("Cache-Control", "no-store")
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            self.send_header("Cross-Origin-Resource-Policy", "same-origin")
            self.end_headers()

        def do_GET(self):
            if self.headers.get("Host") != host:
                return self.send_error(403)
            if self.path == "/config" and self.headers.get("X-Run") == key:
                raw = json.dumps(params).encode()
                self.headers_for("application/json", len(raw))
                self.wfile.write(raw)
            elif self.path in assets:
                path, kind = assets[self.path]
                if not path.is_file():
                    return self.send_error(404)
                self.headers_for(kind, path.stat().st_size)
                with path.open("rb") as file:
                    shutil.copyfileobj(file, self.wfile)
            else:
                self.send_error(404)

        def do_POST(self):
            if (self.headers.get("Host") != host or self.headers.get("Origin") != url
                    or self.headers.get("X-Run") != key):
                return self.send_error(403)
            length = int(self.headers.get("Content-Length", "-1"))
            if not 0 < length <= 4 << 20:
                return self.send_error(400)
            data = self.rfile.read(length)
            if self.path == "/proof" and not opts.probe and sink.tell()+length <= params["maxBytes"]:
                sink.write(data)
            elif self.path == "/event":
                event = json.loads(data)
                print(time.strftime("%T"), event, flush=True)
                if "running" in event or "ready" in event:
                    print("memory",monitor.sample(),"processes",len(monitor.pids),flush=True)
                if "ready" in event:
                    monitor.idle = monitor.sample()
                    if len(monitor.pids) < 2 or not all(monitor.idle):
                        raise RuntimeError("could not measure Chrome processes")
                if "final" in event or "error" in event:
                    result.update(event)
            else:
                return self.send_error(400)
            self.headers_for("text/plain", 2)
            self.wfile.write(b"ok")

    with http.server.HTTPServer(("127.0.0.1", 0), Handler) as server, \
            tempfile.TemporaryDirectory(dir=WEB, prefix="profile-") as temp, \
            proof.open("wb") as sink, (WEB / "chrome.log").open("w") as log:
        host = "127.0.0.1:" + str(server.server_port)
        url = "http://" + host
        cmd = [opts.chrome, "--user-data-dir=" + temp, "--no-first-run",
               "--no-default-browser-check", "--enable-gpu",
               "--disable-background-networking", "--renderer-process-limit=1"]
        if not opts.show:
            cmd.append("--headless")
        cmd.append(url + "/#" + key)
        start = time.monotonic()
        child = subprocess.Popen(cmd, stderr=log, stdout=log)
        monitor = Monitor(child.pid)
        server.timeout = 0.05
        try:
            while not result:
                if child.poll() is not None:
                    raise RuntimeError(f"Chrome exited early, see {log.name}")
                if time.monotonic()-start > opts.timeout:
                    raise TimeoutError("browser benchmark timed out")
                server.handle_request()
                monitor.sample()
            elapsed = time.monotonic()-start
        finally:
            child.terminate()
            try:
                child.wait(timeout=8)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
            print("Chrome peak footprint and RSS", monitor.peak, "samples", monitor.count, flush=True)
        if "error" in result:
            raise RuntimeError(result["error"])
        if not monitor.idle:
            raise RuntimeError("missing baseline")
        result.update(params, peakFootprint=monitor.peak[0], peakRSS=monitor.peak[1],
                      baseline=monitor.idle, samples=monitor.count, browserWall=elapsed)
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--chrome", default=CHROME)
    parser.add_argument("--show", action="store_true")
    parser.add_argument("--probe", action="store_true")
    parser.add_argument("--steps", type=int, default=10000000)
    parser.add_argument("--block", type=int, default=3444)
    parser.add_argument("--packing", type=int, default=131072)
    parser.add_argument("--limb", type=int, default=8)
    parser.add_argument("--range-limb", type=int, choices=(8, 13), default=8)
    parser.add_argument("--ntt", choices=NTT_TILES,
                        help="default: radix4 with 512-element tiles, base at packing 256")
    parser.add_argument("--label", help="append a label to the fixture, proof and result filenames")
    parser.add_argument("--workers", type=int, default=8)
    parser.add_argument("--timeout", type=int, default=7200)
    parser.add_argument("--repeat", action="store_true", help="keep a second run alongside the first")
    opt = parser.parse_args()
    expected_ntt = opt.ntt or ("base" if opt.packing == 256 else "radix4")
    if opt.packing < NTT_TILES[expected_ntt]:
        parser.error(f"the selected NTT requires --packing of at least {NTT_TILES[expected_ntt]}")
    if opt.label is not None and not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9-]*", opt.label):
        parser.error("--label must contain letters, digits or hyphens and start with a letter or digit")
    WEB.mkdir(parents=True, exist_ok=True)
    name = "probe" if opt.probe else f"loop-{opt.steps}-{opt.block}-{opt.packing}-{opt.limb}-{opt.workers}"
    if opt.range_limb != 8:
        name += f"-range{opt.range_limb}"
    if opt.repeat:
        name += "-repeat"
    if opt.label:
        name += "-" + opt.label
    args = ["--elf", str(WEB / (name + ".elf")), "--io", str(WEB / (name + ".txt")),
            "--steps", str(opt.steps)]
    subprocess.run([NATIVE, "fixture", *args], check=True)
    args += ["--block", str(opt.block), "--packing", str(opt.packing),
             "--limb", str(opt.limb), "--workers", str(opt.workers)]
    args.extend(["--range-limb", str(opt.range_limb)])
    layout = dict(item.split("=") for item in subprocess.check_output(
        [NATIVE, "describe", *args], text=True).split())
    params = dict(steps=opt.steps, block=opt.block, k=opt.packing, limb=opt.limb, workers=opt.workers,
                  rangeLimb=opt.range_limb, maxBytes=int(layout["fixed_bytes"])+2*192*19*32, probe=opt.probe)
    # Exercise the browser's own default when the user didn't specify a mode.
    if opt.ntt is not None:
        params["ntt"] = opt.ntt
    proof = WEB / (name + ".rv")
    if shutil.disk_usage(WEB).free < params["maxBytes"] + (2 << 30):
        raise RuntimeError("insufficient scratch disk")
    data = launch(opt, params, args, proof)
    if opt.probe:
        return
    gpu = data["gpu"]
    if (gpu["field"], gpu["cellBytes"], gpu["testRepetitions"]) != ("goldilocks", 8, 2):
        raise RuntimeError("browser used a different field or test count")
    # Each auxiliary tile is regenerated on-device for its commitment,
    # for the two tests together, and for openings.
    tiles = gpu["auxiliaryTiles"]
    if not tiles or tiles % 3 or gpu["calls"].get("invert"):
        raise RuntimeError("unexpected auxiliary generation or reciprocal readback")
    if gpu["timestamps"] and gpu["gpuPasses"].get("aux.prepare") != tiles:
        raise RuntimeError("missing auxiliary GPU timing")
    if gpu["ntt"] != expected_ntt:
        raise RuntimeError("browser used a different NTT")
    for field in ("queries", "fields", "triples", "base_rows", "aux_rows"):
        if int(data["metrics"][field]) != int(layout[field]):
            raise RuntimeError("circuit shape changed: " + field)
    if data["metrics"]["bytes"] != proof.stat().st_size or data["metrics"]["retired"] != opt.steps:
        raise RuntimeError("wrong proof size or workload")
    start = time.monotonic()
    verify = subprocess.check_output([NATIVE, "verify", *args, "--proof", proof], text=True)
    if "verified=1" not in verify:
        raise RuntimeError("native verifier did not confirm proof")
    data.update(verified=True, nativeVerifyWall=time.monotonic()-start)
    print(verify, flush=True)
    (WEB / (name + ".json")).write_text(json.dumps(data, indent=2)+"\n")


if __name__ == "__main__":
    main()
