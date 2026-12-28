# Batched RV32IM proofs

This is a research prover for a bounded, single-hart RV32IM machine. One proof covers a public ELF and an ordered list of input/output pairs. Runs may take different control paths. All use the same step bound. See the [guest ABI and instruction matrix](rv-machine.md), [history and checkpoint rules](rv-trace.md), [Goldilocks measurements](rv-goldilocks.md) and [execution log](rv-progress.md).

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

`describe` derives row counts and sizes without running the guest. `trace` executes it and validates the expected outputs without producing a proof. The block size is 1–4096, the logic limb width is 4 or 8 and K is a power of two from 256 to 131072. Workers range from one to eight. The optional `--range-limb 13` changes the range tables and keeps the logic tables at the width set by `--limb`. Pass the same width to the verifier. The default range width of 8 preserves the original statement. Large or dense shapes may require smaller blocks to fit the template budget.

Native WebGPU and Chrome accept `--ntt r8-t2048` and the other [benchmarked configurations](rv-goldilocks-profile.md). Combine a radix of 2, 4, 8 or 16 with a tile size of 256, 512, 1024 or 2048 up to K. The original names `base`, `shared512`, `radix4` and `radix8` map to `r2-t256`, `r2-t512`, `r4-t512` and `r8-t512` respectively. Verification needs no transform flag.

When you omit `--ntt`, the backend selects the following defaults.

| Packing K | Native WebGPU | Chrome |
| --- | --- | --- |
| 256 | `base` | `base` |
| 512 or 1,024 | `radix4` | `radix4` |
| 2,048 to 131,072 | `r8-t2048` | `radix4` |

## Relation and layout

The [circuit builder](../src/rv_circuit.cpp) records sparse linear equations, multiplication triples and ordered tuple references. It compiles two shapes from the public program, one for a block of slots and one for the initial and final state of a run. Every instance starts on a new row. No concrete execution determines the number of rows. Public wire values vary between blocks. The program ROM includes its normalized operands, control enables and one-hot selectors for the opcodes in that ELF. The lookup is made on the entire tuple. Operand and RAM histories use a signed multiset of records with disjoint tags.

The field is Goldilocks, p = 2⁶⁴ − 2³² + 1. Native code and WebAssembly use canonical 64-bit residues. WebGPU stores the same bytes as two 32-bit words. The transform uses a 2³²-th root derived from 7 and a coset shift of 7. Each message of K elements has L = K − 192 data positions. The other 192 hold private random field elements. A raw message extends to N = 4K evaluations on the Goldilocks coset. Multiplication gates use three adjacent rows with aligned X, Y and Z data positions. The block's ordinary wires precede those rows. Each logical lookup uses two aligned triples in the second commitment. The two trials are interleaved per query before row packing. Public tables share a single flat vector of multiplicities with one position per entry. Random padding covers the multiplicity and auxiliary rows too.

## Transcript

1. **Base commitment.** Bind the Goldilocks protocol version, modulus, repetition counts, ELF and execution environment, ordered public I/O, bounds, block size, limb widths, packing, sample count, table entries, constraint shapes and public bindings. Commit the base rows, shared histogram and six independent masks. Hash each encoded column within each tile. Combine corresponding digests in order by binary reduction, then build a Merkle tree over the resulting N column digests.
2. **Auxiliary commitment.** Derive two independently labelled (α, β) pairs from the statement digest and base root. For each pair, compress a tuple of tag t and fields vᵢ as X = β + t + Σ αⁱvᵢ, starting at i = 1. Set Z to the signed enable and Y to Z/X. Abort on any zero denominator, even for disabled events or table entries. Disabled events have Y = Z = 0. Commit both sets of triples in one auxiliary tree.
3. **Tests.** Absorb both roots. Each of the two trials has its own labelled random streams for rows and equations, its own block multiplier ρ, and independent weights for the two lookup balances. Both trials include all rows and both sets of lookup equations. Encode coefficient rows once per family and trial. Scale the local equations and public constants by successive powers of ρ in statement order. In each balance, the unscaled sum of the Y values must match the shared histogram weighted by that compression’s public reciprocals. The code test combines rows with random weights. The quadratic test combines the XY − Z residuals with independent triple weights. Mask each of the six vectors separately.
4. **Openings.** Absorb all six test vectors and sample 192 distinct columns shared by both trees. Regenerate the rows and their private padding. Return the two sibling lists and those columns of all tiles. Stream openings in family and block order, base then auxiliary, followed by the histogram and masks.

Native private seeds come from OpenSSL's private random generator and expand with domain-separated AES-CTR streams. The browser obtains its seed with `getentropy` via Emscripten. Sampling uses rejection for field elements. The code mask uses a random K-element message. The linear and quadratic masks use 2K points with the original K points at the even indices. At the L data positions, the linear mask sums to zero and the quadratic mask is zero. None of the private seeds, checkpoints or complete traces are serialized. Fixed seeds are confined to the test harness.

## File and verification

The Goldilocks RV format is little-endian and uses a new magic and version. BN254 proofs require the earlier verifier at commit `a583649`. Its 80-byte header contains the 64-bit magic/version, K and two 32-byte SHA-256 roots. The body has six N-element test rows (code, linear, quadratic, then the second trial in the same order), two canonical sibling lists and 192 fields per committed row. A field occupies 8 bytes in canonical little-endian representation. The verifier derives every count and sibling position from the public statement and transcript. It rejects noncanonical values, wrong lengths, extra data and invalid dimensions. For R total committed rows and H siblings in one tree, both trees have identical opening positions and the exact file length is

```text
80 + 8 × (24K + 192R) + 64H
```

The [CPU verifier](../src/rv_protocol.cpp) streams the sampled rows, rehashes them, checks both roots and recomputes all six tests at the sampled positions. For each trial it checks the degree bounds K, 2K and 2K by inverse transformation, sums the decoded linear data positions with the public constant and checks each decoded quadratic data position for zero. It uses the same public constraint builder as the prover. Independent verification here means a fresh process with the CPU-only build, without any prover state.

## Parallelism and memory

The controller consumes block replays in statement order. A fixed pool prepares independent runs and blocks. Dependent instructions within one run remain sequential during checkpoint generation. The checkpoint payload is limited to 192 MiB. The replay window is at most eight blocks, reduced using a 128 MiB frame estimate. The two encoded coefficient templates together are capped at 256 MiB per family. CPU transforms split large short tiles across a team and prune unneeded opening branches. Both backends use the same tile boundaries. Hash and histogram reductions keep one pending subtree per occupied binary level. Aggregate tests accumulate in each family and those partial vectors are combined by a binary reduction.

Dawn and Chrome use 16 MiB raw and 64 MiB encoded tile buffers. The test path caches up to 128 MiB of immutable encoded coefficients. Both test repetitions share one witness encoding, with separate workgroups along the second dispatch dimension. The auxiliary kernel computes signed reciprocals directly in the input tile before its NTT, reusing the encoded buffer for temporary prefix products. It skips unused positions and preserves the 192 random tail cells. The CPU constructs the public shape, replays the guest, compresses tuples and builds the top Merkle tree. The browser GPU also transforms the reusable coefficients. Commitments use up to 13 pending digest arrays for each chunk of 8,192 tiles. Opening batches combine sampled values from successive tiles in a bounded buffer before mapping them back to the host. The final histogram flushes the pending outputs. The proof body streams to disk.

## Scope of the evidence

The tests establish functional agreement on the exercised statements and rejection cases. The composition of the two commitments, randomized identities, masks and Fiat–Shamir transcript has no independent security or zero-knowledge review here. Two repetitions alone do not establish a 128-bit security level. No production security level is claimed. This environment accepts public I/O only, supports a 1 KiB data memory and uses its own ECALL halt convention. The implementation does not produce Jolt-compatible proofs.
