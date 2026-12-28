// SPDX-License-Identifier: Apache-2.0
#include "rv_vectors.hpp"

#include <zkp/rv/protocol.hpp>
#include <zkp/rv/trace.hpp>
#include <iostream>

using namespace ligero::vm::zkp::rv;
using namespace ligero::vm::zkp::rv::test;
using enum Op;

namespace {

constexpr uint32_t steps = 128, input = 0x4169e275;
constexpr std::array runs{Run{input, input ^ 0xd831be30}};

void check(bool ok, std::string_view why) {
    if (!ok) throw std::runtime_error(std::string(why));
}

void check_coverage(const Program& program) {
    // Independently derived x3 writes in program order. The guest XORs each
    // into a0. A missing operation or a different calculation fails here.
    constexpr uint32_t outputs[] = {
        0xabcde000, 8, 0x1014, 0x1028,
        0xffffff80, 0xffff80ff, 0x80ffa123, 0x80, 0x80ff, 0xfcffa123, 0xfffca123, 0xfffffffc,
        0xfffffff6, 1, 1, 8, 0xffffffff, 0xfffffff6, 0x80000000, 1, 0xffffffff,
        0xfffffff3, 0xfffffffb, 0x70000000, 1, 1, 11, 15, 0xffffffff, 0xffffffff, 0xfffffff4,
        36, 0, 0xfffffff7, 0xfffffff3, 2, 0, 0xffffffff, 0xfffffff7,
        0x80000000, 0, 0, 0x80000000, 0xffffffff, 0xffffffff, 0x80000000, 0x80000000
    };
    Ops seen{}, taken{}, skipped{};
    size_t index = 0;
    auto state = initial(program, input);
    for (uint32_t i = 0; i < steps; ++i) {
        Step s = step(program, state);
        check(s.active, "Premature halt");
        const auto op = size_t(s.ins.op);
        seen[op] = true;
        if (s.ins.branch()) (s.next_pc == s.pc + 4 ? skipped : taken)[op] = true;
        if (s.ins.rd == 3) {
            check(index < std::size(outputs) && outputs[index++] == s.result, mnemonic(s.ins.op));
        }
    }
    check(state.halted && index == std::size(outputs), "Incomplete guest");
    check(state.regs[10] == runs.front().output, "Unexpected folded output");
    for (size_t op = 0; op < seen.size(); ++op) {
        check(seen[op] == (Op(op) != EBREAK), mnemonic(Op(op)));
        if (Op(op) >= BEQ && Op(op) <= BGEU) check(taken[op] && skipped[op], mnemonic(Op(op)));
    }
}

void run_prover(const std::filesystem::path& path) {
    const auto program = parse_elf(coverage_elf());
    check_coverage(program);
    Trace trace(program, runs, steps, 32, 4);
    trace.prepare(4);
    check(trace.retired == steps, "Incorrect retired count");
    const auto m = prove(trace.job, Options{1024, 4, false}, path);
    std::cout << "RV32IM coverage proof, " << m.bytes << " bytes\n";
}

void run_verifier(const std::filesystem::path& path) {
    const auto program = parse_elf(coverage_elf());
    Trace statement(program, runs, steps, 32, 4);
    verify(statement.job, Options{1024, 1, false}, path);
    std::cout << "RV32IM coverage proof verified\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view action = argc > 1 ? argv[1] : "both";
        const std::filesystem::path path = argc > 2 ? argv[2] :
            std::filesystem::path(argv[0]).parent_path() / "rv-coverage-test.proof";
        check(action == "prove" || action == "verify" || action == "both",
              "Usage: rv_coverage_test [prove|verify|both] [proof_path]");
        if (action != "verify") run_prover(path);
        if (action != "prove") run_verifier(path);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "rv_coverage: " << e.what() << '\n';
        return 1;
    }
}
