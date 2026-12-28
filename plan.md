# Seven phases for a batched RISC-V prover

## Goal

Prove the execution of a specified RISC-V ELF with Ligero, including an ordered batch of independent inputs to the same program or consecutive blocks of one execution. Produce one serialized proof per batch. Build a CPU reference and independent CPU verification path first, then optimize the prover with bounded replay, eight CPU workers and native WebGPU. Keep the full prover below **2,000,000,000 bytes** for the benchmark workloads and minimize serialized proof length within that budget.

This is a research implementation inspired by [Jolt's division of responsibilities](https://jolt.a16zcrypto.com/how/architecture/architecture.html). Use [LogUp](https://opencryptology.org/2022/1530) with Ligero's existing linear and quadratic checks. No Jolt proof compatibility is required. The existing [edit-distance measurements](docs/instance-batching.md#regenerating-witnesses) are regression references only. Measure RISC-V independently.

## Progress and restart point

**Goldilocks profiling completed** — The [operation profile, proof decomposition and NTT sweep](docs/rv-goldilocks-profile.md) cover 16 configurations and 83 independently verified benchmark proofs, including 19 at 10M instructions. Radix-8/2,048 led the native comparisons. Chrome had no consistent winner. Native WebGPU now defaults to radix-8/2,048 for K ≥ 2,048. Chrome retains radix-4/512 for K ≥ 512. Both use radix-4/512 at K = 512 or 1,024 and the original kernel at K = 256. Two additional [10M proofs without overrides](docs/rv-goldilocks-defaults.csv) confirmed both defaults and passed fresh CPU verification. The highest measured RSS was 1,570,324,480 bytes. CPU 25/25 and Metal 32/32 tests passed.

**Goldilocks branch** — The [new RV32IM format](docs/rv-protocol.md) uses 8-byte elements, two sets of code, linear and quadratic tests, and two independently compressed LogUp triples per query. The CPU and hardware suites passed 25/25 and 32/32. [Two final 10M runs per backend](docs/rv-goldilocks.md) reached aggregate rates of 465,675 instructions/s natively and 251,159 in Chrome, with peak measured RSS below 1.56 GB. All proofs verified independently. Results below this point describe the earlier BN254 implementation at `a583649`.

**State** — All seven phases completed on 2026-12-28. CPU 20/20, hardware 26/26, all 12 benchmark proofs independently verified. Highest footprint 1,391,969,744 bytes and highest RSS 1,004,978,176 bytes.

**10M follow-up completed** — The [native and browser profile](docs/rv-10m-profile.md) records all seven 10M proofs, including the original WebGPU measurement. All passed fresh CPU verification. Updated suites passed 25/25 CPU and 31/31 hardware checks. The fastest native proof used 13-bit range checks, took 353.42 s across the proving passes and reached 1,244,972,352 bytes of peak footprint. The highest sampled 10M Chrome footprint was 1,619,439,232 bytes. Browser timings varied across repeats. All four shorter comparison proofs also verified.

**NTT comparison completed** — The [NTT report](docs/rv-ntt.md) compares the original 256-element tile against shared512, radix4 and radix8 at K = 131,072, 3,964 slots per block and 13-bit range checks. After switching the default, the suites passed 25/25 CPU and 32/32 hardware tests. All 26 short and 14 full proofs verified. Radix-4 led both backends at 261.89 s native and 307.43 s in Chrome. The highest measured 10M footprint was 1,652,747,904 bytes in the Chrome process tree. All runs stayed below the measured budget. The earlier BN254 implementation selected 512-element radix-4 at K ≥ 512 and retained the original kernel at K = 256. Browser variability and a clock gap are recorded in the report.

**Next action** — No outstanding benchmark checks. Use the [protocol guide](docs/rv-protocol.md) and [measurements](docs/rv-benchmarks.md) for reproduction. Independent protocol and privacy review remains a prerequisite for production deployment. See [execution log](docs/rv-progress.md).

- [x] 1. Generic LogUp and two commitments
- [x] 2. RV32I loader, emulator, trace and program table
- [x] 3. Universal instruction constraints
- [x] 4. Register and RAM consistency
- [x] 5. Block batching, continuity and parallel replay
- [x] 6. WebGPU and bounded-memory proving
- [x] 7. Full RV32I and RV32M coverage, validation and benchmarks

Update this section in place. Check a box only after its acceptance checks pass. Keep a short dated evidence log here or link to a dedicated progress file. Include the phase, implementation paths, exact check commands, pass or fail status, relevant metrics and next action. Track blocked checks separately and revisit them. No phase requires a user sign-off.

## Existing components to reuse

| Component | Starting point |
| --- | --- |
| Shared constraints and challenge generation | [protocol.hpp](include/zkp/batch/protocol.hpp) |
| Batch reductions and independent verification | [batch.hpp](include/zkp/batch/batch.hpp) |
| Proof shape and serialization | [proof.hpp](include/zkp/batch/proof.hpp) and [protobuf schema](proto/ligero_proof.proto) |
| Bounded witness delivery | [stream.hpp](include/zkp/batch/stream.hpp) |
| CPU transforms and WebGPU dispatch | [encoding.hpp](include/zkp/batch/encoding.hpp) and [batch_webgpu.cpp](src/batch_webgpu.cpp) |
| GPU kernels | [NTT](shader/batch_ntt.wgsl.in), [SHA-256](shader/batch_sha256.wgsl), [tests and openings](shader/batch_tests.wgsl.in) |
| Build, CLI and measurement | [CMake](cmake/InstanceBatch.cmake), [edit-distance CLI](src/instance_batch.cpp), [packing sweep](benchmarks/packing_sweep.py) |

The existing batch driver is specialized to edit distance. Extract reusable interfaces where that reduces duplication. Keep the existing command, proof type and verifier compatible. Introduce a separate RISC-V command, versioned proof type and transcript domain. Suggested executable name is `riscv_batch` with `trace`, `prove` and `verify` actions. Document actual names if they change.

## Execution contract

A **run** is one invocation with its own machine state, input and output. A **block** is a fixed number of consecutive instruction slots of one run. A **Ligero row** is a vector of K field elements. Keep these units distinct. Each block starts on fresh rows. Pack multiple logical signals into rows where the constraint layout permits.

Bind the program identity and preprocessed tables, ISA and execution environment, entry point, memory map, ordered public inputs or checked input commitments, expected outputs, run and block ordering, step bounds, packing, sampling parameters, and protocol version into the public statement. Derive dimensions from validated public data. The verifier receives the public statement, ELF or its authenticated preprocessing, and proof. It must work without the emulator trace, private inputs, checkpoints, padding seeds, or the prover's caches.

### Four passes in the proving protocol

| Pass | Work | Required dependency |
| --- | --- | --- |
| 1A | Commit base trace and event rows, table multiplicities and relevant masks | Bind the public statement before deriving lookup challenges |
| 1B | Generate reciprocal witnesses at message positions, encode and commit auxiliary rows and masks | Derive tuple compression and denominator challenges after 1A |
| 2 | Evaluate code, linear, quadratic, lookup and memory relations | Derive independent constraint and batching challenges after both commitments |
| 3 | Open the sampled columns of both commitments | Derive samples after absorbing all test messages |

Keep local constraints identical across full blocks. Use selectors for dynamic opcodes and active slots. Reuse the linear coefficient template within a shape, scaling by successive powers of a fresh batching challenge. Account explicitly for boundary conditions and public constants. Preserve independent weights for quadratic triples. Global multiset balances use their actual signs and counts. Apply any independent weighting to whole identities so matching contributions can still cancel. Aim to share the existing three aggregate tests when the composition supports it. Document and validate any extra tests and their proof-size cost.

## Phase 1 — Generic LogUp and two commitments

- Build a CPU reference on small explicit tables, with table IDs, ordered tuple fields, repeated queries and a shared multiplicity vector per public table. Commit the underlying query fields, selectors and multiplicities before lookup challenges.
- For a compressed query q and challenge β, constrain `(β + q) × u = 1` at active slots. Bind the denominator to the original committed tuple. Enforce the inactive-slot rule, for example a canonical dummy entry, and specify deterministic handling of exceptional denominators. Keep the inverse calculation in the message domain.
- Check `sum(u) = sum(m[j] / (β + t[j]))` against public table entries t and committed counts m. Account for dummy lookups consistently. Keep auxiliary values and private counts masked. Implement transcript order, proof serialization, opening authentication, bounds checks and verification for both commitments.

**Acceptance.** A standalone fixture round-trips through a fresh CPU verifier. Cover repeated entries, multiple tables, disabled slots and uneven batches. Reject unknown tuples, mismatched counts, incorrect auxiliary rows, altered commitments or openings, and malformed dimensions. Measure field elements, quadratic triples, committed rows, proof bytes and time per query. Continue with the measured baseline.

## Phase 2 — Loader, emulator and bytecode

- Define a deterministic little-endian ELF32 execution environment with immutable text, bounded memory, explicit input/output layout, entry and halt conventions, and documented trap behavior. Validate headers, mappings, ranges and instruction alignment. Start with a small executable subset.
- Predecode each executable PC into a public instruction tuple containing the instruction word, decoded operands, immediate and control flags. Constrain fetches against the table derived from the supplied ELF.
- Emit compact native step records including run, clock, PC, operands, result, next PC, flags and events. Provide tiny reproducible guest fixtures, using an available compiler or a local fixture builder if a cross-toolchain is missing.

**Acceptance.** Run a straight-line guest and a bounded loop. Check expected PCs, registers and outputs against independent reference data. Reject malformed ELFs, invalid fetches, unsupported encodings and execution past the step bound. Demonstrate a program-table lookup proof.

## Phase 3 — Universal instruction constraints

- Implement a fixed-shape block with Boolean activity and selectors bound to the fetched instruction. Enforce operand selection, 32-bit ranges and wraparound, PC updates, immediates, branch decisions and jump targets. Enforce inactive padding after halt with no state changes.
- Start with ADD, ADDI, SUB, XOR, AND, OR, shifts, comparisons, branches, JAL, JALR, LW and SW. Use small limb tables for bitwise operations and range checks. Benchmark 4-bit and 8-bit variants where useful.
- Connect local register and memory event ports. Full history consistency follows in Phase 4. Keep partial proofs explicitly labeled until then.

**Acceptance.** CPU proofs cover arithmetic, both outcomes of a branch, loops and load/store events. Verify a vector-sum/XOR guest against a native reference. Include overflow, sign, shift and invalid-selector cases. Reject inconsistent instruction results, PC transitions and active padding. Check that different private inputs with the same public bounds produce the same constraint layout.

## Phase 4 — Registers and RAM

- Model an access as consuming an earlier record and producing a later one. Include run ID, register or RAM space, address, timestamp and value. Enforce read preservation, write semantics, x0, address validity, and distinct ordered subslots for accesses within one instruction.
- Enforce strictly increasing, range-checked timestamps with no wrap. Bind every enabled event to the corresponding instruction. Verify the signed multiset equality `initial + produced = consumed + final` with exact event multiplicities.
- Cover each location's initial and final state once in the bounded memory model. Bind the ELF image, zero initialization, inputs, outputs and halt. Preserve the same history across blocks and isolate independent runs. Document how any sparse representation covers untouched locations.

**Acceptance.** Produce a complete single-run CPU proof and verify it in a separate process. Test aliases, repeated reads, writes, x0, and load-after-store. Reject stale values, forged initialization, missing or duplicated events, incorrect timestamps, cross-run mixing and incorrect outputs.

## Phase 5 — Parallel block proving and replay

- Generate checkpoints of the PC, registers, logical clock, input cursor and needed memory values and timestamps. Use page versions, deltas or bounded replay logs. Treat checkpoints as private prover hints. Enforce continuity through the proof.
- Keep first execution of a dependent run sequential where necessary. Parallelize independent runs immediately and prove checkpointed blocks concurrently. Enforce adjacent PC, clock and state continuity, correct run boundaries, final halt and inert padding.
- Reuse ordered binary-tree reductions for hashes, test messages and table histograms. Preserve deterministic order for one block and odd counts. Regenerate exactly the committed values with fresh per-proof randomness reused only for the corresponding replayed rows. Keep private state out of public artifacts.

**Acceptance.** Test single and multiple runs, including odd block counts, final partial blocks and a write read in a later block. Compare one and eight workers under fixed test-only randomness. Reject reordered, omitted and duplicated blocks, broken state continuity and mixed run IDs. Verify fresh serialized proofs independently.

## Phase 6 — WebGPU and bounded memory

- Stream all four passes. Reuse Dawn transforms, hashing, reductions and opening kernels. Implement batched reciprocal generation and compare against CPU field arithmetic. Preserve the dependency between commitments and challenges.
- Bound CPU producer slots, pending GPU uploads, resident scratch space, checkpoints, histories, table storage and proof I/O. Start with eight workers and a bounded upload window. Size the window by actual bytes. When necessary stream proof data and use private temporary storage under the ignored build directory.
- Recalculate packing using the actual RISC-V row counts from both commitments and the actual proof format. Start with blocks of 256, 512, 1,024 and 2,048 instructions and packings of 8,192, 16,384 and 32,768. Compare viable choices and refine as needed. Minimize serialized proof size under the memory budget.

**Acceptance.** On actual Metal hardware, compare CPU and GPU commitments, all test vectors and sampled openings using identical test inputs and test-only randomness. Verify both kinds of proofs with a fresh CPU verifier. Test more blocks than the upload window. Measure peak footprint and maximum RSS for the complete prover including self-check and serialization. Both must be strictly below 2,000,000,000 bytes. Do not add overlapping memory counters together. Isolate the independent verifier from this measurement. If necessary, reduce retained state and repeat.

## Phase 7 — Complete RV32I and RV32M, then benchmark

- Finish the full [RV32I base ISA](https://docs.riscv.org/reference/isa/v20240411/unpriv/rv32.html) and [M extension](https://docs.riscv.org/reference/isa/v20240411/unpriv/m-st-ext.html) in the declared execution environment. Cover all instruction variants in decoding, emulation and proof constraints. Include subword memory operations, sign extension, FENCE, ECALL/EBREAK behavior, multiply-high variants, signed and unsigned division, remainder, division by zero and signed overflow. Document alignment, traps and any unsupported extensions.
- Maintain an instruction coverage matrix linking each instruction to its execution and proof tests. Use an independent reference implementation or independently derived vectors. Record missing external tools honestly. Unsupported instructions must fail explicitly.
- Run the vector-sum/XOR loop at 100,000, 1,000,000 and 10,000,000 retired instructions and test independent batches of 100, 200 and 500 executions of the same ELF. Use a documented fixed per-run workload for the latter. Report active instructions separately from padding. Preflight disk and working memory. Stream or partition internal work as necessary while retaining a single verified proof per requested case.
- Measure CPU and WebGPU performance under equivalent inputs. Record emulation and preprocessing, each proving pass, full command, instructions per second, lookup and constraint counts, proof bytes, verifier time, peak footprint, RSS, packing, block size, hardware and build configuration. Report actual run counts and compare against the eight-worker CPU baseline. Include both successful and resource-limited attempts.

**Acceptance.** All supported instructions have functional and proof coverage. Both full CTest suites and edit-distance regressions pass. All reported successful benchmark proofs independently verify. The measured prover stays below the memory ceiling. Publish results locally in a reproducible Markdown report and CSV with exact commands. Identify unmeasured workloads and unmet requirements explicitly and leave incomplete phases open.

## Final completion check

Check all seven milestones against their evidence. Review tracked and untracked changes. Give one final report with changed components, build and reproduction commands, coverage, measured throughput, memory and size tradeoffs, and unresolved limitations. Include the status of protocol composition, masking and review. Do not claim production readiness or transfer security guarantees or performance from a different system.
