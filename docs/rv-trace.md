# RV32IM block replay and state consistency

[Trace](../src/rv_trace.cpp) constructs a public job from a validated ELF, an ordered list of public `(a0 input, a0 output)` pairs, one step bound, one block size, and a 4- or 8-bit logic table width. The ELF fixes the decoded instruction table and all 256 initial RAM words. The statement includes the environment identifier, text base, RAM size, entry point, execution parameters, original ELF bytes and run list. An optional final width word selects 13-bit range limbs. Its absence selects the original 8-bit layout. Lengths and integer fields use little-endian 32-bit encoding. The [proof protocol](../src/rv_protocol.cpp) also binds the public tables, family shapes, public wire bindings and proof parameters.

A verifier constructs the two constraint families with dummy values. It never invokes the emulator, builds checkpoints or needs the prover's input frames. Only the prover calls `Trace::prepare`. Keep the program and trace alive while using their job.

## What each family checks

1. **Blocks.** Each run has the same number of blocks, rounding up the public step bound to the next full block. For a given program all blocks share one shape. Public wires bind the run ID, zero-based block number and last-block flag. Activity starts at one. A retired ECALL clears activity and holds the PC. No slot can reactivate the machine. In a partial final block, the first excess slot must already be inactive. Subsequent inactive slots produce no register or RAM events.
2. **State endpoints.** Each run contributes its entry PC with activity one and consumes its final PC with activity zero. A successful run can therefore end only at a retired ECALL. A run may have multiple possible ECALL sites. The same family produces every initial location at time zero and consumes one final value and timestamp per location. Initial registers are zero except for the public input in x10. The final x10 and x0 values must equal the public output and zero respectively.

| Tag | Tuple | Role |
| --- | --- | --- |
| 100 | active, active × PC, raw word, rd, rs1, rs2, immediate, port flags, opcode selectors | Public instruction lookup |
| 101 | run, location, timestamp, word | Signed register and RAM history |
| 102 | run, block boundary, PC, active | Signed block continuity |

The instruction table contains a unique all-zero padding record and one active record per executable PC. Each active record fixes the decoded operands, port enables and one-hot opcode selection. The table has selector columns only for opcodes present in the ELF. Padding fetches use the zero record while the machine PC remains frozen. The [ISA constraints](../src/rv_isa.cpp) reject executed EBREAK instructions and enforce each selected instruction's semantics.

The history location space consists of register keys 0–31 and RAM keys 32–287. The ISA constrains the eight-bit word index and any legal byte offset, and the history key uses that same index plus 32. The ROM disables writes to x0. A read consumes a value and produces that same value at a new time. A write consumes the old value and produces the instruction result or updated RAM word. The signed balance is initial plus produced minus consumed minus final. Untouched locations cancel with their original time-zero records.

## Ordering and 32-bit values

For a retired slot at zero-based ordinal `t = block_number * block_size + slot`, the two register reads use timestamps `4t+1` and `4t+2`, the register write uses `4t+3`, and the RAM access uses `4t+4`. These distinct lanes also cover aliases such as `add x1, x1, x1`. The public step bound cannot exceed `UINT32_MAX / 4`. A disabled port has zero current time, previous time and gap.

Every enabled access checks `previous + gap + 1 = current` with a nonnegative gap of at most `bit_width(4 * steps)` bits. Under exact history balance, a consumed timestamp must match zero or an enabled producer's publicly numbered lane. Both timestamps and the gap are at most 32 bits, so this equation orders the two events as ordinary integers without field wrap. The unique initial record and distinct, strictly increasing access times give one chronological history per run and location. Read values and final values cannot come from another run or location.

The trace uses this history to establish 32-bit operand bounds by induction.

* Each initial value comes from a 32-bit public input, a 32-bit ELF word or zero.
* Register reads preserve their input. Every enabled register write uses the ISA's explicitly range-checked 32-bit result. Disabled read operands equal zero. Thus both source operands, including a store's data source, are 32-bit words.
* A RAM load preserves the consumed word. A whole-word store writes a register operand. A subword store replaces one byte or one aligned pair of bytes with the corresponding low bits of the source. The ISA checks the byte decomposition and the selected replacement width, so unchanged and replaced lanes each remain bytes. Disabled RAM ports are zero.
* Consequently every consumed register or RAM word and every produced RAM word is 32-bit. Repeating four separate 32-bit checks for these wires would add 16 byte lookups per instruction. The argument depends on the full signed history balance, the typed public inputs, the ISA's destination range check and the constraints on RAM writes.

These are circuit-level invariants. The research implementation relies on the surrounding commitment and lookup protocol to enforce the identities. Functional parity tests do not establish cryptographic security or privacy.

## Private replay and memory

Independent runs prepare concurrently. Within each run the first execution advances sequentially, checking successful halt and the expected output. A checkpoint contains the PC, retired count, halt flag, all registers, all RAM and each location's latest timestamp. The initial state is reconstructed directly from the public statement.

The checkpoint array has a 192 MiB payload ceiling. If all per-block checkpoints would exceed it, the prover stores every `stride`th checkpoint and deterministically advances from the nearest prior one or the initial state. The same restoration path supplies the final endpoint. Once prepared, workers can capture any block in any order. Each capture has a private state copy and reserves its frame vectors using the public shape. Later passes skip histogram collection and regenerate the identical wire values and multiplication triples.

The following sizes come from constructing the public shapes of a single 10,000,000-step loop on the Apple Silicon build. They exclude protocol buffers, other job data, allocator overhead and GPU storage. Use process-level measurements separately for peak memory.

| Block size | Wires | Products | Queries | Frame payload with hit capacity, bytes | Checkpoint payload, bytes |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 256 | 19,461 | 7,682 | 9,730 | 1,399,176 | 90,469,908 |
| 512 | 38,917 | 15,362 | 19,458 | 2,797,960 | 45,236,112 |
| 1,024 | 77,829 | 30,722 | 38,914 | 5,595,528 | 22,618,056 |
| 2,048 | 155,653 | 61,442 | 77,826 | 11,190,664 | 11,309,028 |

For reproduction, construct `Trace` with `parse_elf(loop_elf(10000000))`, one run, bound 10,000,000 and the desired block size. Read `job.families[0].shape`. The frame payload in bytes is `32 * (1 + wires + 3 * products) + 4 * queries.size()`. The checkpoint payload is `checkpoint_bytes()`. Neither calculation requires executing the guest.

## Focused checks

From the worktree root, with the CPU build configured, run

```sh
cmake --build build/batch --target rv_field_test rv_trace_test --parallel 4
ctest --test-dir build/batch -R '^rv_(field|trace)$' --output-on-failure
```

[Field tests](../tests/rv_field.cpp) compare compact field arithmetic and both message lengths against GMP. [Trace tests](../tests/rv_trace.cpp) check exact signed event balances, instruction table hits, mutation rejection, a cross-block memory alias, subword stores and loads, partial blocks, different halt sites, both logic table widths, concurrent replay and sparse checkpoint regeneration.
