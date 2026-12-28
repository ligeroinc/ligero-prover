# WebGPU profile for 10 million RV32IM instructions

> Historical BN254 results. Use commit `a583649` to reproduce these commands. See the [Goldilocks measurements](rv-goldilocks.md) for this branch.

The same vector-sum/XOR loop ran to completion on an Apple M4 Max with Metal, eight CPU workers and K = 131,072. All seven 10M proofs use identical ELF bytes, public input and expected output. Each was checked in a separate CPU-only verifier process. All runs were sequential. There is one observation per native configuration and two per Chrome configuration. Results are specific to this program, step bound and hardware.

## Where time goes

| Backend and range width | Base s | LogUp s | Tests s | Openings s | Four passes s | Instructions/s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Original Dawn 8-bit | 111.38 | 85.29 | 181.84 | 100.59 | 479.11 | 20,872 |
| Updated Dawn 8-bit | 83.27 | 60.13 | 172.92 | 89.26 | 405.58 | 24,656 |
| **Updated Dawn 13-bit** | **74.94** | **51.88** | **150.56** | **76.04** | **353.42** | **28,295** |
| Chrome 8-bit, first | 87.53 | 71.78 | 187.35 | 104.50 | 451.16 | 22,165 |
| Chrome 13-bit, first | 98.10 | 136.14 | 213.73 | 191.97 | 639.93 | 15,627 |
| Chrome 13-bit, repeat | 75.03 | 58.85 | 157.75 | 87.79 | 379.43 | 26,355 |
| Chrome 8-bit, repeat | 86.41 | 70.05 | 181.55 | 102.75 | 440.76 | 22,688 |

The four-pass total compares the same operations. The first commitment includes backend initialization and mask generation. The second includes the LogUp challenge, reciprocal generation and an additional commitment. Tests replay both row sets and evaluate the code, linear and quadratic identities together. Openings replay them again, perform compact transforms for the sampled columns and stream the serialized proof. The combined test kernel cannot assign separate times to the three identities.

The fastest configuration was **native Dawn with 13-bit ranges**. It saved 125.68 seconds across the four passes, a 26.2% reduction from the original. At the same 8-bit layout, implementation changes saved 73.52 seconds, including 53.27 seconds in the commitments. The wider layout then saved another 52.16 seconds. The test pass remains the largest single stage at 42.6% of the fastest run. Its opening pass still takes 21.5%.

Both 13-bit Chrome runs used less GPU compute than either 8-bit run. Their elapsed times varied substantially. In the first comparison, the wider layout took 41.8% longer. In the reverse-order comparison, it took 13.9% less time. Two runs per width do not establish a reliable browser speedup.

The [original Dawn measurement](rv-results.csv) used CPU digest reduction. The [updated 8-bit run](rv-results-device.csv) keeps the same layout and adds GPU digest reduction, cheaper signed copies for Boolean lookup enables and smaller CPU scratch allocations. The [13-bit native run](rv-results-range13.csv) adds wider range checks and repacking. Both Chrome runs use GPU digest reduction and retain the transformed public template per family. Comparisons of 8-bit and 13-bit ranges on the updated code measure the change in range width and block size together. The native and browser code use different schedulers, shader dispatches and queue limits. These results do not isolate the overhead of a browser.

## Field elements and lookups per instruction

The block circuit has a fixed cost for every slot, even if a particular instruction leaves a port unused. Each multiplication and each LogUp query occupies three aligned field elements. The latter are a compressed denominator, a signed reciprocal and a signed enable. These are counts of logical **witness cells**, excluding public coefficients and intermediate arithmetic operations.

| Per instruction slot | Default 8-bit ranges | 13-bit ranges |
| --- | ---: | ---: |
| Ordinary wires | 76 | 66 |
| 30 multiplication triples | 90 | 90 |
| Base field elements | 166 | 156 |
| Auxiliary field elements | 114 | 84 |
| **Total field elements** | **280** | **240** |
| Timestamp gap lookups, four lanes | 16 | 8 |
| 32-bit result and 30-bit next PC | 8 | 6 |
| Aligned RAM word index | 1 | 1 |
| XOR table, one lookup per byte | 4 | 4 |
| Program ROM | 1 | 1 |
| Signed history events, four consume/produce pairs | 8 | 8 |
| **Total LogUp slots** | **38** | **28** |

The timestamp bound uses 26 bits at 10M steps. The default splits a gap into 8 + 8 + 8 + 2 bits. The new layout uses 13 + 13. The high limbs of the result and PC use exact 6- and 4-bit tables. XOR still uses 8-bit operands. This saves ten wires and ten query triples per slot while increasing the shared histogram by 8,204 cells. Both widths and the block size are public. The default preserves the original verifier input format.

| Full proof | Default | Wider ranges |
| --- | ---: | ---: |
| Block size × blocks | 3,444 × 2,904 | 3,964 × 2,523 |
| Padding slots | 1,376 | 1,172 |
| Shared multiplicity cells | 65,877 | 74,081 |
| Logical field elements | 2,800,503,386 | 2,400,401,113 |
| Logical field elements / retired instruction | 280.05034 | 240.04011 |
| Allocated queries | 380,058,674 | 280,038,440 |
| Allocated / retired instruction | 38.00587 | 28.00384 |
| Enabled queries including endpoints and padding | 350,047,642 | 250,029,040 |
| Enabled / retired instruction | 35.00476 | 25.00290 |
| Base rows including three masks | 14,525 | 12,620 |
| Auxiliary rows | 8,715 | 7,572 |
| Physical message cells / retired instruction, excluding masks | 304.57201 | 264.62126 |

Each block adds 17 fields including two boundary queries. Each run adds 2,861 fields including 578 endpoint queries. The [counting tool](../benchmarks/rv_counts.cpp) checks the public shape and counts the accesses in a single streaming emulation. There are 24,999,988 live register and RAM accesses, hence 49,999,976 enabled history events before endpoints. Disabled events retain their allocated triples. A padding slot still queries the inactive ROM entry.

Each block uses two ordinary rows, three product rows and three auxiliary rows. Each row has 130,880 usable positions plus 192 private random positions. The physical counts include this tail and alignment slack. At 32 bytes per element the default messages alone would occupy 97.46 GB. One complete 4× encoding including masks would occupy 389.90 GB, or 338.77 GB with wider ranges. Only bounded tiles are materialized.

## Chrome GPU profile

These per-kernel figures use the first 10M run for each width. The repeat measurements follow the table.

| Timestamped compute | Chrome 8-bit s | Share | Chrome 13-bit s | Share |
| --- | ---: | ---: | ---: | ---: |
| Commitment transforms | 120.73 | 33.6% | 105.27 | 33.9% |
| Test transforms including coefficients | 122.92 | 34.2% | 103.93 | 33.5% |
| Opening transforms including pruned stages | 66.27 | 18.4% | 58.30 | 18.8% |
| Code, linear and quadratic products | 33.48 | 9.3% | 28.11 | 9.1% |
| Inversion products and reciprocal kernels | 9.29 | 2.6% | 8.56 | 2.8% |
| Witness and pair SHA-256 | 6.85 | 1.9% | 5.94 | 1.9% |
| **Total GPU compute** | **359.53** | | **310.12** | |

Number-theoretic transforms (NTTs) occupy 309.92 and 267.50 seconds respectively, about **86%** of the recorded compute time in both runs. The repeated witness transforms dominate. Coefficient transforms took just 0.08 and 0.09 seconds. Both layouts needed six coefficient transforms across all families.

The [browser backend](../browser/rv-gpu.js) uses WebGPU timestamp queries. Each entry sums the recorded durations of compute passes. The denominator for shares is the sum of these durations. It excludes staging copies, CPU work, pipeline creation and queue gaps. The asynchronous call durations in the [profile data](rv-10m-profile.json) can include earlier queued work. In particular, the inversion call waits for earlier tiles and includes the CPU stripe inversion. Adding these times to kernel time would double count work.

| Cumulative browser traffic and elapsed times | 8-bit | 13-bit |
| --- | ---: | ---: |
| GPU uploads, GB | 330.14 | 281.89 |
| GPU downloads, GB | 37.85 | 27.93 |
| Of which stripe products and reciprocals, GB | 37.63 | 27.72 |
| GPU submissions | 55,211 | 47,972 |
| CPU stripe inversion round trips, s | 7.21 | 28.69 |
| Opening gather calls including waits, s | 81.34 | 107.86 |
| Proof POST requests, total s | 0.26 | 0.70 |

Each inversion covers one block or the endpoint family. For Q queries, the worker reads back Q reciprocals and ⌈Q/32⌉ stripe products, all 32 bytes each, three times. This accounts for over 99% of the downloaded payload. The counters measure cumulative WebGPU API payload, excluding timestamps and device-to-device copies. They describe neither peak memory nor actual bus traffic on unified memory.

In the first pair, the 13-bit browser run spent 49.41 fewer seconds in timestamped kernels while taking 188.78 more seconds overall. Even the time for a CPU stripe inversion round trip per product rose from 0.20 to 1.09 microseconds. The extra time falls outside the measured GPU compute passes. The counters include synchronization, scheduling and copies and cannot identify a single cause. A longer end-to-end browser run matters for deployment even when the kernels get faster.

In the reverse-order trials, GPU compute took 306.70 seconds with 13-bit ranges and 351.38 seconds with 8-bit ranges. The NTT shares were 86.2% and 86.3%. Within the 13-bit pair the time for the CPU stripe inversion round trips fell from 28.69 to 5.15 seconds, and the gather calls fell from 107.86 to 69.72 seconds. The transferred bytes were identical. Those differences account for only part of the run-to-run variation. The remaining overhead warrants a CPU and worker scheduling trace before making a latency forecast.

I also ran four [short controls](rv-chrome-control.csv) in separate Chrome profiles, ordered 8, 13, 13, 8. All four verified. At 300,000 instructions the 8-bit runs took 15.719 and 15.674 seconds. The 13-bit runs took 13.822 and 13.826 seconds. The shorter bound needs 21-bit timestamp gaps, so these controls have a different per-slot layout. They serve as a check on timing variability and cannot predict the 10M timings.

## Where to optimize next

The [subsequent NTT benchmark](rv-ntt.md) implements and measures the first item on both backends.

1. **Reduce repeated transforms.** Benchmark fusing adjacent global butterfly stages of the [BN254 NTT](../shader/batch_ntt.wgsl.in) on the same tile. The existing kernel already fuses 256-point local work. Measure dispatch count and the full test and opening passes, since additional registers or workgroup memory could reduce throughput.
2. **Keep the reciprocal tile on the GPU.** Today each of three passes maps the stripe products for a CPU batch inverse, then maps the entire reciprocal array. Write the signed auxiliary rows directly into a reusable device tile with the existing selectors and padding. Keep the much smaller stripe round trip initially. Verify the sampled columns and masks against CPU generation. This removes the bulk readback and avoids uploading the same reciprocals again.
3. **Overlap replay and uploads within a byte budget.** Try a second 16 MiB input buffer while retaining one 64 MiB encoding buffer. Use completion fences before reusing each buffer, monitor the complete process tree, and revert if staging allocations consume the margin. Keep coefficients resident and regenerate witness rows. The transcript derives challenges after the commitments and selects columns after the tests, requiring separate passes.

The implementation already folds hashes on the GPU using at most 13 digest arrays per 8,192-tile chunk. At the original layout, the old native implementation read back 8,715 arrays of 16 MiB each, or 146.21 GB cumulatively. The updated implementation needs two arrays totaling 33.55 MB for this workload. The CPU builds the top Merkle trees. This traffic calculation is independent of the GPU time spent executing SHA-256.

## Measurement and memory

| Configuration | Wall s | Fresh CPU verification s | Proof bytes | Peak footprint bytes | Max RSS bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Original Dawn 8-bit | 480.591 | 1.352 | 193,247,120 | 1,391,969,744 | 1,004,978,176 |
| Updated Dawn 8-bit | 407.066 | 1.354 | 193,248,656 | 1,248,003,368 | 786,432,000 |
| Updated Dawn 13-bit | 354.822 | 1.259 | 174,520,400 | 1,244,972,352 | 770,752,512 |
| Chrome 8-bit, first | 451.650 | 1.434 | 193,246,992 | 1,619,439,232 | 1,503,674,368 |
| Chrome 13-bit, first | 640.990 | 1.444 | 174,522,512 | 1,525,476,776 | 1,373,224,960 |
| Chrome 13-bit, repeat | 380.001 | 1.334 | 174,520,848 | 1,380,089,864 | 1,413,038,080 |
| Chrome 8-bit, repeat | 441.355 | 1.438 | 193,246,800 | 1,605,791,192 | 1,481,818,112 |

The native command includes its own self-check (1.24–1.33 s). The Chrome clock runs from launch to receipt of the final result, excluding shutdown. Inside Chrome, proving including initial setup and emulation took 451.259, 640.036, 379.530 and 440.856 seconds in the order shown. The separate verifier runs afterward in all cases. The native verifier column uses its internal timer, while the Chrome verifier column includes starting the CPU process. The four-pass table above excludes initial program layout, emulation and all verification.

The four 10M Chrome runs used 8,924, 12,455, 7,423 and 8,626 memory samples respectively. All peaked at 317,196,160 explicit GPU buffer bytes, with at most 12 simultaneous digest buffers.

Native peak footprint and maximum RSS come from macOS `/usr/bin/time -l`. Browser values are the highest concurrently summed footprint and RSS of the dedicated Chrome process tree sampled using `libproc`. The harness checks on HTTP events and approximately every 50 ms while waiting, refreshes the child list every 250 ms and aborts at a reported 1.94 GB. The Python harness and subsequent standalone verifier are outside the browser measurements. Sampling can miss short spikes and RSS can count shared pages multiple times. Footprint and RSS overlap. Do not add them, the WebAssembly heap or the explicit GPU buffers together.

Headless Chrome 159 used a separate temporary profile, a cross-origin isolated page, a pthread-enabled WebAssembly prover and a dedicated WebGPU worker. The browser reported Apple Metal 3. It streamed the proof to a token-authenticated loopback sink in 2 MiB chunks. The CPU runner prepared the public fixture and checked the resulting file. The browser handled emulation, proving and serialization. Its fixed WebAssembly memory is 704 MiB, its explicit device buffer limit is 340 MiB, and three replay blocks can be in flight. The native runs use five replay blocks for 8-bit ranges and four for 13-bit ranges. The measurements are observations for this workload under a decimal 2 GB target. They provide no hard bound on other workloads or browser versions.

## Reproduce

Use the [native build prerequisites](instance-batching.md#build-and-run) and [Dawn configuration](instance-batching.md#webgpu-proving) on Apple Silicon. This benchmark also needs Chrome with hardware WebGPU and timestamp queries, Emscripten, Python 3, Perl, make, curl and Boost headers. The browser build checks the SHA-256 of the pinned OpenSSL source and builds only the required objects inside the ignored build directory. Set `BOOST_INCLUDE` to the parent of the Boost headers when needed.

```sh
cmake --build build/batch --parallel 5
cmake --build build/batch-gpu --parallel 5
ctest --test-dir build/batch --output-on-failure
ctest --test-dir build/batch-gpu --output-on-failure
bash browser/build.sh
build/batch/rv_counts --steps 10000000 --packing 131072 --limb 8 --block 3444
build/batch/rv_counts --steps 10000000 --packing 131072 --limb 8 --block 3964 --range-limb 13
python3 -B benchmarks/rv_browser.py --ntt base --steps 10000000 --packing 131072 --limb 8 --workers 8 --block 3444
python3 -B benchmarks/rv_sweep.py --ntt base --label device --cases 10m --backends webgpu
python3 -B benchmarks/rv_sweep.py --ntt base --range-limb 13 --plan --cases 10m --backends webgpu
python3 -B benchmarks/rv_browser.py --ntt base --steps 10000000 --packing 131072 --limb 8 --workers 8 --block 3964 --range-limb 13
python3 -B benchmarks/rv_browser.py --ntt base --steps 10000000 --packing 131072 --limb 8 --workers 8 --block 3964 --range-limb 13 --repeat
python3 -B benchmarks/rv_browser.py --ntt base --steps 10000000 --packing 131072 --limb 8 --workers 8 --block 3444 --repeat
python3 -B benchmarks/rv_profile.py --control --repeats
```

The [packing sweep](rv-packing-range13.csv) minimizes fixed proof bytes over the supported grid, breaking ties by allocated slots. Sampled Merkle sibling counts vary slightly with proof randomness. The native runner appends to its CSV. The profile script checks the last 10M WebGPU row in each updated native CSV against fresh browser results, proof sizes and the two public layouts. Preserve the original CSV to compare against the historical native baseline. A new native 8-bit run uses the updated hash path. Browser logs, temporary proofs and generated assets remain under `build/rv-web`.

The prover is a research implementation for the [bounded public-I/O machine](rv-machine.md). These are functional checks and measurements. The [protocol](rv-protocol.md) and its privacy properties still require independent review.
