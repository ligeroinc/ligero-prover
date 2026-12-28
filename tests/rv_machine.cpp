// SPDX-License-Identifier: Apache-2.0
#include "rv_vectors.hpp"

#include <iostream>

using namespace ligero::vm::zkp::rv;
using namespace ligero::vm::zkp::rv::test;
using enum Op;

namespace {

void check(bool ok, std::string_view what) {
    if (!ok) throw std::runtime_error(std::string(what));
}

template<class Exception = Trap, class Fn>
void rejects(Fn f) {
    try { f(); }
    catch (const Exception&) { return; }
    throw std::runtime_error("Invalid input accepted");
}

Step one(Op op, uint32_t a, uint32_t b = 0) {
    const auto elf = make_elf(std::array{word(FENCE), word(op), word(FENCE), word(ECALL)},
                              std::array{0x80ffa123u});
    const auto p = parse_elf(elf);
    auto state = initial(p, 91);
    state.pc = text_base + 4;
    state.regs[1] = a;
    state.regs[2] = b;
    auto old = state;
    try {
        const auto s = step(p, state);
        check(s.ins.op == op && s.active && s.pc == old.pc && state.pc == s.next_pc &&
              !s.clock && state.clock == 1 && state.halted == (op == ECALL), mnemonic(op));
        check(s.a == (s.ins.reads1() ? a : 0) && s.b == (s.ins.reads2() ? b : 0), mnemonic(op));
        if (s.ins.writes()) old.regs[3] = s.result;
        else check(!s.result, "Unused result");
        if (s.ins.load() || s.ins.store()) {
            check(s.before == old.ram[s.addr / 4], mnemonic(op));
            if (s.ins.store()) old.ram[s.addr / 4] = s.after;
            else check(s.after == s.before, "Read changed memory");
        } else {
            check(!s.before && !s.after && !s.addr, "Unused RAM ports");
        }
        check(state.regs == old.regs && state.ram == old.ram, "Unexpected mutation");
        return s;
    } catch (const Trap&) {
        check(state == old, "Trap must not retire");
        throw;
    }
}

void vectors() {
    for (size_t i = 0; i < words.size(); ++i) {
        const auto d = decode(words[i]);
        check(d.word == words[i] && d.op == Op(i), mnemonic(Op(i)));
        check(d.rd == (d.writes() ? 3 : 0) && d.rs1 == (d.reads1() ? 1 : 0) &&
              d.rs2 == (d.reads2() ? 2 : 0), mnemonic(d.op));
    }
    constexpr uint32_t a = -9u, b = -4u;
    constexpr uint32_t immediate[] = {
        0xfffffff6, 1, 1, 8, 0xffffffff, 0xfffffff6, 0x80000000, 1, 0xffffffff
    };
    constexpr uint32_t alu[] = {
        0xfffffff3, 0xfffffffb, 0x70000000, 1, 1, 11, 15, 0xffffffff, 0xffffffff, 0xfffffff4
    };
    constexpr uint32_t m[] = {
        36, 0, 0xfffffff7, 0xfffffff3, 2, 0, 0xffffffff, 0xfffffff7
    };
    auto results = [&](Op start, std::span<const uint32_t> expected) {
        for (size_t i = 0; i < expected.size(); ++i) {
            Op op = Op(size_t(start) + i);
            check(one(op, a, b).result == expected[i], mnemonic(op));
        }
    };
    results(ADDI, immediate);
    results(ADD, alu);
    results(MUL, m);
    check(one(ADD, UINT32_MAX, 1).result == 0 && one(SUB, 0, 1).result == UINT32_MAX, "Wrap");
    check(one(SLT, a, 1).result == 1 && one(SLTU, a, 1).result == 0, "Signed SLT");
    check(one(SLL, 19, 32).result == 19 && one(SRA, 0x80000000, 63).result == UINT32_MAX,
          "Shift count modulo 32");
    check(one(DIV, 0x80000000, UINT32_MAX).result == 0x80000000 &&
          one(REM, 0x80000000, UINT32_MAX).result == 0, "Signed overflow");
    check(one(DIV, -9u, 2).result == -4u && one(REM, -9u, 2).result == -1u, "Truncation");
    for (Op op : {DIV, DIVU, REM, REMU})
        check(one(op, a, 0).result == (op <= DIVU ? UINT32_MAX : a), "Zero divisor");
    check(one(LUI, 0).result == 0xabcde000 && one(AUIPC, 0).result == 4, "Upper immediate");
    for (const auto op : {JAL, JALR}) {
        auto s = one(op, text_base + 2);
        check(s.next_pc == text_base && s.result == text_base + 8, mnemonic(op));
    }
    for (const auto op : {BEQ, BNE, BLT, BGE, BLTU, BGEU}) {
        auto taken = [=](uint32_t x, uint32_t y) {
            return one(op, x, y).next_pc == text_base + 12;
        };
        check(taken(a, 1) == (op == BNE || op == BLT || op == BGEU), mnemonic(op));
        check(taken(1, a) == (op == BNE || op == BGE || op == BLTU), mnemonic(op));
        check(taken(a, a) == (op == BEQ || op == BGE || op == BGEU), mnemonic(op));
    }
    check(one(LB, 4).result == 0xffffff80 && one(LBU, 4).result == 0x80, "Byte load");
    check(one(LH, 4).result == 0xffff80ff && one(LHU, 4).result == 0x80ff, "Half load");
    check(one(LW, 4).result == 0x80ffa123 && one(LW, 1024).result == 0, "Word load");
    check(one(SB, 2, b).after == 0x80fffc23 && one(SH, 4, b).after == 0xfffca123 &&
          one(SW, 4, b).after == b, "Stores");
    check(one(FENCE, 0).next_pc == text_base + 8 && one(ECALL, 0).halted, "Fence and halt");
}

void guests() {
    // addi a0,a0,7 / addi x0,a0,3 / sw a0,0(zero) / lw a0,0(zero) / ecall
    const auto p = parse_elf(make_elf(std::array<uint32_t, 5>{
        0x00750513, 0x00350013, 0x00a02023, 0x00002503, 0x00000073}));
    auto st = initial(p, 11);
    for (uint32_t i = 0; i < 5; ++i) {
        auto s = step(p, st);
        check(s.clock == i && s.pc == text_base + 4 * i && s.active && s.halted == (i == 4),
              "Straight-line trace");
        check(!st.regs[0] && st.regs[10] == 18 && st.ram[0] == (i >= 2 ? 18u : 0u),
              "Straight-line state");
    }
    check(execute(p, 11, 5) == st, "Exact step bound");
    const State final = st;
    Step padding{5, final.pc, final.pc};
    padding.halted = true;
    check(step(p, st) == padding && st == final, "Inactive trace");
    rejects([&] { execute(p, 11, 4); });
    rejects([&] { execute(p, 11, 0); });
    for (uint32_t n : {11, 32, 64, 128, 100000, 1000000, 10000000}) {
        const auto guest = parse_elf(loop_elf(n));
        for (uint32_t seed : {0xdeadbeefu, 91u}) {
            auto s = initial(guest, seed);
            for (unsigned i = 0; i < 5; ++i) step(guest, s);
            auto replay = s;
            for (unsigned i = 0; i < 6; ++i)
                check(step(guest, s) == step(guest, replay), "Checkpoint replay");
            check(s == replay, "Checkpoint state");
            while (!s.halted && s.clock < n) step(guest, s);
            check(s.clock == n && s.halted && s.regs[10] == loop_output(n, seed), "Loop");
        }
    }
}

void mappings_and_alignment() {
    // A one-byte initialized region at address 5 with three bytes of BSS.
    auto data = make_elf(std::array{word(ECALL)}, std::array{0x89abcdefu});
    data[92] = 5;   // p_vaddr
    data[100] = 1;  // p_filesz
    data[104] = 4;  // p_memsz, little endian
    data[105] = 0;
    data[112] = 1;  // p_align
    auto program = parse_elf(data);
    Ram expected{};
    expected[1] = 0xef00;
    check(program.initial_ram == expected, "Byte placement and zero fill");
    // Duplicate the same RW header and fix all shifted file offsets.
    const auto header = std::vector<uint8_t>(data.begin() + 84, data.begin() + 116);
    data.insert(data.begin() + 116, header.begin(), header.end());
    data[44] = 3;
    for (size_t at : {56, 88, 120}) data[at] += 32;
    rejects<std::invalid_argument>([&] { parse_elf(data); });
    data[124] = 9; // adjacent segment
    expected[2] = 0xef00;
    check(parse_elf(data).initial_ram == expected, "Adjacent data mappings");

    // beq x1,x2,+2 has a misaligned target, checked only on a taken branch.
    const auto branch = parse_elf(make_elf(std::array{0x00208163u, word(ECALL)}));
    auto st = initial(branch, 0);
    const auto start = st;
    rejects([&] { step(branch, st); });
    check(st == start, "Taken branch trap");
    st.regs[1] = 1;
    check(step(branch, st).next_pc == text_base + 4, "Untaken misaligned branch");
}

void invalid() {
    rejects([] { one(EBREAK, 0); });
    rejects([] { one(JALR, text_base + 3); });
    rejects([] { one(SH, 3); });
    rejects([] { one(LW, 6); });
    rejects([] { one(LB, 0); });
    rejects([] { one(SW, 1028); });
    const auto p = parse_elf(make_elf(std::array{word(FENCE)}));
    rejects([&] { execute(p, 0, 2); });
    for (uint32_t pc : {0u, text_base - 4, text_base + 2, text_base + 4, UINT32_MAX})
        rejects([&] { p.fetch(pc); });
    auto state = initial(p, 0);
    state.clock = UINT32_MAX;
    rejects([&] { step(p, state); });
    for (uint32_t bad : {0u, 0x1u, 0x02001013u, 0x02005013u, 0x40007033u,
                         0x00002063u, 0x00003003u, 0x00003023u, 0x0000100fu,
                         0x00001067u, 0x00200073u, 0x00001073u, 0xffffffffu})
        rejects<std::invalid_argument>([&] { decode(bad); });
    rejects<std::invalid_argument>([] { loop_elf(10); });
    rejects<std::invalid_argument>([] { make_elf({}); });
    const auto elf = make_elf(std::array{word(ECALL)}, std::array{0x89abcdefu});
    for (size_t n = 0; n < elf.size(); ++n)
        rejects<std::invalid_argument>([&] { parse_elf(std::span(elf).first(n)); });
    // Identification, ABI, header sizes, table extents, entry, segment flags,
    // file and memory extents, alignment, invalid instruction, non-static ELF.
    for (auto [offset, replacement] : std::array<std::pair<size_t,uint8_t>, 24>{{
            {0,0}, {4,2}, {5,2}, {6,2}, {16,3}, {18,0}, {20,2}, {24,2}, {28,0},
            {32,4}, {36,1}, {40,0}, {42,31}, {44,3}, {52,3}, {56,255}, {60,4},
            {68,8}, {72,8}, {76,7}, {80,3}, {92,1}, {108,5}, {116,0}}}) {
        auto corrupt = elf;
        corrupt[offset] = replacement;
        rejects<std::invalid_argument>([&] { parse_elf(corrupt); });
    }
}

} // namespace

int main() {
    try {
        vectors();
        guests();
        mappings_and_alignment();
        invalid();
        std::cout << "RV32IM loader, instruction vectors, bounded guests and traps passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "rv_machine: " << e.what() << '\n';
        return 1;
    }
}
