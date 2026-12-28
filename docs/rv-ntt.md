# NTT variants on 10 million RV32IM instructions

> Historical BN254 results. Use commit `a583649` to reproduce these commands. See the [Goldilocks measurements](rv-goldilocks.md) for this branch.

**Radix-4 was fastest on both backends.** The four proving passes took 261.89 seconds on native Dawn and 307.43 seconds in headless Chrome 159. The native baseline took 356.10 seconds on the final build. Radix-4 saved 94.21 seconds (26.5%) and reached 38,184 instructions/s. The Chrome baseline varied substantially. Use the browser measurements as observations on this machine.

All 14 full proofs and 26 short proofs passed a fresh CPU-only verifier. See the [full results](rv-ntt.csv) and [short kernel comparisons](rv-ntt-preflight.csv). Each row records a separate proof. The [earlier profile](rv-10m-profile.md) describes the lookup layout. At that BN254 revision, native WebGPU and Chrome both defaulted to `radix4` with 512-element tiles. See the [Goldilocks profile](rv-goldilocks-profile.md) for current defaults. Packing 256 automatically uses the original kernel. Pass `--ntt base` to reproduce that kernel at any packing size.

## What changed

The [shared shader](../shader/batch_ntt.wgsl.in) now builds with 128 or 256 threads per workgroup. Each thread handles two BN254 field elements. The 512-element tile takes 16 KiB of workgroup memory, twice the original. No additional witness or codeword buffers are required. The baseline and edit-distance prover keep the original tile.

The [fused shaders](../shader/rv_radix.wgsl) use the same 512-element tile to gather four strips of 128 consecutive columns or eight strips of 64. Each strip is separated from the next by the smallest butterfly distance in the dispatch. Threads exchange intermediate values at workgroup barriers. One load and one store per element cover two binary butterfly rounds for radix-4 or three for radix-8. The last forward round writes directly to the output. The final group uses a lower radix if fewer stages remain.

| Mode | Local tile | Global inverse dispatches | Global forward dispatches | Local dispatches | Full encoding | Prefix for openings |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `base` | 256 | 9 | 11 | 2 | 22 | 12 |
| `shared512` | 512 | 8 | 10 | 2 | 20 | 10 |
| `radix4` | 512 | 4 | 5 | 2 | 11 | 6 |
| `radix8` | 512 | 3 | 4 | 2 | 9 | 5 |

Counts are per full encoding of a tile of rows at K = 131,072. Each opening prefix ends at the same 512-point forward transform. The pruned kernels then evaluate the 192 selected columns. The [native plan](../src/rv_gpu.cpp) and [Chrome plan](../browser/rv-gpu.js) use the same grouping. The new modes require K ≥ 512. The verifier and public statement are unchanged.

The initial implementation kept four or eight field elements per invocation. In the ten-block Chrome checks that took 3.00 and 2.82 seconds of timestamped NTT work. Sharing intermediate results across threads and writing the last forward stage directly reduced those figures to 0.80 and 1.01 seconds on the final build. The 10M radix-4 and radix-8 comparisons use this cooperative implementation. Register occupancy and spills were not directly measured.

## Native Dawn

| Mode | Base s | LogUp s | Tests s | Openings s | Four passes s | Instructions/s | Footprint GB | RSS GB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| base | 75.33 | 52.88 | 151.33 | 76.56 | 356.10 | 28,082 | 1.207 | 0.720 |
| shared512 | 74.40 | 51.67 | 147.98 | 76.38 | 350.42 | 28,537 | 1.242 | 0.769 |
| radix4 | 49.88 | 37.36 | 111.44 | 63.22 | 261.89 | 38,184 | 1.247 | 0.777 |
| radix8 | 63.71 | 46.11 | 130.10 | 63.06 | 302.98 | 33,005 | 1.240 | 0.625 |

At radix-4 the base commitment saved 25.46 seconds, the auxiliary commitment 15.53 seconds, tests 39.89 seconds and openings 13.34 seconds. Radix-8 used fewer dispatches but its commitments and tests took longer. The opening times of the two fused variants were within 0.2 seconds. Across the preliminary and final native comparisons, using a larger tile alone changed direction. It took 388.66 versus 361.10 seconds in the preliminary pair and 350.42 versus 356.10 seconds in the final pair.

## Chrome WebGPU

| Mode | Base s | LogUp s | Tests s | Openings s | Four passes s | NTT GPU s | Footprint GB | RSS GB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| base (repeat) | 111.61 | 77.90 | 236.55 | 119.86 | 545.92 | 374.72 | 1.553 | 1.399 |
| shared512 | 79.28 | 62.23 | 169.11 | 92.17 | 402.79 | 281.49 | 1.622 | 1.470 |
| radix4 | 54.34 | 46.68 | 125.73 | 80.69 | 307.43 | 185.38 | 1.351 | 1.421 |
| radix8 | 74.96 | 56.57 | 300.11 | 102.39 | 534.02 | 344.74 | 1.646 | 1.352 |
| radix8 (repeat) | 86.36 | 66.72 | 193.26 | 99.90 | 446.23 | 284.89 | 1.611 | 1.497 |

The first four rows here use the final build, replacing its interrupted baseline with an uninterrupted rerun. A separate row records a second radix-8 run. The NTT GPU column sums timestamped commitment, coefficient, witness, opening and pruned transform kernels. Durations overlap with host work. Never add GPU time to the proving total.

In Chrome, radix-4 took 31.3% less time than the preliminary baseline and 43.7% less than the replacement baseline. These percentages describe individual trials. At the same 512-element tile size, the radix-4 NTT time fell from 281.49 to 185.38 seconds, a 34.1% reduction. The unchanged test-product kernel took 29.73 and 30.60 seconds respectively. That comparison is less sensitive to differences in system load.

Chrome's two radix-8 runs varied by 87.79 seconds. Even the unchanged test-product kernel varied from 65.57 to 41.84 seconds. The corresponding NTT totals were 344.74 and 284.89 seconds. These measurements cannot isolate how much variation came from GPU scheduling, clock frequency or other host activity.

The earlier unchanged baseline took 447.24 seconds with 313.23 seconds of NTT kernels. The interrupted final-build baseline still verified, but its clock check detected 3,717.70 seconds of suspended or otherwise unaccounted calendar time. Its four active passes took 522.15 seconds. The preliminary 512-element proof also had a gap between progress reports and took 417.86 active seconds. The CSV preserves both observations. The other final-build clock checks were within 0.01 seconds. The short trials and full runs were sequential, with one full radix-4 measurement per backend.

## Workload and measurement

All full runs used the same vector-sum/XOR loop ELF and public I/O, Apple M4 Max with Metal, eight CPU workers, 13-bit ranges, 8-bit XOR, K = 131,072, 3,964 slots per block and 2,523 blocks. Exactly 10,000,000 instructions retired, with 1,172 padding slots. Each proof had 2,400,401,113 logical field cells, 280,038,440 LogUp slots, 12,620 base rows and 7,572 auxiliary rows. The proof was approximately 174.52 MB in every mode. Randomly sampled columns affect sibling counts.

The four-pass total spans initialization of the proof engine, both commitments, tests, openings and serialization. It excludes initial statement construction, emulation, and verification. The CSV also records the full native command time including its built-in check or Chrome launch through result delivery. The separate CPU verifier runs afterward. The same bounded replay and GPU buffer budgets apply to each variant. Native replay allows four blocks in flight, Chrome three.

Across all 10M proofs, the highest native footprint was 1,246,758,208 bytes and the highest native RSS was 776,929,280 bytes. The Chrome process tree reached a sampled footprint of 1,652,747,904 bytes and RSS of 1,497,251,840 bytes. The largest explicit browser GPU buffer allocation total was 317,196,160 bytes. The maximum sampled RSS across the shorter proofs was 1,651,769,344 bytes.

The 2 GB budget is decimal. Native footprint and maximum RSS come from macOS `/usr/bin/time -l`. The monitor samples the dedicated Chrome process tree approximately every 50 ms and on progress events, refreshing the process list every 250 ms. A guard on each backend stops the run when either sampled counter reaches 1.94 GB. Browser samples can miss brief peaks, and shared pages can appear in multiple processes' RSS. Footprint, RSS, the WebAssembly heap and explicit GPU buffers overlap. The Python launcher and fresh verifier are outside the prover measurements.

## Reproduction

Use the [build prerequisites](rv-10m-profile.md#reproduce). From the worktree root, run the following on the Apple Silicon benchmark machine. The temporary idle-sleep assertion lasts for the command. Results, logs and proof files are under `build/rv-ntt` and `build/rv-web`.

```sh
cmake --build build/batch --parallel 4
cmake --build build/batch-gpu --parallel 4
bash browser/build.sh
ctest --test-dir build/batch --output-on-failure
ctest --test-dir build/batch-gpu --output-on-failure
python3 -B benchmarks/rv_ntt.py --label final --smoke
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label final
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label repeat --backend chrome --ntt base
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --label repeat8 --backend chrome --ntt radix8
```

The [benchmark driver](../benchmarks/rv_ntt.py) supports selecting one or more modes and backends. Use a new label to preserve previous measurements. Each completed run has a JSON summary, and each invocation writes a CSV. The published CSV also includes preliminary runs labeled `ntt-10m`. The [GPU tests](../tests/rv_gpu.cpp) check complete small codewords, column hashes at full size, pruned and full openings, mixed radices and dispatch counts. The [replay test](../tests/rv_replay.cpp) compares fixed-seed proofs byte-for-byte against CPU output for all modes. Production benchmark runs use fresh randomness.

This remains a research prover with public I/O. The tests establish functional interoperability for the measured jobs. Independent review of the protocol and privacy properties remains outstanding.
