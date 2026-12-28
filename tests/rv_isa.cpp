// SPDX-License-Identifier: Apache-2.0
#include "rv_vectors.hpp"

#include <zkp/rv/isa.hpp>
#include <iostream>
#include <random>

using namespace ligero::vm::zkp::rv;
using namespace ligero::vm::zkp::rv::test;
using enum Op;

namespace {

Step sample(Op op, uint32_t a, uint32_t b, uint32_t data = 0x80ff0123) {
    const auto p = parse_elf(make_elf(std::array{word(FENCE), word(op), word(FENCE), word(ECALL)},
                                      std::array{data}));
    auto state = initial(p, 0);
    state.pc += 4;
    state.regs[1] = a;
    state.regs[2] = b;
    if (op == EBREAK) {
        Step s{0, state.pc, state.pc + 4};
        s.active = true;
        s.ins = p.fetch(s.pc);
        return s; // fabricated retirement of a trapping instruction must fail
    }
    return step(p, state);
}

struct Fixture {
    Ops ops;
    unsigned limb;
    Shape shape;
    Tables tables;

    Frame build(const Step& s, Shape* layout = nullptr) {
        Frame f;
        Circuit c(layout, tables, f, true, limb);
        Ports p{};
        for (size_t op = 0; op < ops.size(); ++op)
            if (ops[op]) p.sel[op] = c.bit(s.active && size_t(s.ins.op) == op);
        p.a = c.wire(s.a);
        p.b = c.wire(s.b);
        p.imm = c.wire(s.ins.imm);
        p.result = c.wire(s.result);
        p.pc = c.wire(s.pc);
        p.next_pc = c.wire(s.next_pc);
        p.addr = c.wire(s.addr);
        p.before = c.wire(s.before);
        p.after = c.wire(s.after);
        p.active = c.bit(s.active);
        constrain_isa(c, ops, p, s);
        c.finish();
        return f;
    }

    // Compile the shape with an inactive slot. Reuse that same layout to
    // check all concrete instructions, independent of data and control flow.
    explicit Fixture(Ops mask, unsigned width = 4) : ops(mask), limb(width) {
        Step padding{17, text_base, text_base};
        padding.halted = true;
        Frame f = build(padding, &shape);
        f.check(shape);
        f.check_hits(shape, tables);
        padding.next_pc += 4;
        check(padding, false);
    }

    void check(const Step& s, bool valid = true) {
        Frame f = build(s);
        try {
            f.check(shape);
            f.check_hits(shape, tables);
        } catch (const std::exception& e) {
            if (!valid) return;
            throw std::runtime_error(std::string(mnemonic(s.ins.op)) + " rejected: " + e.what());
        }
        if (!valid) throw std::runtime_error(std::string(mnemonic(s.ins.op)) + " invalid accepted");
    }

    void mutations(const Step& s) {
        check(s, s.ins.op != EBREAK);
        if (s.ins.op == EBREAK) return;
        auto bad = s;
        bad.result ^= 1;
        check(bad, false);
        bad = s;
        bad.next_pc += 4;
        check(bad, false);
        bad = s;
        bad.addr ^= 4;
        check(bad, false);
        bad = s;
        bad.after ^= 1;
        check(bad, false);
        if (!s.ins.store()) {
            bad = s;
            bad.before ^= 1;
            check(bad, false);
        }
    }
};

void matrix() {
    Ops mask;
    mask.fill(true);
    Fixture all(mask);
    for (size_t i = 0; i < mask.size(); ++i) {
        const auto op = Op(i);
        const auto d = decode(word(op));
        uint32_t a = d.load() || d.store() ? 4 : op == JALR ? text_base + 2 : 0xfffffff7;
        auto s = sample(op, a, -4u);
        all.mutations(s);
        Ops one{};
        one[i] = true;
        Fixture(one).mutations(s);
    }
    for (Op op : {LB, LBU, LH, LHU, LW, SB, SH, SW}) {
        const uint32_t width = -decode(word(op)).imm;
        for (unsigned i = 0; i < 4; i += width)
            all.mutations(sample(op, width + i, 0xdeadbeef));
        auto out = sample(op, width, 0xdeadbeef);
        out.addr += 1024;
        out.a += 1024;
        all.check(out, false);
        if (width > 1) {
            // Match the effective address and data so only alignment can fail.
            auto bad = sample(op, width, 0, 0);
            bad.addr++;
            bad.a++;
            all.check(bad, false);
        }
    }
    auto bad = sample(JALR, text_base + 2, 0);
    bad.a++;
    bad.next_pc += 2;
    all.check(bad, false);
    all.check(sample(JALR, 1, 0)); // target wraps to zero, the subsequent fetch traps
    constexpr uint32_t corners[] = {0, 1, 31, 32, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff};
    for (Op op : {BEQ, BNE, BLT, BGE, BLTU, BGEU, SLT, SLTU, ADD, SUB, SLL, SRL, SRA,
                  MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU})
        for (uint32_t a : corners)
            for (uint32_t b : corners) all.check(sample(op, a, b));
    std::mt19937 random(20261228);
    for (size_t i = 0; i < 512; ++i) {
        const auto op = Op(random() % size_t(Count));
        if (op == EBREAK || op == JALR) continue;
        auto d = decode(word(op));
        auto a = random();
        if (d.load() || d.store()) a = 4;
        auto b = random();
        all.check(sample(op, a, b, random()));
    }
}

void loop() {
    const auto program = parse_elf(loop_elf(128));
    Ops mask{};
    for (const auto& d : program.code) mask[size_t(d.op)] = true;
    for (unsigned bits : {4u, 8u}) {
        Fixture isa(mask, bits);
        for (uint32_t input : {1u, 0xffff0000u}) {
            auto state = initial(program, input);
            for (int i = 0; i < 133; ++i) isa.check(step(program, state));
        }
        std::cout << "Loop ISA slot, " << bits << "-bit logic: " << isa.shape.wires << " wires, "
                  << isa.shape.products << " products, " << isa.shape.queries.size()
                  << " lookups, " << isa.tables.size() << " public tuples\n";
    }
}

} // namespace

int main() {
    try {
        matrix();
        loop();
        std::cout << "RV32IM instruction equations passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "rv_isa: " << e.what() << '\n';
        return 1;
    }
}
