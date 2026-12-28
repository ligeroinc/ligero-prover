# Goldilocks RV32IM on native WebGPU and Chrome

The [RV prover and CPU verifier](rv-protocol.md) use the Goldilocks prime 2⁶⁴ − 2³² + 1. Each proof has **two code tests, two linear tests and two quadratic tests**. It also uses two independent LogUp compressions. The edit-distance prover retains BN254. RV proofs from the two fields have different transcript domains and encodings.

See the [Goldilocks NTT sweep and operation profile](rv-goldilocks-profile.md) for newer timings, proof components and the [current backend defaults](rv-protocol.md). The measurements below used the earlier shared radix-4/512 default.

## 10 million instructions

The benchmark ran the same public vector-sum/XOR loop on an Apple M4 Max using native Dawn on Metal and headless Chrome 159 on Metal. Both used eight CPU workers, K = 131,072, 3,964 slots per block, 13-bit range limbs, 8-bit logic limbs and 512-element radix-4 NTTs. The [packing search](rv-goldilocks-packing-range13.csv) selected this layout for the smallest fixed proof size across the supported 13-bit grid. Tests ran sequentially, first native then Chrome and then in reverse order. Every proof passed a fresh CPU verifier.

| Backend | Four proving passes, s | Aggregate instructions/s | Earlier BN254 s | Speedup | Peak footprint GB | Peak RSS GB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Native | 20.39, 22.56 | 465,675 | 261.89 | 12.20× | 0.934 | 0.595 |
| Chrome | 38.71, 40.92 | 251,159 | 307.43 | 7.72× | 1.350 | 1.554 |

Throughput divides 20 million retired instructions by the combined proving time of both final runs. Proving includes engine initialization, both commitments, tests, sampled openings and serialization. It excludes guest setup, emulation, browser startup and verification. The [raw measurements](rv-goldilocks.csv) also include wall times and fresh verification times. The comparison uses one [historical radix-4 baseline](rv-ntt.csv) per backend. The field, proof layout, inversion path and synchronization all changed together. A two-run comparison on one machine gives limited evidence about performance on other systems.

| Final run | Base s | LogUp s | Tests s | Openings s | Fresh verification s | Proof bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Native first | 4.25 | 4.80 | 6.15 | 5.19 | 0.47 | 67,940,816 |
| Chrome second | 9.17 | 9.55 | 9.53 | 10.47 | 0.51 | 67,941,904 |
| Chrome first | 8.98 | 10.79 | 10.30 | 10.84 | 0.52 | 67,941,072 |
| Native second | 4.73 | 5.27 | 7.02 | 5.55 | 0.51 | 67,942,288 |

Proofs were about 61% smaller than the previous 174.52 MB. Each instruction slot uses 66 ordinary wires, 30 multiplication triples and 28 logical lookups. The two challenges require 56 auxiliary triples, giving **324 eight-byte witness elements per slot**. The trace has 2,523 blocks with 1,172 inactive slots. Including endpoints, block overhead and the shared histogram, there are 3,240,516,433 logical field elements and 280,038,440 logical queries. Six masks are included in the 12,623 base rows. There are 15,141 auxiliary rows. The fixed proof length is 67,811,408 bytes before Merkle siblings.

## Where time went

- [Field arithmetic](../include/zkp/rv/field.hpp) folds 128-bit products using 2⁶⁴ ≡ 2³² − 1 and 2⁹⁶ ≡ −1. WebAssembly uses four partial 64-bit multiplies. [WGSL](../shader/rv_goldilocks.wgsl) uses pairs of 32-bit words with vectorized 16-bit partial products. All backends share canonical eight-byte cells.
- The inverse transform folds normalization into the coset shift. Shift factors are already in bit-reversed order. A 512-element tile consumes 4 KiB of shared memory. Radix-4 uses 11 dispatches per full encoding and a six-dispatch prefix for pruned openings.
- [WebGPU](../shader/rv_tests.wgsl.in) computes signed lookup reciprocals in stripes of 32 positions directly in each message before encoding. Each trial has independent coefficients. Two workgroups along the dispatch Y dimension process both sets of tests over a shared encoded tile. Chrome uploaded 87.39 GB and read back 101.36 MB cumulatively, including proofs and test vectors, with no intermediate reciprocal downloads. The earlier Chrome run moved 281.89 GB up and 27.93 GB down.
- The two preliminary 10M runs labelled `gold-fused-10m` read back every opening tile separately. Openings took 13.98 s native and 18.12 s in Chrome. Batching the 5,049 gathers into 1,262 reads reduced the waiting time. Both final Chrome runs used the same batch count.
- The final Chrome runs recorded 16.59 s and 13.46 s in transform kernels out of 23.57 s and 19.98 s of timestamped GPU compute. Host work, staging, queue waits and GPU work overlap. The kernel timings cannot be added to wall time.

The prover regenerates witness rows in each pass. The replay windows were eight blocks natively and three in Chrome. For these runs the peak explicit Chrome GPU buffer total was 288,884,816 bytes. Native peaks come from macOS `/usr/bin/time -l`. Chrome counters sample a dedicated browser process tree approximately every 50 ms, refreshing the process list every 250 ms. Both runners stop at 1.94 GB sampled footprint or RSS. The counters overlap and Chrome samples can miss brief peaks. All measured values stayed below the decimal 2 GB budget. The separate CPU verifier and Python controller are outside the prover measurements.

## Validation and reproduction

Use the [native build instructions](instance-batching.md#build-and-run), [Dawn configuration](instance-batching.md#webgpu-proving) and [browser dependencies](rv-10m-profile.md#reproduce). On macOS, point EM_CACHE at a writable Emscripten cache when necessary. Run from the worktree root with both Release builds configured.

```sh
cmake --build build/batch --parallel 4
cmake --build build/batch-gpu --parallel 4
bash browser/build.sh
ctest --test-dir build/batch --output-on-failure
ctest --test-dir build/batch-gpu --output-on-failure
python3 -B benchmarks/rv_sweep.py --range-limb 13 --plan
python3 -B benchmarks/rv_ntt.py --label gold --smoke
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label gold --ntt radix4
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label gold-repeat --backend chrome native --ntt radix4
```

The final CPU suite passed 25/25 and the Metal suite passed 32/32. Native and WebAssembly field and transform outputs agreed for 23,092 values. All four NTT variants passed 39,640-instruction proofs on both WebGPU backends. Chrome also verified the K = 256 fallback and a partial final block at K = 8,192. Fixed test randomness yields byte-identical native CPU and Metal proofs. Production runs use fresh randomness. The [lookup tests](../tests/rv_logup.cpp) cover both lookup repetitions, disabled queries, noncanonical field encodings and mutations in each of the six test vectors.

These checks establish functional agreement on the exercised inputs. The protocol and masking require independent review. Two repetitions alone do not establish 128-bit security.
