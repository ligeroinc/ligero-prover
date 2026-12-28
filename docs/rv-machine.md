# The RV32IM guest

The execution environment is a single little-endian RV32IM hart with fixed-width instructions and naturally aligned data accesses. Its public interface is one 32-bit input and one 32-bit output per run. The [loader and emulator](../src/rv_machine.cpp) and [instruction equations](../src/rv_isa.cpp) implement the integer instructions specified by the [RV32I base ISA](https://docs.riscv.org/reference/isa/v20240411/unpriv/rv32.html) and the [M extension](https://docs.riscv.org/reference/isa/v20240411/unpriv/m-st-ext.html). This environment has no operating system, CSRs, interrupts, compressed instructions, floating point, devices, atomics or self-modifying code.

## ELF and state

- Supply a static ELF32 executable with little-endian encoding, EM_RISCV, zero processor flags and a 32-bit aligned entry point inside text. The file is bounded at 16 MiB. The loader validates table bounds and segment extents before reading their contents. It does not apply relocations. Virtual addresses define the memory map.
- One RX load segment starts at `0x1000` and contains 1 to 65,536 whole instructions. Its entire contents must be present in the file. All instructions are decoded during loading, including unreachable ones. Executing data, reading text as data and stores to text trap. The loader rejects unsupported instruction encodings.
- Data RAM contains 256 words at byte addresses 0 through 1023. Nonoverlapping RW load segments within that range initialize bytes, with zero fill for BSS and all unmapped RAM bytes. The program may also omit its data segment. Unaligned accesses and accesses outside RAM trap. Segment alignment, when greater than one, must be a power of two with congruent virtual address and file offset.
- The loader ignores null, note, program header, RISC-V attributes and non-executable GNU stack metadata. It rejects other segment types, including interpreters and dynamic linking. It bounds-checks the optional section header table and ignores section contents. Extended header counts are unsupported.
- At entry, `a0` (x10) holds the public input. All other registers, including the stack pointer, are zero. A guest needing a stack must initialize it within RAM. The clock starts at zero. Reads from x0 yield zero and writes to x0 are discarded, including writes with a nonzero computed result.
- ECALL retires as a successful halt and keeps its PC. The final `a0` is the public output. EBREAK traps before retirement. FENCE orders a single hart with no devices and has no architectural effect beyond sequential advancement. FENCE.I and other extension encodings are unsupported.
- A trap prevents a successful run. A misaligned jump or taken branch traps on the transfer. An aligned jump outside text traps on the next fetch. An untaken branch uses the sequential PC. JALR clears bit zero before the alignment check. All integer arithmetic wraps modulo 2³². The M extension uses its defined division-by-zero and signed-overflow results.
- An active slot retires exactly one instruction. The last ECALL counts against the step bound. Missing the bound traps. Inactive slots after ECALL preserve PC, clock, halted state, registers and RAM and carry no register or memory events.

[State and Step](../include/zkp/rv/machine.hpp) are in-memory C++ values. A Step carries the pre-instruction ordinal and PC, next PC, decoded instruction, source words, candidate destination, memory address, before/after aligned memory words and active/halted flags. Unused operands and port values are zero. The block supplies run identity. The emulator stores no per-step state copies. Copying State at a block boundary is sufficient for deterministic execution replay. The [prover checkpoint](../include/zkp/rv/trace.hpp) also saves event timestamps.

## Guest fixtures

`make_elf(words, data)` emits a complete ELF from 32-bit instruction and data words. `loop_elf(n)` emits an ELF that retires exactly n instructions for any input when n is at least 11. The same bytes work for every seed at a given length.

1. LUI and ADDI set the loop count to `(n - 3) / 8` using integer division.
2. Each round executes LW, ADD, XOR, SW, ADDI, ANDI, ADDI and BNE. It reads one RAM lane, computes `a0 = (a0 + lane) ^ lane`, writes the new value back, advances a circular pointer by four bytes and decrements the loop count.
3. The tail executes `(n - 3) % 8` ADDI instructions targeting x0 and one ECALL.

The initial 256 words are `0x9e3779b9 * (i + 1)` modulo 2³². `loop_output(n, input)` is an independent native loop over this image. The machine test compares both the output and retired count at 11, 32, 64, 128, 100,000, 1,000,000 and 10,000,000 instructions using two seeds at each length.

## Instruction equations

The public set of decoded opcodes controls which groups the builder emits. The ROM lookup binds each active PC, word, operand indices, normalized immediate, control flags and opcode selectors. Each concrete slot uses the same equations as an inactive slot compiled from that set. A selected contribution determines the destination, with the combined expression forcing a zero destination for non-writing slots. The [trace relation](../src/rv_trace.cpp) binds activity, halt, register events and memory events. It suppresses the destination event for x0.

- Each result has a 32-bit range check. The initial registers and RAM are public words. The ordered event relation carries them forward through reads, register writes of checked results, word stores of register values, and partial stores assembled from checked bytes. This induction supplies 32-bit input ranges to the instruction equations. The instruction equations rely on the event and ROM relations for these conditions.
- Addition and PC transitions use a carry bit. Unsigned comparison uses a borrow and a bounded difference. Signed comparison adjusts the borrow by the difference of the sign bits. An equality test checks the product of a difference and its inverse witness, with a zero case that forces the difference to vanish.
- One limb-wise XOR table also supplies AND and OR through `2 * AND = a + b - XOR` and `2 * OR = a + b + XOR`. The result equation is doubled. A 4-bit table has 256 entries and eight queries per word. An 8-bit table has 65,536 entries and four queries per word.
- Five shift-count bits select a power of two. Left shifts use a low/high decomposition. Right shifts use a quotient and a remainder strictly below that power. Arithmetic shifts fill the high bits when the operand is negative.
- The memory port checks address wraparound, a bounded eight-bit word index and the legal low address bits for each width. Partial accesses decompose the aligned word into bytes. Loads select the lane and extend it. Stores replace exactly the selected lane. The same word index keys RAM history.
- Multiplication splits the unsigned product into checked low and high words and applies signed high-word corrections. For Goldilocks, a nonzero check on `2^32 − 1 − high` excludes the impossible high word 0xffffffff. This keeps the full unsigned decomposition below the field modulus. Division checks a quotient and remainder on magnitudes and restores signs. For a nonzero divisor a bounded slack proves the remainder is smaller than the divisor. A zero divisor forces the dividend as remainder and all ones as quotient. Signed overflow at INT32_MIN divided by −1 yields INT32_MIN and a zero remainder.

## Coverage matrix

[Decoder vectors](../tests/rv_vectors.hpp) are independent RV32 words assembled with LLVM 23.1.4 using `llvm-mc -triple=riscv32 -mattr=+m`. Each word carries the assembly in its comment. [Machine tests](../tests/rv_machine.cpp) compare the decoder and execution against expected values and exceptions. [ISA tests](../tests/rv_isa.cpp) apply valid and altered slots to a common layout and single-opcode layouts, checking local equations and public lookup hits. These include both logic widths, fixed edge cases and deterministic randomized examples.

[The proof test](../tests/rv_coverage.cpp) uses `coverage_elf()` from the vector header. It checks 47 independently derived writes into x3 and folds them into the final output by XOR. It checks that all 47 retiring opcodes ran and both outcomes of all six branch instructions occurred. Its 128 instructions span four blocks with 4-bit logic and packing 1,024. The two EBREAKs are in the ROM behind taken jumps and cannot retire in a successful proof.

| Instructions | Machine tests | Local equation tests | Serialized CPU proof |
| --- | --- | --- | --- |
| LUI, AUIPC | `vectors` | `matrix` | Upper immediate and PC-relative result |
| JAL, JALR | `vectors`, `invalid` | `matrix` | Two links, direct and indirect targets |
| BEQ, BNE, BLT, BGE, BLTU, BGEU | `vectors`, `guests` | `matrix`, `loop` | Taken and untaken for each opcode |
| LB, LH, LW, LBU, LHU | `vectors`, `invalid` | `matrix`, `loop` | Signed and unsigned loads |
| SB, SH, SW | `vectors`, `invalid` | `matrix`, `loop` | Word readback after each width |
| ADDI, SLTI, SLTIU, XORI, ORI, ANDI | `vectors`, `guests` | `matrix`, `loop` | Sign-extended immediates |
| SLLI, SRLI, SRAI | `vectors` | `matrix` | Shift count 31 |
| ADD, SUB, SLT, SLTU, XOR, OR, AND | `vectors` | `matrix`, `loop` | Two negative operands |
| SLL, SRL, SRA | `vectors` | `matrix` | Low five bits of −4 |
| FENCE, ECALL | `vectors`, `guests` | `matrix`, `loop` | Sequential fence and final halt |
| EBREAK | `invalid` | `matrix` rejects forged retirement | Unreachable in successful trace |
| MUL, MULH, MULHSU, MULHU | `vectors` | `matrix` | Distinct signed high words |
| DIV, DIVU, REM, REMU | `vectors` | `matrix` | Ordinary operands, signed overflow and zero divisor |

Run the compiled test in separate CPU processes from the project root with the following commands.

```sh
build/batch/rv_coverage_test prove build/batch/rv-coverage-test.proof
build/batch/rv_coverage_test verify build/batch/rv-coverage-test.proof
```

The verification path rebuilds the program, public statement and shapes. It never calls the emulator or prepares prover checkpoints. These functional checks establish coverage in the specified environment. They do not constitute a formal ISA conformance suite or a protocol review.
