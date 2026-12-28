// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/trace.hpp>
#include "rv_vectors.hpp"

#include <future>
#include <map>

using namespace ligero::vm::zkp::rv;

static void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

static void reject(auto action) {
    try {
        action();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("Expected invalid trace to be rejected");
}

using Event = std::array<uint64_t, 5>;
using Balance = std::map<Event, int>;

static void collect(Balance& balance, const Shape& shape, const Frame& frame) {
    for (const auto& q : shape.queries) {
        if (q.tag < 101 || (q.enabled != UINT32_MAX && frame.get(q.enabled).zero())) continue;
        check(q.end - q.start == 4 && (q.tag == 101 || q.tag == 102), "Event format");
        Event key{q.tag};
        for (size_t i = 0; i < 4; ++i) {
            const F& x = frame.get(shape.fields[q.start + i]);
            key[i + 1] = x.limb[0];
            check(F(key[i + 1]) == x, "Non-native event field");
        }
        if (!(balance[key] += q.sign)) balance.erase(key);
    }
}

static void validate(const Job& job) {
    Balance balance;
    for (const auto& family : job.families) {
        for (size_t i = 0; i < family.count; ++i) {
            const auto f = family.capture(i, true);
            f.check(family.shape, family.bindings(i));
            f.check_hits(family.shape, job.tables);
            collect(balance, family.shape, f);
            const auto replay = family.capture(i, false);
            check(replay.hits.empty() && replay.values == f.values && replay.triples == f.triples,
                  "Replay changed witness");
        }
    }
    check(balance.empty(), "Unbalanced histories or boundaries");
}

static void aliases() {
    const auto program = parse_elf(make_elf(std::array{
        0x00700093u, // addi x1, x0, 7
        0x001080b3u, // add  x1, x1, x1
        0x00102023u, // sw   x1, 0(x0)
        0x00002503u, // lw   a0, 0(x0)
        0x00350013u, // addi x0, a0, 3
        0x00050533u, // add  a0, a0, x0
        0x00000073u  // ecall
    }));
    const std::array runs{Run{79, 14}};
    Trace trace(program, runs, 8, 3);
    const auto& blocks = trace.job.families[0];
    const auto& endpoints = trace.job.families[1];
    reject([&] { blocks.capture(0, false); });
    trace.prepare(8);
    check(trace.retired == 7 && trace.blocks_per_run() == 3, "Incorrect padded count");
    validate(trace.job);

    const auto first = blocks.capture(0, true);
    Balance balance;
    collect(balance, blocks.shape, first);
    check(balance.at({101, 0, 1, 10, 14}) == 1, "Aliased read/write time");
    check(balance.at({101, 0, 32, 12, 14}) == 1, "Store event at boundary");
    reject([&] { first.check(blocks.shape, blocks.bindings(1)); });
    const auto rom = std::find_if(blocks.shape.queries.begin(), blocks.shape.queries.end(),
                                  [](auto q) { return q.tag == 100; });
    check(rom != blocks.shape.queries.end(), "Missing program lookup");
    for (uint32_t i : {rom->start + 2, rom->end - 1}) {
        auto corrupt = first;
        corrupt.values.at(blocks.shape.fields[i] >> 2) += 1;
        reject([&] { corrupt.check_hits(blocks.shape, trace.job.tables); });
    }

    for (size_t i = 1; i < blocks.count; ++i)
        collect(balance, blocks.shape, blocks.capture(i, false));
    const auto final = endpoints.capture(0, false);
    const auto& state = endpoints.shape;
    const auto& terminal = state.queries.at(2 + 2 * 32 + 1);
    for (size_t i = 0; i < 4; ++i) {
        auto stale = final;
        stale.values.at(state.fields[terminal.start + i] >> 2) += 1;
        Balance forged = balance;
        collect(forged, state, stale);
        check(!forged.empty(), "Forged history accepted");
    }
    collect(balance, state, final);
    check(balance.empty(), "Unbalanced run");
    collect(balance, blocks.shape, first);
    check(!balance.empty(), "Duplicated block accepted");

    reject([&] { Trace short_run(program, runs, 6, 4); short_run.prepare(1); });
    reject([&] { Trace wrong(program, std::array{Run{79, 17}}, 7, 4); wrong.prepare(1); });
    reject([&] { Trace invalid(program, runs, 0, 4); });
    reject([&] { Trace invalid(program, runs, 5, 0); });
    reject([&] { Trace invalid(program, runs, UINT32_MAX, 4); });
    reject([&] { Trace invalid(program, runs, 5, 4, 5); });
    auto altered = program;
    ++altered.code[0].imm;
    reject([&] { Trace invalid(altered, runs, 8, 3); });
}

static void independent_runs() {
    const auto program = parse_elf(make_elf(std::array{
        0x00050463u, // beq a0, x0, +8
        0x00000073u, // ecall
        0x00100513u, // addi a0, x0, 1
        0x00000073u  // ecall
    }));
    const std::array runs{Run{0, 1}, Run{1, 1}, Run{77, 77}};
    Trace trace(program, runs, 9, 4);
    trace.prepare(1);
    validate(trace.job);
    check(trace.retired == 7, "Halted slots retired");
    const auto& blocks = trace.job.families.front();
    std::vector<Frame> serial;
    for (size_t i = 0; i < blocks.count; ++i) serial.push_back(blocks.capture(i, true));
    trace.prepare(8);
    std::vector<std::future<Frame>> parallel;
    for (size_t i = 0; i < blocks.count; ++i)
        parallel.push_back(std::async(std::launch::async, blocks.capture, i, true));
    for (size_t i = 0; i < blocks.count; ++i) {
        const auto f = parallel[i].get();
        check(f.values == serial[i].values && f.triples == serial[i].triples &&
              f.hits == serial[i].hits, "Parallel replay mismatch");
    }
    reject([&] { serial[0].check(blocks.shape, blocks.bindings(trace.blocks_per_run())); });
    auto swapped = runs;
    std::swap(swapped[0], swapped[1]);
    Trace other(program, swapped, 9, 4);
    check(other.job.statement != trace.job.statement, "Run order unbound");
    check(other.job.families.front().shape.fields == blocks.shape.fields, "Dynamic layout");
}

static void subwords() {
    std::vector<uint32_t> code{
        0xf8000093, // addi x1, x0, -128
        0x001000a3, // sb x1, 1(x0)
        0x00101123, // sh x1, 2(x0)
        0x00002503, // lw a0, 0(x0)
        0x00104103, // lbu x2, 1(x0)
        0x00201183, // lh x3, 2(x0)
        0x00000073  // ecall
    };
    // Enable the full ISA shape, including every inactive selector.
    code.insert(code.end(), test::words.begin(), test::words.end());
    const auto program = parse_elf(make_elf(code, std::array{UINT32_MAX}));
    Trace trace(program, std::array{Run{0, 0xff8080ffu}}, 9, 2);
    trace.prepare(1);
    validate(trace.job);
    const auto& states = trace.job.families.back();
    Balance events;
    collect(events, states.shape, states.capture(0, false));
    check(events.at({101, 0, 2, 19, 128}) == -1, "Unsigned byte read");
    check(events.at({101, 0, 3, 23, 0xffffff80u}) == -1, "Signed halfword read");
}

static void range_limbs() {
    Tables tables;
    for (unsigned bits : {13u, 26u, 30u, 32u}) {
        auto validate_range = [&](uint64_t value) {
            Shape shape;
            Frame frame;
            Circuit c(&shape, tables, frame, true, 8, 13);
            c.range(c.wire(value), bits);
            c.finish();
            frame.check(shape);
            frame.check_hits(shape, tables);
            check(shape.queries.size() == (bits + 12) / 13, "Wrong range limb count");
            for (size_t i = 0; i < shape.queries.size(); ++i)
                check(shape.queries[i].tag == std::min(13u, bits - 13 * unsigned(i)),
                      "Incorrect range limb width");
        };
        const uint64_t limit = uint64_t{1} << bits;
        validate_range(limit - 1);
        reject([&] { validate_range(limit); });
    }
    check(tables.size() == 8192 + 16 + 64, "Expected one range table per width");

    // Derive the 26-bit timestamp shape without executing the guest.
    constexpr uint32_t steps = 10'000'000, block = 4;
    const auto loop = parse_elf(loop_elf(steps));
    const std::array runs{Run{0, 0}};
    Trace original(loop, runs, steps, block);
    Trace bytes(loop, runs, steps, block, 8, 8);
    Trace wide(loop, runs, steps, block, 8, 13);
    reject([&] { Trace invalid(loop, runs, steps, block, 8, 12); });
    check(original.job.statement == bytes.job.statement, "Default statement changed");
    check(original.job.statement != wide.job.statement, "Range width unbound");
    const auto& a = original.job.families.front().shape;
    const auto& b = wide.job.families.front().shape;
    // Save two limbs on each of four gaps, one on PC and one on result.
    check(a.wires == b.wires + 10 * block && a.products == b.products &&
          a.queries.size() == b.queries.size() + 10 * block, "Unexpected range savings");
}

int main() {
    aliases();
    subwords();
    independent_runs();
    range_limbs();
    const auto loop = parse_elf(loop_elf(35));
    for (unsigned limb : {4, 8}) {
        for (unsigned range_limb : {8, 13}) {
            Trace trace(loop, std::array{Run{123, loop_output(35, 123)}}, 35, 8, limb, range_limb);
            trace.prepare(1);
            check(trace.retired == 35, "Loop count");
            validate(trace.job);
        }
    }
    // More independent blocks than the checkpoint ceiling can retain.
    // Each final state must be reconstructed from the initial state.
    const auto halt = parse_elf(make_elf(std::array{0x00000073u}));
    std::vector<Run> runs(100000, Run{3, 3});
    Trace sparse(halt, runs, 1, 1);
    check(!sparse.checkpoint_bytes(), "Expected sparse checkpoints");
    sparse.prepare(8);
    check(sparse.retired == runs.size(), "Sparse replay count");
    Balance balance;
    for (const auto& family : sparse.job.families) {
        const auto f = family.capture(runs.size() - 1, true);
        f.check(family.shape, family.bindings(runs.size() - 1));
        f.check_hits(family.shape, sparse.job.tables);
        collect(balance, family.shape, f);
    }
    check(balance.empty(), "Sparse replay history");
}
