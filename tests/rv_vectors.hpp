// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <zkp/rv/machine.hpp>

namespace ligero::vm::zkp::rv::test {

// Assembled independently with llvm-mc -triple=riscv32 -mattr=+m.
// The enumeration index is the expected decoder result.
inline constexpr std::array<uint32_t, size_t(Op::Count)> words{
    0xabcde1b7, // lui x3, 0xabcde
    0xfffff197, // auipc x3, 0xfffff
    0xffdff1ef, // jal x3, -4
    0xfff081e7, // jalr x3, x1, -1
    0x00208463, // beq x1, x2, 8
    0x00209463, // bne x1, x2, 8
    0x0020c463, // blt x1, x2, 8
    0x0020d463, // bge x1, x2, 8
    0x0020e463, // bltu x1, x2, 8
    0x0020f463, // bgeu x1, x2, 8
    0xfff08183, // lb x3, -1(x1)
    0xffe09183, // lh x3, -2(x1)
    0xffc0a183, // lw x3, -4(x1)
    0xfff0c183, // lbu x3, -1(x1)
    0xffe0d183, // lhu x3, -2(x1)
    0xfe208fa3, // sb x2, -1(x1)
    0xfe209f23, // sh x2, -2(x1)
    0xfe20ae23, // sw x2, -4(x1)
    0xfff08193, // addi x3,x1,-1
    0xfff0a193, // slti x3,x1,-1
    0xfff0b193, // sltiu x3,x1,-1
    0xfff0c193, // xori x3,x1,-1
    0xfff0e193, // ori x3,x1,-1
    0xffe0f193, // andi x3,x1,-2
    0x01f09193, // slli x3,x1,31
    0x01f0d193, // srli x3,x1,31
    0x41f0d193, // srai x3,x1,31
    0x002081b3, // add x3,x1,x2
    0x402081b3, // sub x3,x1,x2
    0x002091b3, // sll x3,x1,x2
    0x0020a1b3, // slt x3,x1,x2
    0x0020b1b3, // sltu x3,x1,x2
    0x0020c1b3, // xor x3,x1,x2
    0x0020d1b3, // srl x3,x1,x2
    0x4020d1b3, // sra x3,x1,x2
    0x0020e1b3, // or x3,x1,x2
    0x0020f1b3, // and x3,x1,x2
    0x0ff0000f, // fence
    0x00000073, // ecall
    0x00100073, // ebreak
    0x022081b3, // mul x3,x1,x2
    0x022091b3, // mulh x3,x1,x2
    0x0220a1b3, // mulhsu x3,x1,x2
    0x0220b1b3, // mulhu x3,x1,x2
    0x0220c1b3, // div x3,x1,x2
    0x0220d1b3, // divu x3,x1,x2
    0x0220e1b3, // rem x3,x1,x2
    0x0220f1b3, // remu x3,x1,x2
};

constexpr uint32_t word(Op op) { return words[size_t(op)]; }

// Every retiring operation, both outcomes of every branch, and a pair of
// skipped EBREAKs. Fold x3 results into the publicly checked output register.
inline std::vector<uint8_t> coverage_elf() {
    using enum Op;
    constexpr uint32_t fold = 0x00354533; // xor a0,a0,x3
    std::vector<uint32_t> code{
        word(LUI), fold, word(AUIPC), fold,
        0x008001ef, word(EBREAK), fold, // jal x3,+8
        0x00000097, 0x01208093,         // auipc x1,0 / addi x1,x1,18
        word(JALR), word(EBREAK), fold, // jalr x3,-1(x1)
        0x00100093                      // addi x1,x0,1
    };
    for (uint32_t x2 : {0x00100113u, 0x00200113u}) { // x2=1 and x2=2
        code.push_back(x2);
        for (Op op : {BEQ, BNE, BLT, BGE, BLTU, BGEU}) {
            code.push_back(word(op));
            code.push_back(0x00000013); // addi x0,x0,0
        }
    }
    auto accumulate = [&](Op op) {
        code.push_back(word(op));
        code.push_back(fold);
    };
    code.insert(code.end(), {0x00400093, 0xffc00113}); // x1=4 and x2=-4
    for (Op op : {LB, LH, LW, LBU, LHU}) accumulate(op);
    for (Op op : {SB, SH, SW}) {
        code.push_back(word(op));
        accumulate(LW);
    }
    code.push_back(0xff700093); // x1=-9
    for (size_t i = size_t(ADDI); i <= size_t(AND); ++i) accumulate(Op(i));
    for (size_t i = size_t(MUL); i <= size_t(REMU); ++i) accumulate(Op(i));
    code.push_back(0x800000b7); // x1=INT32_MIN
    for (uint32_t x2 : {0xfff00113u, 0x00000113u}) { // x2=-1 and x2=0
        code.push_back(x2);
        for (Op op : {DIV, DIVU, REM, REMU}) accumulate(op);
    }
    code.insert(code.end(), {word(FENCE), word(ECALL)});
    return make_elf(code, std::array{0x80ffa123u});
}

} // namespace ligero::vm::zkp::rv::test
