# Goldilocks proving time and proof size

**Native WebGPU now defaults to radix-8 with 2,048-element tiles for K ≥ 2,048. Chrome keeps radix-4 with 512-element tiles for K ≥ 512.** Radix-8 with 2,048-element tiles led both native rounds. There was no repeatable Chrome winner. At K = 512 or 1,024 native also uses radix-4 with 512-element tiles. Both use `base` at K = 256.

To reproduce the native control, pass `--backend webgpu --ntt radix4`. The [explicit mode](rv-protocol.md) for the new native default is `--ntt r8-t2048`. The older `--ntt radix8` alias still selects 512-element tiles.

## 10 million instructions

Each A/B column is one complete proof. Each mean covers both rounds with the order reversed. Throughput divides 20 million instructions by total proving time. The table compares three native and four browser finalists from a 16-configuration sweep. It excludes the separate native GPU timestamp runs.

| Backend | Radix / tile | A s | B s | Mean s | Instructions/s | Change in mean time vs 4/512 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Native | 4 / 512 | 30.190 | 24.902 | 27.546 | 363,032 | reference |
| Native | 16 / 512 | 25.944 | 24.038 | 24.991 | 400,144 | −9.27% |
| Native | **8 / 2,048** | 23.654 | 22.949 | **23.302** | **429,154** | **−15.41%** |
| Chrome | 4 / 512 | 38.761 | 37.739 | 38.250 | 261,439 | reference |
| Chrome | 2 / 256 | 38.152 | 38.202 | 38.177 | 261,940 | −0.19% |
| Chrome | 8 / 2,048 | 38.311 | 38.492 | 38.401 | 260,409 | +0.40% |
| Chrome | 16 / 256 | 38.834 | 38.016 | 38.425 | 260,249 | +0.46% |

Native 8/2,048 saved 6.54 s in A and 1.95 s in B. That is a 21.6% and 7.8% time reduction, respectively. The large gap between native control runs makes the exact gain uncertain. The [earlier 4/512 measurements](rv-goldilocks.md) of 20.39 and 22.56 s were faster than either new control, so comparisons across sessions can be misleading.

A [follow-up native control](rv-goldilocks-control.csv) ran three more proofs in sequence using the same host code. The original 4/512 NTT shader from `eb327a5` took **22.22 s**. The new 8/2,048 took **20.92 s** and the generalized 4/512 took **21.44 s**. The new candidate used 5.8% less time than the original shader and 2.4% less than the current 4/512 implementation in this check. This run supports the ranking but also shows why the 15.4% two-round reduction should not be treated as a reliable prediction. The order and single machine limit generalization.

Chrome's best mean (2/256) beat 4/512 by 73 ms. The default won their second comparison by 463 ms. The four Chrome means span 0.248 s while the two default runs differ by 1.022 s. Including pruned openings, the fastest average GPU transform time was 15.837 s with 16/256, compared with 16.128 s for 4/512 and 16.828 s for 2/256. The CPU replay window and overlapping device work make transform time a poor predictor of end-to-end browser time here.

## Measurement

The workload is one execution of the RV32IM vector-sum/XOR loop on an Apple M4 Max. Native Dawn and headless Chrome 159 both used Metal. The 10,000,000 retired instructions occupy 2,523 blocks with 3,964 slots each. There are 1,172 inactive slots. Both backends used eight CPU workers, 13-bit range limbs, 8-bit logic limbs, K = 131,072 and N = 524,288. Replay windows held eight blocks natively and three in Chrome. The prover regenerated witness rows on each pass. Each proof used fresh randomness, two LogUp challenges and two repetitions of all three tests. The [protocol guide](rv-protocol.md) describes the statement and proof format.

Times are elapsed seconds summed over the base commitment, the LogUp commitment, the tests and the openings. The first pass includes engine initialization. The last includes serialization. The [run data](rv-goldilocks-profile.csv) give guest setup, initial emulation, command or browser wall time and separate verification time. Browser startup is outside the four proving passes. Native command wall time also covers an in-process self-check. The Chrome wall clock ends when the browser reports completion. Every result required a separate successful run of the CPU verifier.

Peak memory stayed below 2,000,000,000 bytes. The main and diagnostic runs reached 939,623,576 bytes of footprint and 646,742,016 bytes of RSS on native, and 1,404,944,128 and 1,570,324,480 bytes respectively in Chrome. Native peaks come from macOS `/usr/bin/time -l`. Browser measurements sample a dedicated Chrome process tree roughly every 50 ms and refresh the process list every 250 ms. Both runners stop near 1.94 GB. The counters overlap and samples can miss brief peaks. The independent verifier and Python runner are outside this budget. The peak explicit GPU buffers in Chrome were 288,884,992 bytes.

## What takes time

The [operation data](rv-goldilocks-profile-ops.csv) show elapsed time on the submitting thread and GPU timestamp intervals separately. These two views overlap. **Only the submitting thread columns sum to the proving time.** In the next table, each row is the mean of two full runs. Wait measures time blocked on the next block in program order. Background workers also run during other operations. Packing covers allocation, copying, rearranging the triples and private padding. Device calls include uploads, dispatch preparation, submission, queue waits, mapping and readback. Chrome also crosses a worker boundary.

| Backend and configuration | Pass | Wait s | Base packing s | LogUp packing s | Device calls s | Remaining s | Wall s |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Native 4/512 | Base | 0.006 | 0.356 | — | 5.464 | 0.498 | 6.324 |
| | LogUp | 0.007 | — | 1.006 | 5.613 | 0.213 | 6.839 |
| | Tests | 0.010 | 0.651 | 1.346 | 6.487 | 0.141 | 8.636 |
| | Openings | 0.014 | 0.386 | 0.907 | 4.348 | 0.093 | 5.748 |
| Native 8/2,048 | Base | 0.006 | 0.357 | — | 3.558 | 0.505 | 4.425 |
| | LogUp | 0.007 | — | 0.944 | 4.674 | 0.175 | 5.800 |
| | Tests | 0.009 | 0.488 | 1.042 | 6.076 | 0.110 | 7.725 |
| | Openings | 0.010 | 0.356 | 0.841 | 4.062 | 0.082 | 5.351 |
| Chrome 4/512 | Base | 4.894 | 0.436 | — | 3.002 | 0.705 | 9.037 |
| | LogUp | 5.188 | — | 1.108 | 2.990 | 0.155 | 9.442 |
| | Tests | 4.567 | 0.472 | 1.334 | 3.135 | 0.073 | 9.581 |
| | Openings | 2.758 | 0.428 | 1.169 | 5.662 | 0.171 | 10.189 |

The remaining column includes initialization, job and transcript hashing, the top tree, work scheduling, allocations outside packing, and proof output. The CSV breaks out four more operations. At 4/512 native and Chrome respectively spent 0.283 / 0.425 s building and merging block histograms, 0.018 / 0.033 s generating masks, 0.105 / 0.037 s preparing coefficients and 0.064 / 0.103 s writing the proof, including collecting the authentication hashes. Native encodes the reusable coefficients on the CPU. Chrome encodes them on the GPU.

Preprocessing and initial emulation took 0.012 and 0.053 s natively, 0.022 and 0.072 s in Chrome at 4/512. The separate CPU verification averaged 0.468 s for native proofs and 0.477 s for browser proofs.

### GPU operations

Chrome records device timestamps as part of its normal benchmark. The native driver normally combines related kernels in a pass. Setting `LIGERO_RV_TIMESTAMPS=1` separates those passes and reads timestamp queries on queue drains. Native GPU times below come from **separate diagnostic proofs**, excluded from the rankings. They measure work between pass boundaries and omit copies, host work and idle time between passes. GPU timestamp resolution and synchronization overhead limit precision. A GPU subtotal can exceed the time spent in the host calls that queued it.

| Timed operation | Native 4/512 s | Native 8/2,048 s | Chrome 4/512 s |
| --- | ---: | ---: | ---: |
| Base witness NTT | 1.871 | 1.557 | 2.301 |
| LogUp witness NTT | 2.218 | 2.092 | 2.589 |
| Test witness NTT | 4.088 | 4.098 | 5.051 |
| Test coefficient NTT | CPU | CPU | 0.006 |
| Opening NTT prefix | 2.879 | 3.139 | 5.391 |
| Pruned opening steps | 0.476 | 0.309 | 0.791 |
| Both sets of leaf hashes | 1.325 | 1.208 | 1.602 |
| SHA-256 pair reductions | 2.347 | 2.140 | 2.864 |
| Prepare signed LogUp reciprocals, all passes | 0.466 | 0.457 | 0.608 |
| Two code, linear and quadratic tests together | 1.688 | 1.707 | 1.830 |
| **All timestamped compute** | **17.358** | **16.708** | **23.032** |
| **Of which transforms, including pruning** | **11.532** | **11.195** | **16.128** |

All six tests consume the same encoded tile in one fused kernel. Separate per-test durations cannot be inferred from this measurement. CPU construction of the top Merkle tree is outside GPU hash timings. The two native diagnostic proofs took 22.35 and 21.44 s. Both were faster than their corresponding earlier runs. The native timestamp difference in transforms is only 0.337 s (2.9%). Hash timings also changed despite unchanged hashing code. The 15.4% wall-time advantage in the two ranking rounds is therefore too large to attribute solely to reducing dispatches.

### Bottlenecks and next experiments

- **Native.** At 8/2,048, the tests take 7.73 s, about one third of proving. In the separate profile their witness transforms take 4.10 s, larger than the 1.71 s for all six tests themselves. Across passes, transforms use 67% of timestamped compute. Benchmark better use of the existing buffers for batched base and auxiliary tile uploads before expanding the working set. The larger tile reduced the pruned tail by 0.17 s but increased the opening prefix by 0.26 s. Tune opening and full transforms separately if pursuing more kernel work.
- **Chrome.** At 4/512 the submitting thread spends 17.41 s waiting for replayed blocks (45.5% of proving), compared with 0.04 s natively. Another 4.95 s goes into packing base and auxiliary rows. Measure parallel row packing directly into bounded reusable slots, and test a fourth replay slot with the same memory guard. Wait time can overlap queued GPU kernels, so removing all visible waits would save less than their sum.
- **Traffic and size.** Chrome uploads 87.39 GB cumulatively and downloads 101.36 MB. The 5,049 opening tiles use 1,262 readbacks. Test reducing communication between Wasm and the GPU worker within the existing upload window. Retaining all encoded witness rows would require over 116 GB. For shorter proofs, sampled LogUp rows and the six full test vectors dominate. Changing transform scheduling cannot shrink either.

## How the configurations differ

The tile size sets the local transform length. Goldilocks uses 8 bytes per field, so 256, 512, 1,024 and 2,048 elements require 2, 4, 8 and 16 KiB of shared memory. The tiles use 128, 256, 256 and 256 lanes respectively. Each lane does one, one, two or four butterflies before each synchronization. The local stages are binary. Radix controls **global stage fusion**. At most one, two, three or four binary stages run in one global dispatch for radix 2, 4, 8 or 16. Any short final group uses a smaller radix. Global passes always use two elements per lane.

For openings, compute the inverse transform and a forward prefix through max(tile, 512), then keep only paths to the 192 sampled columns. Larger tiles shorten that pruned tail and do more full-width local work. A 256-element tile uses one extra forward pass to reach 512 before pruning. This keeps the first compact result inside the existing input buffer. The tile also changes workgroup size at 256, so the sweep compares complete operating configurations. It cannot isolate a pure shared-memory effect.

| Radix / tile | Full dispatches | Opening prefix | Pruned passes | Total opening dispatches |
| --- | ---: | ---: | ---: | ---: |
| 2 / 256 | 22 | 12 | 10 | 22 |
| 4 / 512 | 11 | 6 | 10 | 16 |
| 8 / 2,048 | 7 | 4 | 8 | 12 |
| 16 / 512 | 7 | 4 | 10 | 14 |
| 16 / 256 | 9 | 6 | 10 | 16 |

### Screening all 16 combinations

Each cell is the mean proving time in seconds for **792,800 instructions** (200 blocks) over two runs. Packing and block size match the larger job. The first round shuffled the configurations with seed 3964 and ran native followed by Chrome. The second reversed both orders. We checked each file's header and size, the public layout, the dispatch plan and both memory counters. These short proofs include fixed startup and test-vector costs. Use this grid to select candidates for longer runs. [All 64 screening runs](rv-goldilocks-screen.csv) include both raw timings and measured peaks.

| Backend | Radix | 256 | 512 | 1,024 | 2,048 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Native | 2 | 2.221 | 2.177 | 2.097 | 2.112 |
| Native | 4 | 2.141 | 2.028 | 2.030 | 1.989 |
| Native | 8 | 2.047 | 2.012 | 1.999 | **1.958** |
| Native | 16 | 2.033 | 1.962 | 1.973 | 1.969 |
| Chrome | 2 | **3.610** | 3.739 | 3.693 | 3.801 |
| Chrome | 4 | 3.761 | 3.648 | 3.664 | 3.687 |
| Chrome | 8 | 3.718 | 3.647 | 3.659 | 3.665 |
| Chrome | 16 | 3.649 | 3.754 | 3.643 | 3.745 |

Native advanced the two lowest means. Chrome advanced the lowest wall time (2/256), lowest combined transform time (16/256, 1.221 s), and native's leading candidate (8/2,048). Both used the previous shared 4/512 default as a control. We reversed each backend's order for the second full run.

## Proof length at 10M instructions

The first native 4/512 proof measured **67,942,288 bytes**. Each test vector has 524,288 eight-byte field elements. Each opened row contributes 192 × 8 = 1,536 bytes. The base and auxiliary Merkle trees share the sampled positions. Each required 2,045 sibling hashes in this example.

| Component | Count | Bytes |
| --- | ---: | ---: |
| Magic / format and K | 2 words | 16 |
| SHA-256 roots | 2 | 64 |
| Code tests | 2 vectors | 8,388,608 |
| Linear tests | 2 vectors | 8,388,608 |
| Quadratic tests | 2 vectors | 8,388,608 |
| Base authentication | 2,045 hashes | 65,440 |
| LogUp authentication | 2,045 hashes | 65,440 |
| Ordinary wires | 5,046 rows | 7,750,656 |
| Multiplication triples | 7,569 rows | 11,625,984 |
| Base endpoint | 1 row | 1,536 |
| Table multiplicities | 1 row | 1,536 |
| Test masks | 6 rows | 9,216 |
| LogUp triples | 15,138 rows | 23,251,968 |
| LogUp endpoint | 3 rows | 4,608 |
| **Total** | **27,764 sampled rows plus vectors, paths and header** | **67,942,288** |

There are 130,880 data positions per row. For each block, 261,629 wires take two rows, 118,922 products take three rows, and 110,994 queries × two compressions take six rows. The 12,623 base rows include the histogram, six masks and one endpoint. The 15,141 auxiliary rows include three endpoint rows. This gives 19,388,928 bytes of base openings and 23,256,576 bytes of auxiliary openings. The two sets of three test vectors use 25,165,824 bytes. The header adds 80 bytes.

The exact total is **67,811,408 + 64H bytes**, where H is the number of distinct siblings per tree. The independent verifier derives H from each transcript. The [component export](rv-goldilocks-profile-bytes.csv) reconstructs the row counts from the public job, checks the fixed byte count and infers H from each verified file. NTT scheduling does not alter the format or fixed size. All length variation here comes from different sampled Merkle paths. Across the 19 full proofs, including controls and diagnostic runs, H ranged from 1,990 to 2,046 and the file lengths ranged from 67,938,768 to 67,942,352 bytes.

## Reproduction

Use the [build prerequisites](rv-goldilocks.md#validation-and-reproduction) for the two Release builds, Emscripten and Chrome on macOS. Run from the root of this worktree, one command at a time.

```sh
export EM_CACHE="$PWD/build/rv-web/cache"
cmake --build build/batch-gpu --parallel 4
cmake --build build/batch --parallel 4
bash browser/build.sh
ctest --test-dir build/batch --output-on-failure
ctest --test-dir build/batch-gpu --output-on-failure
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-a --steps 792800 --grid forward
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-b --steps 792800 --grid reverse --backend chrome native
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-native-a --backend native --ntt r4-t512 r16-t512 r8-t2048
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-chrome-a --backend chrome --ntt r16-t256 r4-t512 r2-t256 r8-t2048
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-native-b --backend native --ntt r8-t2048 r16-t512 r4-t512
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-chrome-b --backend chrome --ntt r8-t2048 r2-t256 r4-t512 r16-t256
LIGERO_RV_TIMESTAMPS=1 /usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-profile --backend native --ntt r4-t512 r8-t2048
python3 -B benchmarks/rv_ntt_profile.py --summary-only --out docs/rv-goldilocks-screen build/rv-ntt/tune-a-792800 build/rv-ntt/tune-b-792800
python3 -B benchmarks/rv_ntt_profile.py --out docs/rv-goldilocks-profile \
  build/rv-ntt/tune-native-a-10m build/rv-ntt/tune-chrome-a-10m \
  build/rv-ntt/tune-native-b-10m build/rv-ntt/tune-chrome-b-10m build/rv-ntt/tune-profile-10m
```

The 64 screening runs predate the finer controller timers. The 14 full comparison proofs, two native diagnostic proofs and three controls all include them. All **83 benchmark proofs** passed fresh CPU verification. The highest sampled memory value across all groups was Chrome RSS of 1,570,324,480 bytes.

To reproduce the optional historical control without changing the active shaders, use a second native Release build at `build/rv-control` with the [same Dawn configuration](instance-batching.md#webgpu-proving). This is equivalent to relinking the native driver with an isolated shader directory, as in the measured run. Only the 512-element NTT shader comes from the previous revision.

```sh
PYTHONPATH=benchmarks /usr/bin/caffeinate -i python3 -B - <<'PY'
from pathlib import Path
import subprocess, sys
import rv_ntt

def old(name):
    return subprocess.check_output(["git", "show", "eb327a5:shader/" + name], text=True)

shader = old("batch_ntt.wgsl.in")
shader = shader.replace("@NTT_FIELD@", old("rv_goldilocks.wgsl") + "\nalias bigint = Gold;")
shader = shader.replace("@BATCH_NTT_THREADS@", "256")
shader = shader.replace("@NTT_BUTTERFLIES@", old("rv_butterflies.wgsl"))
shader = shader.replace("@RV_NTT_RADIX@", old("rv_radix.wgsl"))
Path("build/rv-control/shader/rv_ntt512.wgsl").write_text(shader)
rv_ntt.GPU = "build/rv-control/riscv_batch"
sys.argv = ["rv_ntt", "--label", "tune-original", "--backend", "native", "--ntt", "radix4", "r8-t2048"]
rv_ntt.main()
PY
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label tune-current --backend native --ntt r4-t512
python3 -B benchmarks/rv_ntt_profile.py --summary-only --out docs/rv-goldilocks-control \
  build/rv-ntt/tune-original-10m build/rv-ntt/tune-current-10m
```

Both the CPU (25/25) and hardware (32/32) suites passed. Metal comparisons exercise all 16 configurations against CPU results, including pruned openings and fused tests. Selected variants also produced byte-identical CPU and Metal proofs under fixed test-only randomness. The full benchmark used the real random generator. These are functional and performance checks. The research protocol and masking still need independent review.
