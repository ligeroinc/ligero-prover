# RV32IM CPU and WebGPU benchmarks

> Historical BN254 results. Use commit `a583649` to reproduce these commands. See the [Goldilocks measurements](rv-goldilocks.md) for this branch.

The [10M WebGPU follow-up](rv-10m-profile.md) breaks down the circuit, compares native Dawn with Chrome, and measures the updated prover. The original benchmark results below are preserved.

One serialized proof per workload and backend. All twelve proofs passed a separate CPU-only verifier. Each prover used eight CPU workers. The independent batches use one identical 64-instruction ELF and an ordered list of distinct input words.

## Full command

| Retired instructions | CPU s | Metal s | CPU / Metal | CPU insn/s | Metal insn/s | CPU proof bytes | Metal proof bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100,000 | 9.119 | 4.382 | 2.08× | 10,966 | 22,818 | 16,744,080 | 16,744,528 |
| 1,000,000 | 103.032 | 45.450 | 2.27× | 9,706 | 22,002 | 52,421,328 | 52,420,752 |
| 10,000,000 | 1,289.652 | 480.591 | 2.68× | 7,754 | 20,808 | 193,246,992 | 193,247,120 |
| 100 × 64 | 2.452 | 2.137 | 1.15× | 2,610 | 2,995 | 9,037,136 | 9,038,992 |
| 200 × 64 | 4.779 | 4.091 | 1.17× | 2,678 | 3,129 | 16,410,512 | 16,410,448 |
| 500 × 64 | 24.119 | 12.348 | 1.95× | 1,327 | 2,592 | 37,044,048 | 37,044,304 |

## Process memory and verification

The largest peak footprint was **1,391,969,744 bytes**. The largest maximum RSS was **1,004,978,176 bytes**. Each is below the decimal 2,000,000,000-byte ceiling. These overlapping macOS counters are reported separately. They include device setup, emulation, proof serialization and the built-in CPU check. The additional verifier runs afterward.

| Workload | Backend | Peak footprint bytes | Max RSS bytes | Self-check s | Fresh verification s |
| --- | --- | ---: | ---: | ---: | ---: |
| 100,000 | cpu | 467,436,384 | 477,609,984 | 0.203 | 0.222 |
| 100,000 | webgpu | 930,235,472 | 478,625,792 | 0.209 | 0.224 |
| 1,000,000 | cpu | 485,901,152 | 497,680,384 | 0.386 | 0.398 |
| 1,000,000 | webgpu | 984,089,728 | 593,231,872 | 0.387 | 0.401 |
| 10,000,000 | cpu | 850,691,176 | 865,304,576 | 1.320 | 1.344 |
| 10,000,000 | webgpu | 1,391,969,744 | 1,004,978,176 | 1.328 | 1.352 |
| 100 × 64 | cpu | 36,700,688 | 47,104,000 | 0.055 | 0.058 |
| 100 × 64 | webgpu | 401,310,440 | 65,617,920 | 0.056 | 0.058 |
| 200 × 64 | cpu | 38,666,768 | 49,070,080 | 0.095 | 0.096 |
| 200 × 64 | webgpu | 408,453,888 | 70,795,264 | 0.095 | 0.097 |
| 500 × 64 | cpu | 58,753,552 | 69,156,864 | 0.224 | 0.225 |
| 500 × 64 | webgpu | 445,645,592 | 102,940,672 | 0.229 | 0.229 |

## Proving passes

Preprocessing and emulation are in milliseconds. The four passes are in seconds. Preprocessing includes ELF validation and layout construction. Emulation prepares checkpoints. Base includes engine setup. Auxiliary includes reciprocal generation. Tests include reusable coefficient transforms. Opening includes sampling, witness regeneration and proof output.

| Workload | Backend | Preprocess ms | Emulate ms | Base s | Auxiliary s | Tests s | Open s |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 100,000 | cpu | 15.048 | 0.486 | 1.727 | 1.203 | 3.999 | 1.907 |
| 100,000 | webgpu | 15.459 | 0.526 | 0.841 | 0.652 | 1.532 | 0.879 |
| 1,000,000 | cpu | 8.687 | 4.800 | 18.957 | 13.869 | 41.524 | 28.217 |
| 1,000,000 | webgpu | 9.608 | 5.413 | 9.504 | 8.638 | 16.745 | 10.078 |
| 10,000,000 | cpu | 17.018 | 50.340 | 230.535 | 152.234 | 458.619 | 446.801 |
| 10,000,000 | webgpu | 18.212 | 50.715 | 111.379 | 85.293 | 181.839 | 100.595 |
| 100 × 64 | cpu | 0.426 | 0.080 | 0.419 | 0.444 | 0.963 | 0.508 |
| 100 × 64 | webgpu | 0.440 | 0.097 | 0.297 | 0.508 | 0.612 | 0.592 |
| 200 × 64 | cpu | 0.430 | 0.091 | 0.817 | 0.884 | 1.918 | 1.002 |
| 200 × 64 | webgpu | 0.455 | 0.113 | 0.528 | 1.008 | 1.206 | 1.182 |
| 500 × 64 | cpu | 0.467 | 0.164 | 4.266 | 4.558 | 10.021 | 4.986 |
| 500 × 64 | webgpu | 0.518 | 0.171 | 1.644 | 3.138 | 3.978 | 3.284 |

## Selected layouts

Both backends used the same public shape. The counts include endpoint records and any inactive slots. Lookups count auxiliary triples including signed history events. Products include those triples. Linear counts include both tuple-binding equations per lookup and public bindings.

| Workload | Padding | Slots/block | K | Logic bits | Base rows | Aux rows | Lookups | Products | Linear equations |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100,000 | 6 | 3,226 | 16,384 | 8 | 1,032 | 654 | 3,400,844 | 6,401,086 | 16,003,071 |
| 1,000,000 | 65 | 1,815 | 65,536 | 8 | 2,761 | 1,656 | 34,003,890 | 64,006,942 | 160,019,271 |
| 10,000,000 | 1,376 | 3,444 | 131,072 | 8 | 14,525 | 8,715 | 380,058,674 | 680,105,762 | 1,680,270,628 |
| 100 × 64 | 0 | 64 | 4,096 | 4 | 604 | 600 | 275,600 | 467,700 | 1,195,800 |
| 200 × 64 | 0 | 64 | 4,096 | 4 | 1,204 | 1,200 | 551,200 | 935,400 | 2,391,600 |
| 500 × 64 | 0 | 64 | 8,192 | 4 | 2,504 | 3,000 | 1,378,000 | 2,338,500 | 5,979,000 |

The [packing search](rv-packing.csv) minimizes the fixed header, test vectors and sampled fields. It considers 4- and 8-bit lookup limbs, every block length from 1 to 4,096 and every power of two from 256 to 131,072. This maximum K keeps a complete set of three encoded rows within a 64 MiB dispatch. Ties prefer fewer allocated slots. Proof size has priority over speed. Randomness changes the number of shared Merkle siblings slightly. The CSV includes an authentication upper bound, the best block per K and logic width, and the starting grid where the template fits.

The search derives counts per slot from the compiled one- and two-slot layouts for these even-length guests. A nondividing block adds the extra bound check to the shared shape. Each winner and the initial 8-bit grid are cross-checked against the actual compiled shape. Each proof uses one histogram, one set of aggregate masks and two roots for the entire batch.

## Method and reproduction

Apple M4 Max, macOS 27.0.1 (26A434), Apple Clang 21.0.0, arm64, C++20 Release with -O3 and NDEBUG, native Dawn 2dbf4a96 on Metal. The [raw CSV](rv-results.csv) includes all timings in seconds, field and constraint counts, replay window, checkpoint and template sizes, preflight disk availability, and the exact prove and verify commands. Both CPU and GPU commands were run sequentially using fresh randomness. Wall time covers command launch through exit, including self-verification. The separate verification time covers verifier preprocessing and checking. There is one observation per backend and workload. Speedups describe this machine and run and carry no estimate of run-to-run variation.

The [protocol guide](rv-protocol.md) explains the build, workload and trust assumptions. The [coverage matrix](rv-machine.md#coverage-matrix) lists the tested instruction variants. The vector guest initializes a counter, loops over load, addition, XOR, store, pointer increment and wrap, decrement and branch, then retires the required number of NOPs and ECALL. The independent workloads have seven loop iterations per run. The native fixture computes the expected output from the input word and RAM image.

Run from the worktree root after building both configurations. The measurement script appends to the CSV, keeps per-case proof files under the ignored build directory and checks both memory counters. The report uses the latest successful pair for each workload.

~~~sh
python3 -B benchmarks/rv_sweep.py --plan
python3 -B benchmarks/rv_sweep.py --ntt base --cases 100k x100 x200 x500
python3 -B benchmarks/rv_sweep.py --ntt base --cases 1m 10m
python3 -B benchmarks/rv_report.py
~~~

These are measurements of the bounded public-I/O research implementation. No resource-limited attempt occurred in this benchmark series. The measurements do not establish security, privacy or a memory bound for unmeasured programs, configurations or driver versions.
