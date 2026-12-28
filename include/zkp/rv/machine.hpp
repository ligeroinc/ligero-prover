// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ligero::vm::zkp::rv {

// RV32IM, no compressed instructions. Immutable text is separate from data.
inline constexpr size_t ram_words = 256;
inline constexpr uint32_t text_base = 0x1000;
inline constexpr size_t max_code_words = 65536;

enum class Op : uint8_t {
    LUI, AUIPC, JAL, JALR, BEQ, BNE, BLT, BGE, BLTU, BGEU,
    LB, LH, LW, LBU, LHU, SB, SH, SW,
    ADDI, SLTI, SLTIU, XORI, ORI, ANDI, SLLI, SRLI, SRAI,
    ADD, SUB, SLL, SLT, SLTU, XOR, SRL, SRA, OR, AND,
    FENCE, ECALL, EBREAK,
    MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU,
    Count
};

struct Instruction {
    uint32_t word{}, imm{}; // signed immediates sign-extended, shifts use shamt
    Op op{};
    uint8_t rd{}, rs1{}, rs2{}; // unused fields normalize to zero
    bool branch() const { return op >= Op::BEQ && op <= Op::BGEU; }
    bool load() const { return op >= Op::LB && op <= Op::LHU; }
    bool store() const { return op >= Op::SB && op <= Op::SW; }
    bool reads1() const {
        return (op >= Op::JALR && op <= Op::AND) || (op >= Op::MUL && op <= Op::REMU);
    }
    bool reads2() const {
        return branch() || store() || (op >= Op::ADD && op <= Op::AND) ||
               (op >= Op::MUL && op <= Op::REMU);
    }
    // Writes denote an instruction's rd port. The machine suppresses writes to x0.
    bool writes() const {
        return op <= Op::JALR || load() || (op >= Op::ADDI && op <= Op::AND) ||
               (op >= Op::MUL && op <= Op::REMU);
    }
    bool operator==(const Instruction&) const = default;
};

using Ram = std::array<uint32_t, ram_words>;

struct Program {
    uint32_t entry{};
    std::vector<Instruction> code; // code[i] is the instruction at text_base + 4*i
    Ram initial_ram{};
    std::vector<uint8_t> elf;
    const Instruction& fetch(uint32_t pc) const;
};

struct State {
    uint32_t pc{}, clock{}; // clock counts retired instructions, including final ECALL
    std::array<uint32_t, 32> regs{};
    Ram ram{};
    bool halted{};
    bool operator==(const State&) const = default;
};

struct Step {
    uint32_t clock{}, pc{}, next_pc{}; // clock is the pre-instruction ordinal
    uint32_t a{}, b{}, result{}; // register operands, value sent to rd before x0 suppression
    uint32_t addr{}, before{}, after{}; // effective byte address and aligned RAM words
    Instruction ins{};
    bool active{}, halted{}; // halted is the post-instruction flag
    bool operator==(const Step&) const = default;
};

struct Trap : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string_view mnemonic(Op);
Instruction decode(uint32_t word);
Program load_elf(const std::string& path);
Program parse_elf(std::span<const uint8_t> bytes);
State initial(const Program&, uint32_t input);
// A retired ECALL keeps its own PC. Later steps are inactive and freeze the state.
Step step(const Program&, State&);
State execute(const Program&, uint32_t input, uint32_t max_steps);

// Generate an ELF for tests and small local guests. The initial data image
// starts at address zero, with implicit zero fill through the rest of RAM.
std::vector<uint8_t> make_elf(std::span<const uint32_t> words,
                              std::span<const uint32_t> data = {});

// A self-contained vector sum/XOR fixture and its independent native result.
std::vector<uint8_t> loop_elf(uint32_t steps);
uint32_t loop_output(uint32_t steps, uint32_t input);

} // namespace ligero::vm::zkp::rv
