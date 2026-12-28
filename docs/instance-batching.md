# Parallel edit-distance batches

This experiment proves a batch of executions of the [SDK edit-distance example](../sdk/cpp/examples/edit_distance/edit_distance.cpp) in one proof. Each execution checks that the private word has Levenshtein distance **below five** from the same public reference. The default reference is `abcdef`. The demo generates distinct six-byte words by changing the first two positions and zero, one or two more positions. The first 100 words use prefixes `00` through `99`. They include 34 words at distance two, 33 at distance three and 33 at distance four. Larger batches extend the same sequence with prefixes `A0` through `ZZ` using digits followed by uppercase letters. Pass a file for more than 1,036 words.

For a low-memory proof, use `--stage2 webgpu --packing auto`. See [regenerating witnesses](#regenerating-witnesses) for memory measurements and the cost of each pass.

The shared statement binds the program, public reference, lengths, packing and instance count. Distinctness is a property of the demo inputs. The circuit does not require distinct words or bind them to a separately supplied list of commitments.

## Build and run

Use a little-endian native host with a C++20 compiler, CMake 3.24+, Ninja, GMP with GMPXX, OpenSSL, Boost.Log, Protobuf with protoc, WABT with CMake targets, and Emscripten (`em++`). This target uses CPU threads and builds its own SDK WASM. The normal WebGPU build stays available with the default CMake options.

From the worktree root, run the following on macOS with Homebrew. On Linux omit the Homebrew prefix and specify any local dependency paths as needed.

```sh
cmake -S . -B build/batch -G Ninja -DLIGERO_BATCH_ONLY=ON \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$(brew --prefix)"
cmake --build build/batch --parallel
ctest --test-dir build/batch --output-on-failure
cd build/batch
./instance_batch prove --packing 32768 --instances 100 --workers 8 --proof batch-100.pb
./instance_batch verify --packing 32768 --instances 100 --workers 1 --proof batch-100.pb
```

Packing defaults to 32,768 for compatibility. Pass `--packing auto` to both commands to minimize the fixed field payload for the selected batch size. See [choosing packing](#choosing-packing) for the measurements.

Set `--workers 1` on the prover for the serial baseline. Both commands accept `--wasm PATH` to locate the same trusted SDK binary. The default path is `edit_distance.wasm` in the working directory. For custom inputs, pass `--reference WORD` and the expected `--instances N` to both commands. Pass `--inputs FILE` only to the prover, with one private word per line and the same byte length as the reference. Use the same public arguments for verification. The prover checks the proof before writing it and exits with an error for an invalid batch.

## WebGPU proving

The optional native backend uses Dawn. The measurements below used the Apple Silicon release of [Dawn v20261225.195847](https://github.com/google/dawn/releases/tag/v20261225.195847). Extract the release archive under `build/dawn` or set `Dawn_DIR` to an existing directory containing `DawnConfig.cmake`. From the worktree root, run the following with access to a hardware GPU.

```sh
cmake -S . -B build/batch-gpu -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DLIGERO_BATCH_ONLY=ON -DLIGERO_BATCH_WEBGPU=ON \
  -DCMAKE_PREFIX_PATH="$(brew --prefix)" \
  -DDawn_DIR="$PWD/build/dawn/Dawn-2dbf4a96a139011949c7c57d096c4302482131f5-macos-latest-Release/lib/cmake/Dawn"
cmake --build build/batch-gpu --parallel
ctest --test-dir build/batch-gpu --output-on-failure
cd build/batch-gpu
./instance_batch prove --stage1 cpu --workers 8 --packing 32768 --instances 100 --proof cpu-100.pb
./instance_batch prove --stage1 webgpu --workers 8 --packing 32768 --instances 100 --proof webgpu-100.pb
./instance_batch prove --stage2 webgpu --workers 8 --packing auto --instances 500 --proof low-memory-500.pb
../batch/instance_batch verify --workers 1 --packing auto --instances 500 --proof low-memory-500.pb
```

The default prover runs on the CPU. WebGPU runs require a hardware adapter and print the device name. All modes produce the same proof format. Verification always runs on the CPU. The last command above uses the separate CPU-only build.

| Prover flags | Stage 1 encoding and hashing | Encoded row cache | Stage 2 tests | Stage 3 column gathering |
| --- | --- | --- | --- | --- |
| `--stage1 cpu` | CPU | Host | CPU | CPU |
| `--stage1 webgpu` | GPU | Host | CPU | CPU |
| `--stage2 webgpu` | GPU | Masks only, regenerate witnesses | GPU | GPU |
| `--stage2 webgpu --witness-cache device` | GPU | Entire batch on device | GPU | GPU |

Selecting `--stage2 webgpu` enables WebGPU Stage 1 and defaults to `--witness-cache regenerate`. Explicitly pairing it with `--stage1 cpu` is an error.

In all WebGPU modes, CPU workers execute the WASM and pack the witness rows. The [Dawn backend](../src/batch_webgpu.cpp) runs the [BN254 transforms](../shader/batch_ntt.wgsl.in) for all rows of each instance, one K mask and two 2K masks. It also runs [SHA-256](../shader/batch_sha256.wgsl) for the columns, the ordered pair reductions and all Merkle levels. With Stage 1 alone on WebGPU, four staging buffers rotate through readbacks of the complete encoded rows.

### Regenerating witnesses

Each proof gets fresh private padding seeds, one per instance. Each of the three stages runs the [SDK program](../src/batch_edit.cpp) on the same inputs with those seeds, then repeats the GPU transform. This reproduces the committed rows exactly. The seeds stay in the prover. The only encoded rows kept across stages are the three masks, occupying 6 MiB at K = 16,384 or 12 MiB at K = 32,768.

The [witness stream](../include/zkp/batch/stream.hpp) gives each CPU worker one slot and uses up to eight workers. The GPU consumes instances in order and reuses a single set of transform buffers. Every 16 instances the prover waits for the GPU queue to finish outstanding uploads. This bounds queued data even when the CPU runs ahead of the GPU.

1. Stage 1 hashes each instance immediately. The tree reduction keeps one digest vector per level.
2. Stage 2 keeps one encoded coefficient template while it re-encodes the witnesses. The same binary reduction accumulates three polynomials per level. For 500 instances at K = 32,768 the reduction scratch uses 120 MiB.
3. Stage 3 re-encodes each instance once more and writes only the 192 sampled columns into the proof buffer.

#### Memory and time

These runs used the Apple M4 Max, Metal, eight workers and the same six-byte inputs as the [full-cache measurements](#choosing-packing). For each row, the footprint is the highest macOS `/usr/bin/time -l` peak memory footprint of three full prover commands, including startup, self-verification and file output. Memory uses decimal MB (1,000,000 bytes). All times are independent medians in seconds. The stage total includes all three witness passes, transforms, readbacks and GPU synchronization. The full command time also includes setup, self-verification, cleanup and writing the proof.

| Instances | Packing | Peak MB | Stage 1 | Stage 2 | Stage 3 | Stages | Full command | Proof MiB |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 8,192 | 721.6 | 0.395 | 0.472 | 0.358 | 1.228 | 1.826 | 10.68 |
| 100 | **16,384** | 806.8 | 0.457 | 0.540 | 0.414 | 1.411 | 2.177 | 10.17 |
| 100 | 32,768 | 943.4 | 0.584 | 0.657 | 0.523 | 1.766 | 2.872 | 14.42 |
| 200 | 8,192 | 748.8 | 0.763 | 0.929 | 0.709 | 2.403 | 3.026 | 18.30 |
| 200 | **16,384** | 816.0 | 0.881 | 1.067 | 0.821 | 2.770 | 3.556 | 14.27 |
| 200 | 32,768 | 955.3 | 1.122 | 1.294 | 1.035 | 3.450 | 4.576 | 16.76 |
| 500 | 8,192 | 797.1 | 1.911 | 2.349 | 1.808 | 6.068 | 6.786 | 41.15 |
| 500 | 16,384 | 818.0 | 2.208 | 2.701 | 2.083 | 7.005 | 7.898 | 26.58 |
| 500 | **32,768** | 974.6 | 2.816 | 3.297 | 2.633 | 8.763 | 10.023 | 23.79 |

Bold packing values minimize proof size. The largest measured footprint was **974,587,056 bytes**. All 27 proofs passed independent single-worker CPU verification. The [benchmark](../benchmarks/packing_sweep.py) fails if either peak footprint or maximum RSS reaches 2,000,000,000 bytes. The budget applies to the measured workloads. Inputs, weights, seeds and proof openings still scale with batch size, and device memory accounting varies by driver.

See [all measurements](instance-batching-regeneration.csv). Reproduce from the worktree root after building both targets. The runner resolves `auto` first, skips duplicate packings, and writes logs and the last proof per configuration under `build/batch-gpu/regeneration/`.

```sh
python3 -B benchmarks/packing_sweep.py --regenerate --runs 3 --packings auto 8192 16384 32768
```

### Keeping the rows on the GPU

Use `--witness-cache device` with WebGPU Stage 2 to reproduce the earlier measurements with a full cache.

For the original 100-instance case at K = 32,768, each encoded row occupies 4 MiB. The GPU keeps 400 witness rows and three masks in **1,612 MiB** of storage buffers. These buffers have no host mapping permissions. Each instance gets a 16 MiB buffer, with a separate 12 MiB buffer for the masks. This figure excludes scratch buffers, tables and CPU memory.

* **Stage 1** copies the encoded rows from reusable transform scratch space into the device cache. The CPU receives the Merkle tree (8 MiB less one digest) for the challenge and multiproof.
* **Stage 2** uses the CPU to derive the challenge, the unencoded public template and the per-instance weights. The GPU encodes the template once. One [shader invocation](../shader/batch_tests.wgsl.in) per column computes the code, linear and quadratic contributions for an instance. The GPU combines them using the same midpoint splits as Stage 1, then adds the three masks once. For 100 instances the reduction uses eight 12 MiB scratch buffers. The CPU receives only the three masked polynomials (12 MiB).
* **Stage 3** uses the CPU to sample the 192 columns and prepare the Merkle multiproof. The GPU gathers those columns directly into their final row-major positions, including the masks. It returns 2,476,032 bytes. The prover releases the cache before self-verification.

The [GPU parity test](../tests/batch_webgpu.cpp) compares all limbs of the host-mode encoded rows, every Merkle node, all three masked test polynomials and every gathered field element in the two GPU Stage 2 modes against CPU results. It covers four, seven, eight and thirteen rows per instance, including odd and even row counts and multiple quadratic triples. A 17-instance case crosses the upload boundary and counts witness generations per stage. The [stream test](../tests/batch_stream.cpp) checks ordered delivery, bounded prefetch, early shutdown and worker failures.

## Row layout

Packing 32,768 means K = 32,768 padded field elements, L = 32,576 data elements and N = 131,072 encoded elements. Each instance starts with a fresh VM context. It flushes its rows separately, fills unused data positions with zeros and pads each row with 192 fresh random elements.

| Bytes per word | Linear slots | Quadratic slots | Witness rows |
| ---: | ---: | ---: | ---: |
| 6 | 2,420 | 24,283 | 4 |
| 7 | 3,305 | 33,294 | 7 |

A quadratic slot occupies matching positions in the X, Y and Z rows. Each instance starts with its linear rows, followed by one X, Y, Z triple per group of quadratic slots. At six bytes and K = 32,768 that gives 400 witness rows for 100 instances, plus three masks shared across the batch. At seven bytes the quadratic slots require a second triple. These counts come from the WASM compiled locally with Emscripten 6.0.13 and can vary by compiler and optimization settings.

## Three stages

The [batch driver](../include/zkp/batch/batch.hpp) splits the ordered instance range in halves recursively. Each child gets part of the worker budget. The split points are independent of the worker count, including when a subtree has an odd number of instances.

1. **Encode and commit.** Workers execute the real WASM through the [VM capture context](../src/batch_edit.cpp). The [CPU NTT](../include/zkp/batch/encoding.hpp) or the WebGPU backend encodes the rows over BN254, then SHA-256 hashes all elements of that instance at each column. Each pair of child digests is hashed in order, column by column. The final combination includes the three encoded batch masks. The resulting N digests are leaves of one Ligero Merkle tree.
2. **Combine the tests.** A challenge binds the public statement and Merkle root. A single execution on a dummy private word generates one coefficient row per witness row and a constant. The [test implementation](../include/zkp/batch/protocol.hpp) encodes those rows once. For instance i, it multiplies the linear dot product by ρⁱ, starting at 1, and scales the constant by the same power. Independent streams supply the power base ρ, code weights per row and quadratic weights per triple. The CPU reduces blocks of 8,192 columns and the GPU reduces whole rows. Both use a binary tree and add the batch masks once.
3. **Open columns.** The transcript absorbs the three encoded test polynomials and derives 192 distinct column indices. CPU workers concatenate the openings through a binary tree or the GPU gathers them by offset. The proof contains openings in instance order, followed by the mask openings and one Merkle multiproof.

At K = 32,768 the optional full cache holds 1,600 MiB of witness encodings for 100 instances. It avoids two more VM runs and two more encodings per instance. The verifier regenerates the coefficient template from public data, checks the sampled indices, Merkle root and sampled test evaluations, and verifies degree bounds, the linear sum and the quadratic identities.

## Choosing packing

For these six-byte inputs, **16,384 minimizes proof size at 100 and 200 instances**. At 500 instances, **32,768 gives the shortest proof**. The earlier target of fewer than five witness rows requires 32,768 at all three counts. The first two minima use seven rows per instance and keep each instance on fresh rows.

### Earlier measurements with the full GPU cache

On an Apple M4 Max with 48 GiB of unified memory, Dawn and Metal, we ran three fresh processes per case with eight CPU workers and GPU-resident rows. Each proof passed the prover’s self-check and a separate one-worker verification using the CPU-only build. The first 100 inputs match the earlier experiments. Larger batches extend that sequence.

| Instances | Packing | Rows per instance | Proof (bytes) | Proof (MiB) | Peak footprint (GiB) | Max RSS (GiB) | GPU cache (GiB) | Proving stages (s) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 8,192 | 13 | 11,196,807 | 10.68 | 2.00 | 0.75 | 1.27 | 0.589 |
| 100 | **16,384** | 7 | 10,663,346 | **10.17** | 2.18 | 0.82 | 1.37 | 0.670 |
| 100 | 32,768 | 4 | 15,118,138 | 14.42 | 2.46 | 0.93 | 1.57 | 0.817 |
| 200 | 8,192 | 13 | 19,184,645 | 18.30 | 3.27 | 1.07 | 2.54 | 1.129 |
| 200 | **16,384** | 7 | 14,963,907 | **14.27** | 3.55 | 1.16 | 2.74 | 1.277 |
| 200 | 32,768 | 4 | 17,575,992 | 16.76 | 4.03 | 1.32 | 3.14 | 1.571 |
| 500 | 8,192 | 13 | 43,146,454 | 41.15 | 7.07 | 2.03 | 6.35 | 2.786 |
| 500 | 16,384 | 7 | 27,867,162 | 26.58 | 7.58 | 2.19 | 6.84 | 3.157 |
| 500 | **32,768** | 4 | 24,948,546 | **23.79** | 8.72 | 2.50 | 7.82 | 3.909 |

Proof sizes and proving times are medians. Sizes are actual uncompressed protobuf lengths, which vary slightly with the Merkle multiproof. Stage times include witness generation, GPU transfers and synchronization. They exclude initialization, cache cleanup, CPU self-verification and file I/O.

Peak footprint and maximum resident set size (RSS) are the **highest** macOS `/usr/bin/time -l` readings from the three full prover commands, including self-verification and writing the proof. The separate CPU verifier runs outside that measurement. The GPU cache column counts encoded witnesses and masks only. It excludes scratch buffers and driver allocations. These counters overlap on unified memory and should never be added together.

### How the selector works

The CLI accepts `--packing auto` for proving and verification. The [batch driver](../include/zkp/batch/batch.hpp) executes the public program on a dummy input to determine the slot counts. The [selector](../include/zkp/batch/protocol.hpp) considers power-of-two packings K starting at 256. Each row reserves 192 random positions. With B instances, 2,420 linear slots and 24,283 quadratic slots per instance, the fixed portion of the proof is

```text
capacity = K - 192
rows = ceil(2420 / capacity) + 3 * ceil(24283 / capacity)
field bytes = 32 * (12 * K + 192 * (B * rows + 3))
GPU cache bytes = 32 * 4 * K * (B * rows + 3)
```

The three test polynomials contribute 12K field elements once per batch. The openings grow with B and the row count. Going from K = 16,384 to 32,768 adds 6 MiB of polynomials and saves 18 KiB of openings per instance. That trade pays off above about 341 instances for the fixed payload. Larger powers of two cannot reduce the row count below four.

The selector minimizes the fixed payload. The [protocol test](../tests/batch_protocol.cpp) checks that even the serialized size upper bound for each chosen packing is below the field bytes alone at every alternative up to 65,536. This rules out a different winner due to Merkle or metadata overhead in these three cases. Packing 8,192 was the fastest and used the least memory among the three measured packings.

### Reproduce

After building both targets above, run the [sweep](../benchmarks/packing_sweep.py) from the worktree root on macOS with Metal and performance counter access. See [all 27 measurements](instance-batching-packing.csv). Logs and the last proof from each case are written under `build/batch-gpu/packing-sweep/`.

```sh
python3 -B benchmarks/packing_sweep.py --runs 3
cd build/batch-gpu
./instance_batch prove --stage2 webgpu --witness-cache device --workers 8 --instances 200 --packing auto --proof auto-200.pb
../batch/instance_batch verify --workers 1 --instances 200 --packing auto --proof auto-200.pb
```

## Earlier 100-instance comparison at packing 32,768

On an Apple M4 Max with Dawn and Metal, moving the tests to WebGPU made **Stage 2 14.02× faster** than the Stage 1-only WebGPU version. The three proving stages together ran **3.42× faster** than that version and **14.93× faster** than the eight-worker CPU baseline. Stage 1 now accounts for about 80% of the three-stage time.

| Median wall time, seconds | 8-worker CPU | WebGPU Stage 1 | WebGPU with resident rows |
| --- | ---: | ---: | ---: |
| WebGPU setup | — | 0.0617 | 0.0667 |
| Stage 1 including witness generation | 10.2433 | 0.6613 | 0.6604 |
| Stage 2 including the shared template | 2.2338 | 2.1399 | 0.1527 |
| Stage 3 including sampling and opening | 0.0059 | 0.0058 | 0.0058 |
| Three proving stages | 12.2634 | 2.8094 | 0.8215 |
| Three stages plus backend setup | 12.2634 | 2.8728 | 0.8877 |
| Full prover command | 13.3171 | 3.9315 | 1.9430 |
| Separate CPU verification | 0.9413 | 0.9434 | 0.9374 |

The full prover command ran **2.02× faster** than Stage 1 alone on WebGPU and **6.85× faster** than CPU proving. It includes startup, loading WASM, building CPU tables, WebGPU setup, cache cleanup, CPU self-verification and writing the proof. The separate verification time excludes initialization and file reading. Each row is the median of five measurements, so the components need not add to the displayed totals.

The [benchmark driver](../benchmarks/compare_batch.py) runs one prover at a time, rotating the three modes each round. Each uses the same Release executable, 100 distinct six-byte words, packing 32,768, eight workers, identical SDK WASM and fresh proof randomness. Stage times include all required GPU transfers and synchronization. Cache destruction follows the Stage 3 timer for all three modes. All 15 proofs passed a separate one-worker verification using the CPU-only build. Changing the final word to `xxxxxf` in a separate resident run failed the linear test and produced no proof.

See the [raw measurements and proof sizes](instance-batching-resident.csv). With both builds present, run the following from the worktree root to reproduce the comparison. The driver saves timings, logs and the last proof for each mode under `build/batch-gpu/resident-comparison/`.

```sh
python3 benchmarks/compare_batch.py --runs 5
```

## Earlier Stage 1 comparison

On an Apple M4 Max using Metal, moving Stage 1 encoding and hashing to WebGPU reduced median Stage 1 time by **15.07×**. Counting device and pipeline setup in Stage 1 gives **13.76×**. Stage 2 took about **77%** of total proving time after the change.

Both paths used the same Release executable, identical SDK WASM, 100 six-byte words, K = 32,768 and eight CPU workers. Five pairs of fresh processes ran sequentially, alternating which backend went first. Each proof used fresh padding and masks. All ten proofs passed a separate one-worker verification with the CPU-only build. See the [individual timings and proof sizes](instance-batching-webgpu.csv).

| Median wall time, seconds | CPU | WebGPU |
| --- | ---: | ---: |
| WebGPU setup | — | 0.0632 |
| Stage 1 with witness generation and transfers | 10.0494 | 0.6670 |
| Stage 2 | 2.1783 | 2.2250 |
| Stage 3 | 0.0058 | 0.0060 |
| Three proving stages | 12.3784 | 2.8919 |
| Three stages plus backend setup | 12.3784 | 2.9569 |
| Full prover command | 13.4474 | 4.0131 |
| Separate CPU verification | 0.9558 | 0.9230 |

The three stages were **4.28× faster**, or **4.19×** including WebGPU setup. The full prover command was **3.35× faster** including process startup, WASM loading, CPU table construction, device setup, self-verification and writing the proof. Separate verification excludes setup and reading the proof. Each row reports its own median, so totals can differ slightly from sums of the displayed components. These results describe this machine and workload. The Stage 2 and Stage 3 ranges overlapped between backends.

## Earlier CPU scaling measurements

Two runs of the same 100-instance batch at each worker count on an Apple Silicon Mac, built with Apple Clang 21 in Release mode. Times are wall seconds. The serial baseline uses the same shared template, binary tree and encoded row cache. Each run uses fresh randomness.

| Workers | Stage 1 | Stage 2 | Stage 3 | Total proving stages |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 60.0518 | 16.3952 | 0.2253 | 76.6724 |
| 1 | 76.5292 | 13.1231 | 0.0075 | 89.6597 |
| 8 | 9.9520 | 2.1506 | 0.0059 | 12.1085 |
| 8 | 10.7789 | 2.2545 | 0.0058 | 13.0392 |

Stage 1 accounted for about 82% of the eight-worker time. Stage 3 only gathers cached values and constructs the multiproof. The small number of runs and the variation in serial timing limit the precision of the comparison.

The measured stages exclude loading the program, precomputing the NTT tables, the prover’s self-check and file I/O. For the first eight-worker run, the entire prover command took 13.20 s and peak resident memory was 2,991,652,864 bytes. The 15,119,148-byte proof verified in 0.9624 s with one worker, excluding setup and file parsing. The Merkle multiproof length varies slightly across runs.

The three CPU CTest targets cover the transforms, VM witness capture, direct linear coefficient scaling, serial and parallel verification, and rejection of incorrect inputs and modified proofs. In a separate 100-instance run, replacing the final word with `xxxxxf` (distance five) failed the linear test and the prover wrote no proof.

## Scope

This is a research implementation for the fixed, oblivious SDK edit-distance computation. A different program needs a separate check that its full constraint layout and coefficients are independent of the private input. Matching row counts alone is insufficient. The batch uses a separate transcript, evaluations on the coset 7·⟨ω_N⟩, and an uncompressed protobuf envelope tagged `PROOF_TYPE_INSTANCE_BATCH`. Use `instance_batch verify` for these proofs. The classic WebGPU verifier implements a different format. The experiment has no independent soundness or zero-knowledge review and makes no production security claim.
