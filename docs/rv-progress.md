# RISC-V implementation log

## 2026-12-28 — Baseline

The worktree on `feature/instance-batching-v1` contains the earlier uncommitted edit-distance implementation. Both existing Release builds completed with `cmake --build build/batch --parallel 5` and `cmake --build build/batch-gpu --parallel 5`. The CPU suite passed 4/4 using `ctest --test-dir build/batch --output-on-failure`. The hardware suite passed 9/9 using `ctest --test-dir build/batch-gpu --output-on-failure` on the M4 Max.

The RISC-V path will have a separate command, proof format and transcript. Keep measured peak footprint and maximum RSS separately below 2,000,000,000 bytes. Treat protocol composition and privacy as research assumptions requiring review.

## Phase 1 — 2026-12-28

Added the compact field and codec, sparse circuit, two-root transcript, LogUp, masked rows and streaming proof format under `include/zkp/rv` and `src/rv_{field,circuit,protocol}.cpp`. `cmake --build build/batch --parallel 5` succeeded. `ctest --test-dir build/batch -R rv_logup -V` passed 3/3 including a separate CPU verifier. Five blocks with repeated entries, disabled slots, two tables and an uneven tail gave 160 query slots, 1,288 unpadded fields, 320 products, 24 base rows including masks, 15 auxiliary rows, 359,312 bytes and 9.77 ms (61.1 µs/slot, K=256, four workers). Proof length varies with Merkle siblings. Fresh false proofs with missing counts, unknown tuples, wrong reciprocals or nonzero disabled inverses were rejected, as were changed headers, roots, tests, siblings, openings, noncanonical fields, truncation and trailing bytes.

`ctest --test-dir build/batch -R '^rv_' --output-on-failure` also passed the four initial field, machine, ISA and trace unit tests. Hardware kernel tests independently passed on Metal. Next integrate a full program proof and exercise the verifier with just public data.

## Phase 2 — 2026-12-28

The loader, decoder, emulator, fixture and public ROM lookup live in `src/rv_machine.cpp`, `src/rv_trace.cpp` and `src/riscv_batch.cpp`. The rebuilt CPU suite `ctest --test-dir build/batch -R '^rv_' --output-on-failure` passed 12/12. Machine tests cover independently assembled vectors, straight-line execution, malformed ELF, invalid encodings, fetch and step traps and the exact loop up to 10M instructions. The loop test ran `riscv_batch fixture --elf loop.elf --io loop.txt --steps 35` and separate `prove` and `verify` processes with those arguments plus `--block 16 --packing 1024 --limb 4 --proof loop.rv` from build/batch. It retired 35 instructions in 48 slots with 2,024 lookup slots. A repeat generated a 641,552-byte proof, verified in 6.35 ms. The verifier rebuilds the ROM from ELF without executing the guest. Next validate instruction equations and history faults.

## Phase 3 — 2026-12-28

`src/rv_isa.cpp` implements the instruction equations using a fixed shape specialized to the public ELF. `ctest --test-dir build/batch -R '^rv_(isa|coverage|loop|trace|adversarial|replay)' -V` passed 9/9. The 128-retirement proof (1,457,744 bytes) includes arithmetic, shifts, jumps, all 12 branch outcomes and subword accesses. Its independent CPU verifier passed. See [instruction coverage](rv-machine.md). Tests include signed/unsigned boundaries, overflow, 512 randomized draws, same-layout captures on different inputs and the 35-step native vector result. The synthetic ISA-only loop slot uses 46 wires, 27 products and 17 lookups with 4-bit logic or 34 wires, 27 products and 13 lookups with 8-bit logic. Fresh proofs with bad selector, ADDI output, next PC or restarted padding failed verification. Next check history-specific cases.

## Phase 4 — 2026-12-28

[Trace implementation](../src/rv_trace.cpp) and [event model](rv-trace.md) enforce register and RAM history with four timestamp lanes, run isolation and explicit initialization/finalization of 288 keys. The same 9/9 suite includes `rv_trace`, `rv_adversarial` and `rv_loop_verify`. Aliasing, x0, repeated reads and a store followed by a load in another block passed. The separate CPU loop verifier accepted the full proof. The 16 freshly proved invalid witnesses included stale RAM, forged untouched initialization, lost and duplicated reads, wrong prior/terminal time, wrong output and mixed history. All were rejected. Next confirm repeatability under parallel execution.

## Phase 5 — 2026-12-28

`rv_trace`, `rv_replay`, `rv_replay_verify` and `rv_adversarial` in the preceding CTest command passed. A 3-run 15-block odd workload used an eight-block window. One and eight CPU workers produced byte-identical 1,199,760-byte proofs under test-only fixed randomness. Fresh padding changed the proof and also verified. Reordered, omitted, duplicated and relabeled blocks and a broken halt handoff were rejected. Checkpoint subsampling was exercised on 100,000 tiny runs. The same fixed proof matched Metal in `ctest -R '^rv_replay' -V` from build/batch-gpu, followed by `../batch/rv_replay_test verify replay.rv`. Next test larger K and the process memory budget.

## Phase 6 preflight — 2026-12-28

`python3 -B benchmarks/rv_sweep.py --plan` models both commitments, the per-run endpoint family, the table, masks and proof header at all block sizes 1–4096, both logic widths and power-of-two K from 256 to 131072. [Search results](rv-packing.csv) retain the requested grid and the best block per width and packing. Each winner and the original 8-bit grid were cross-checked against the compiled layout. At 10M, K=131072 and 3444-slot blocks yield 193,118,288 bytes before authentication paths. The hardware supports 64 MiB per encoded tile containing a complete XYZ triple up to this K. The M4 Max preflight using a 40,000-step guest and `--packing 131072 --block 3438 --backend webgpu` verified in a separate CPU process. It peaked at 1,328,842,072 footprint and 902,791,168 RSS. CPU tests passed 20/20. Next measure selected shapes using the benchmark driver and keep failed attempts separate.

## Phase 6 — 2026-12-28

The native backend in `src/rv_gpu.cpp` and `shader/rv_tests.wgsl.in` covers encoding, hashing, batched inverses, all three tests and pruned openings. `ctest -R '^rv_(gpu|replay)' --output-on-failure` from build/batch-gpu passed 3/3 at packings through 131072. Fixed private test randomness matched both roots, all test rows, siblings and samples byte for byte (15 blocks, window 8). The test also verified in a CPU-only process. `python3 -B benchmarks/rv_sweep.py --cases 100k x100 x200 x500` passed all eight full prove/self-check/serialize commands and each fresh CPU verification. At 100,000 instructions the CPU took 9.119 s and Metal took 4.382 s. Across the eight runs peak footprint was at most 930,235,472 bytes and maximum RSS at most 478,625,792 bytes. The independent batches use the same 64-retirement loop ELF and different public inputs. See [measurement CSV](rv-results.csv). No over-budget attempts. Next run both long cases and the final regressions.

## Phase 7 validation — 2026-12-28

Release builds succeeded. `ctest --test-dir build/batch --output-on-failure` passed 20/20, and `ctest --test-dir build/batch-gpu --output-on-failure` passed 26/26 on native Apple M4 Max Metal with macOS 27.0.1. This includes the edit-distance paths and [RV32IM coverage matrix](rv-machine.md), all 47 retiring operations, EBREAK trap and failed-retirement constraint, shared arithmetic, team transforms, replay parity and invalid-witness rejection. The remaining command is `python3 -B benchmarks/rv_sweep.py --cases 1m 10m`. Preflight found more than 350 GB free for a maximum projected individual proof below 194 MB. Each completed measurement appends to the local CSV.

The 1,000,000-instruction eight-worker CPU command completed in 103.032 s with a 52,421,328-byte proof. Fresh CPU verification passed in 0.398 s. Footprint was 485,901,152 bytes and RSS 497,680,384 bytes. The sequential driver continues automatically to Metal, then 10M on both backends.

The 1M Metal run took 45.450 s and produced 52,420,752 bytes, with 984,089,728 bytes footprint, 593,231,872 bytes RSS and 0.401 s fresh verification. The same driver started the 10M CPU proof at 00:31:12 EST on 2026-12-28, with the Metal proof queued after it. Each log under `build/rv-measure` receives the measurements at process exit.

The eight-worker 10M CPU proof took 1,289.652 s, with 850,691,176 bytes peak footprint and 865,304,576 bytes maximum RSS. The 193,246,992-byte file verified independently in 1.344 s. The 10M Metal command started at 00:52:43 EST with the same ELF and parameters. Remaining tasks are the final process and independent verification results, report validation and working-tree audit.

## Phase 7 completed — 2026-12-28

The final command `python3 -B benchmarks/rv_sweep.py --cases 1m 10m` completed successfully. At 10 million instructions, Metal took 480.591 s (20,808 retired instructions/s), 2.68× faster than the CPU baseline. The 193,247,120-byte Metal proof verified independently in 1.352 s. This workload had the largest measured footprint, 1,391,969,744 bytes, and maximum RSS, 1,004,978,176 bytes. Both are below the 2,000,000,000-byte limit. No measured case exceeded the budget or remained unverified.

`python3 -B benchmarks/rv_report.py` validated all 12 rows against the shapes, local proof lengths, verifier logs and identical independent-batch ELF files. See the [report](rv-benchmarks.md) and [CSV with exact commands](rv-results.csv). The [quick start](rv-protocol.md) was run separately with three 35-instruction runs, 15 blocks and native WebGPU. The resulting 1,199,888-byte file verified using the CPU-only executable. The worktree and untracked files were inspected. `git diff --check` passed. No files were staged, committed or published.

This completes the functional research scope in the [documented execution environment](rv-machine.md). Performance is one observation per case. Soundness, Fiat–Shamir composition and masking require independent review before any production use.

## WebGPU profile and browser follow-up — 2026-12-28

Added a streaming Chrome WebGPU prover, a shape and event counter, device-side binary digest reduction, and independent 8- or 13-bit range decomposition. The original public input format remains the default. Both configured Release builds passed CTest, 25/25 CPU and 31/31 with hardware. Rebuilt the browser module and verified 35- and 39,640-instruction proofs with the CPU-only binary.

See the [profile and exact commands](rv-10m-profile.md), [raw Chrome counters](rv-10m-profile.json), [native comparison](rv-results-device.csv), [13-bit measurement](rv-results-range13.csv) and [shorter controls](rv-chrome-control.csv). All four complete Chrome 10M proofs, two new native 10M proofs and four 300,000-step controls passed independent CPU verification. Peak measurements stayed below 2,000,000,000 bytes. Browser values are sampled. The two wider Chrome runs differed by 260.5 seconds despite similar device times. Further work should measure the host and worker waits, optimize transforms and keep auxiliary reciprocals in device memory.

## NTT fusion comparison — 2026-12-28

The [NTT comparison](rv-ntt.md) covers 256- and 512-element tiles, cooperative radix-4 and radix-8, [14 verified 10M runs](rv-ntt.csv) and [26 shorter proofs](rv-ntt-preflight.csv). The Release suites passed 25/25 CPU and 31/31 hardware tests. End-to-end checks used the same serialized proof format and a fresh CPU verifier. A final pass reverified all 14 full proofs against the same ELF and public inputs. Radix-4 was fastest on both backends. The BN254 implementation adopted 512-element radix-4 on both backends for K ≥ 512. Packing 256 automatically uses the original kernel, which remains available at any packing via `--ntt base`. One Chrome baseline had a clock gap and was repeated. All measurements are retained in the CSV.

After the default changed, 25/25 CPU and 32/32 hardware tests passed, including a native CLI regression check. Without `--ntt`, native Dawn and Chrome each used radix-4 for 39,640 instructions at K = 131,072 with 3,964 slots per block and 13-bit range checks. Both reported 11 dispatches per full transform and six before pruning. Both proofs passed fresh CPU verification. Chrome also verified the automatic K = 256 fallback and an explicit `--ntt base` override at K = 512.

## Goldilocks RV32IM

The [Goldilocks benchmark](rv-goldilocks.md) covers the eight-byte CPU, WebAssembly and WGSL arithmetic, two independent test repetitions and two LogUp compressions. Native and Chrome proofs verified for all four NTT modes. The final suites passed 25/25 CPU and 32/32 hardware tests. The 10M workloads used GPU-side reciprocals and bounded opening readbacks. The [raw records](rv-goldilocks.csv) include two earlier full proofs with single-tile readbacks, four final full proofs and eight short comparisons. The existing BN254 edit-distance checks passed.

The [Goldilocks NTT sweep](rv-goldilocks-profile.md) tested 16 configurations. Native WebGPU adopted `r8-t2048` for K ≥ 2,048. Chrome retained `radix4` for K ≥ 512. Both backends use `radix4` for K = 512 or 1,024 and `base` for K = 256.

After the change, both [10M default checks](rv-goldilocks-defaults.csv) passed fresh CPU verification with no `--ntt` override at K = 131,072. Native used seven full dispatches and four before pruning. Chrome used eleven and six. The four passes took 20.18 s native and 38.35 s in Chrome. Peak measured footprint and RSS stayed below 2 GB. The CPU suite passed 25/25 and the Metal suite passed 32/32, including the native CLI selection and CPU proof equality checks. To repeat these checks, use the [Release builds](rv-goldilocks-profile.md#reproduction) and run the following commands.

```sh
/usr/bin/caffeinate -i python3 -B benchmarks/rv_ntt.py --defaults --label gold-defaults
python3 -B benchmarks/rv_ntt_profile.py --summary-only --out docs/rv-goldilocks-defaults build/rv-ntt/gold-defaults-10m
```
