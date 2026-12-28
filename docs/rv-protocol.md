# Batched RV32IM proofs

This is a research prover for a bounded, single-hart RV32IM machine. One proof covers a public ELF and an ordered list of input/output pairs. Runs may take different control paths. All use the same step bound. See the [guest ABI and instruction matrix](rv-machine.md), [history and checkpoint rules](rv-trace.md), [benchmark report](rv-benchmarks.md) and [execution log](rv-progress.md).

## Reproduce a proof

Use the existing CPU and optional Dawn [build configurations](instance-batching.md#build-and-run). For [WebGPU](instance-batching.md#webgpu-proving), use an actual hardware adapter. From the worktree root, the following creates three independent 35-instruction runs with five blocks each, a single serialized proof and a separate CPU verification.

```sh
cmake --build build/batch --parallel 5
cmake --build build/batch-gpu --parallel 5
build/batch/riscv_batch fixture --elf build/rv.elf --io build/rv.txt --steps 35 --runs 3
build/batch/riscv_batch trace --elf build/rv.elf --io build/rv.txt --steps 35 --block 8 --packing 1024 --limb 4
build/batch-gpu/riscv_batch prove --backend webgpu --workers 8 --elf build/rv.elf --io build/rv.txt --steps 35 --block 8 --packing 1024 --limb 4 --proof build/rv.proof
build/batch/riscv_batch verify --elf build/rv.elf --io build/rv.txt --steps 35 --block 8 --packing 1024 --limb 4 --proof build/rv.proof
```

For the CPU baseline use `build/batch/riscv_batch prove --backend cpu` with the same other options. The prover checks the written file before reporting success. Always check the command exit status. A failed command may leave a partial or invalid file. For another guest supply a static ELF and a text file containing two unsigned decimal 32-bit integers per run, input and expected output in register a0. Both are public. The fixture generator computes the expected results independently of instruction execution. The verifier takes these expected results from the file. It does no guest emulation.

`describe` derives row counts and sizes without running the guest. `trace` executes it and validates the expected outputs without producing a proof. The block size is 1–4096, the logic limb width is 4 or 8 and K is a power of two from 256 to 131072. Workers range from one to eight. The optional `--range-limb 13` changes the range tables and keeps the logic tables at the width set by `--limb`. Pass the same width to the verifier. The default range width of 8 preserves the original statement. For WebGPU proving, `--ntt base|shared512|radix4|radix8` selects the [transform implementation](rv-ntt.md). Native WebGPU and Chrome default to `radix4` with 512-element tiles for K ≥ 512. At K = 256 only `base` is supported and is selected automatically. Verification needs no transform flag. Large or dense shapes may require smaller blocks to fit the template budget.

## Relation and layout

The [circuit builder](../src/rv_circuit.cpp) records sparse linear equations, multiplication triples and ordered tuple references. It compiles two shapes from the public program, one for a block of slots and one for the initial and final state of a run. Every instance starts on a new row. No concrete execution determines the number of rows. Public wire values vary between blocks. The program ROM includes its normalized operands, control enables and one-hot selectors for the opcodes in that ELF. The lookup is made on the entire tuple. Operand and RAM histories use a signed multiset of records with disjoint tags.

The field is the BN254 scalar field. Each message of K elements has L = K − 192 data positions. The other 192 hold private random field elements. A raw message extends to N = 4K evaluations on the same shifted domain as the edit-distance encoder. Multiplication gates use three adjacent rows with aligned X, Y and Z data positions. The block's ordinary wires precede those rows. Each lookup also uses one aligned triple in the second commitment. Public tables share a single flat vector of multiplicities with one position per entry. Random padding covers the multiplicity and auxiliary rows too.

## Transcript

1. **Base commitment.** Bind the protocol and format version, ELF and execution environment, ordered public I/O, bounds, block size, logic width, packing, sample count, table entries, constraint shapes and public bindings. Commit the base rows, the histogram of public table lookups and three aggregate masks. Hash each encoded column within each tile. Combine corresponding digests in order with a binary reduction, then build the Merkle tree of the resulting N column digests.
2. **Auxiliary commitment.** Derive α and β from the statement digest and base root. For a tuple of tag t and fields v₁ through vₘ set X = β + t + Σ αⁱvᵢ. Set Z to the signed enable and Y to Z/X. Generate reciprocals at message positions. A zero denominator aborts, including at a disabled query or public table entry. There is no transcript retry inside the protocol. Disabled events have Y = Z = 0. Padding instructions still perform a ROM lookup of the canonical inactive record. Commit the auxiliary rows in a second tree.
3. **Tests.** Absorb both roots before deriving independent row and equation randomness. Encode the combined linear coefficient rows once per family. Scale the local equations and their public constants by successive powers of ρ in statement order. Include the equations binding X to its committed tuple and Z to its signed enable. Keep the coefficient of every used Y position the same across all runs. Use an independent weight for the whole balance ΣY − Σ mⱼ/(β + tⱼ), where tⱼ denotes the compressed tagged table entry. The signed history and boundary events cancel within this sum. Give each encoded row an independent code weight and each triple an independent weight on XY − Z. Send three masked test vectors.
4. **Openings.** Absorb all three test vectors and sample 192 distinct ordered columns. Regenerate the exact rows and private padding. Return both Merkle sibling lists and those columns of all tiles. Openings are streamed in family and block order, base then auxiliary within a block, followed by the histogram and masks.

Native private seeds come from OpenSSL's private random generator and expand with domain-separated AES-CTR streams. The browser obtains its seed with `getentropy` via Emscripten. Sampling uses rejection for field elements. The code mask uses a random K-element message. The linear and quadratic masks use 2K points with the original K points at the even indices. At the L data positions, the linear mask sums to zero and the quadratic mask is zero. None of the private seeds, checkpoints or complete traces are serialized. Fixed seeds are confined to the test harness.

## File and verification

The separate RV format is little-endian. Its 80-byte header contains the 64-bit magic/version, K and two 32-byte SHA-256 roots. The body has three N-element test rows, two canonical sibling lists and 192 fields per committed row. A field occupies 32 bytes in canonical little-endian representation. The verifier derives every count and sibling position from the public statement and transcript. It rejects noncanonical values, wrong lengths, extra data and invalid dimensions. For R total committed rows and H siblings in one tree, both trees have identical opening positions and the exact file length is

```text
80 + 32 × (12K + 192R + 2H)
```

The [CPU verifier](../src/rv_protocol.cpp) streams the sampled rows, rehashes them, checks both roots and recomputes the three tests at the sampled positions. It checks the degree bounds K, 2K and 2K by inverse transformation, sums the decoded linear data positions with the public constant and checks each decoded quadratic data position for zero. It uses the same public constraint builder as the prover. Independent verification here means a fresh process with the CPU-only build, without any prover state.

## Parallelism and memory

The controller consumes block replays in statement order. A fixed pool prepares independent runs and blocks. Dependent instructions within one run remain sequential during checkpoint generation. The checkpoint payload is limited to 192 MiB. The replay window is at most eight blocks, reduced using a 128 MiB frame estimate. The encoded coefficient template is capped at 256 MiB per family. CPU transforms split large short tiles across a team and prune unneeded opening branches. Both backends use the same tile boundaries. Hash and histogram reductions keep one pending subtree per occupied binary level. Aggregate tests accumulate in each family and those partial vectors are combined by a binary reduction.

Native Dawn uses 16 MiB raw and 64 MiB encoded tile buffers. The test path caches up to 128 MiB of immutable encoded coefficients. Pending asynchronous submissions are bounded by 32 MiB and 16 submissions, with an oversized tile submitted alone. GPU batch inversion builds prefix products in stripes and returns stripe totals for one CPU batch inversion. The GPU then recovers individual inverses. The CPU handles execution, tuple compression, public coefficient transforms, mask creation and the top Merkle tree. The GPU handles witness encoding, column hashing, ordered digest reduction, the three tests and gathering. Each chunk of up to 8,192 tiles uses at most 13 digest buffers, returned to the allocator before the tests. The CPU combines chunk results in order for larger trees. See the [10M profile](rv-10m-profile.md) for the browser pipeline and measurements. Encoded witness rows are regenerated across passes. The proof body streams to disk. Budget compliance is measured on the full process, since allocator, driver and application workspaces are additional to these individual caps.

## Scope of the evidence

The tests establish functional agreement on the exercised statements and rejection cases. The composition of the two commitments, randomized identities, masks and Fiat–Shamir transcript has no independent security or zero-knowledge review here. No production security level is claimed. This environment accepts public I/O only, supports a 1 KiB data memory and uses its own ECALL halt convention. The implementation does not produce Jolt-compatible proofs.
