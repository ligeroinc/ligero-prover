// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/protocol.hpp>
#include <zkp/rv/trace.hpp>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace ligero::vm::zkp::rv;

namespace {

constexpr std::array runs{Run{7, 8}, Run{22, 23}};
constexpr uint32_t steps = 5, block = 2;
constexpr Options options{512, 8, false};
constexpr Options cpu{512, 1, false};
constexpr uint32_t rom = 100, history = 101, boundary = 102;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

const Query& query(const Shape& shape, uint32_t tag, size_t index) {
    for (const auto& q : shape.queries) {
        if (q.tag != tag) continue;
        if (index == 0) return q;
        --index;
    }
    throw std::runtime_error("Missing trace query");
}

uint32_t field(const Shape& s, const Query& q, size_t column) {
    check(column < q.end - q.start, "Invalid event field");
    return s.fields.at(q.start + column);
}

F& wire(Frame& f, uint32_t id) {
    check(id != 0 && id != UINT32_MAX, "Expected a real wire");
    return (id & 3) ? f.triples.at(3 * (id >> 2) + (id & 3) - 1)
                    : f.values.at(id >> 2);
}

// A separate verifier builds the statement and has no prepared checkpoints.
// Every damaged witness must yield a complete proof, with successful opening
// checks. Only rejection of a constraint or balance counts as a test pass.
void expect_rejection(const Job& prover, const Job& verifier,
                      const std::filesystem::path& file, std::string_view name) {
    prove(prover, options, file);
    try {
        verify(verifier, cpu, file);
    } catch (const std::runtime_error& e) {
        const std::string_view reason = e.what();
        if (reason == "linear or lookup balance failed" || reason == "quadratic test failed")
            return;
        throw;
    }
    throw std::runtime_error("Unexpected acceptance of " + std::string(name));
}

std::vector<char> bytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    check(bool(file), "Missing proof");
    return std::vector<char>(std::istreambuf_iterator<char>(file), {});
}

void exercise(const std::filesystem::path& path) {
    const auto program = parse_elf(make_elf(std::array{
        0x00150513u, // addi a0, a0, 1
        0x00a02023u, // sw a0, 0(x0)
        0x00002083u, // lw x1, 0(x0), across the first block boundary
        0x00008533u, // add a0, x1, x0
        0x00000073u  // ecall, followed by one inactive slot
    }, std::array{0x1234u}));
    Trace prover(program, runs, steps, block);
    const Trace verifier(program, runs, steps, block);
    const testing::Hooks hooks{127, {}};
    prover.prepare(1);
    testing::prove(prover.job, cpu, path, hooks);
    verify(verifier.job, cpu, path);
    const auto serial = bytes(path);
    prover.prepare(8);
    testing::prove(prover.job, options, path, hooks);
    verify(verifier.job, cpu, path);
    check(serial == bytes(path), "Worker count changed proof under fixed test randomness");

    size_t rejected = 0;
    auto damage = [&](std::string_view name, size_t family, size_t index, auto edit) {
        Job changed = prover.job;
        auto& target = changed.families.at(family);
        check(index < target.count, "Invalid frame index");
        const auto capture = target.capture;
        target.capture = [&, capture](size_t i, bool hits) {
            Frame frame = capture(i, hits);
            if (i == index) edit(target.shape, frame);
            return frame;
        };
        expect_rejection(changed, verifier.job, path, name);
        ++rejected;
    };

    damage("wrong one-hot selector", 0, 0, [](const Shape& s, Frame& f) {
        const auto& fetch = query(s, rom, 0);
        const auto first = fetch.start + 11;
        auto active = first;
        while (active < fetch.end && f.get(s.fields.at(active)).zero()) ++active;
        check(active < fetch.end && first + 1 < fetch.end, "Missing active operation");
        const auto other = active == first ? first + 1 : first;
        std::swap(wire(f, s.fields.at(active)), wire(f, s.fields.at(other)));
    });
    damage("altered ADDI result", 0, 0, [](const Shape& s, Frame& f) {
        wire(f, field(s, query(s, history, 5), 3)) += 1; // rd producer
    });
    damage("incorrect next PC", 0, 0, [](const Shape& s, Frame& f) {
        wire(f, field(s, query(s, boundary, 1), 2)) += 4;
    });
    damage("restart in padding", 0, 2, [](const Shape& s, Frame& f) {
        const auto id = field(s, query(s, rom, 1), 0);
        check((id & 3) == 1 && f.get(id).zero(), "Expected inactive bit");
        for (unsigned j = 0; j < 3; ++j) wire(f, id + j) = 1;
    });

    // A state endpoint has one initial and one terminal event per key.
    // A stale final word or time passes every local equation. Its counterpart
    // is supplied by a different block, so signed history must reject it.
    damage("stale RAM word", 1, 0, [](const Shape& s, Frame& f) {
        auto& value = wire(f, field(s, query(s, history, 2 * 32 + 1), 3));
        check(value == 8, "Wrong RAM endpoint");
        value = 0x1234;
    });
    damage("reused store timestamp", 1, 0, [](const Shape& s, Frame& f) {
        auto& time = wire(f, field(s, query(s, history, 2 * 32 + 1), 2));
        check(time == 12, "Wrong load timestamp");
        time = 8;
    });
    damage("incorrect prior timestamp", 0, 1, [](const Shape& s, Frame& f) {
        auto& time = wire(f, field(s, query(s, history, 6), 2));
        check(time == 8, "Wrong prior store timestamp");
        time = 12;
    });
    damage("forged untouched initial word", 1, 0, [](const Shape& s, Frame& f) {
        // Change both sides so the history still cancels. The ELF binding
        // must force this untouched word to zero.
        for (size_t event : {2 * 33, 2 * 33 + 1})
            wire(f, field(s, query(s, history, event), 3)) = 77;
    });
    damage("missing source read", 0, 0, [](const Shape& s, Frame& f) {
        auto& enabled = wire(f, query(s, history, 0).enabled);
        check(enabled == 1, "Expected rs1 read");
        enabled = 0;
    });
    damage("duplicate source read", 0, 0, [](const Shape& s, Frame& f) {
        // Replace the unused rs2 lane with a copy of rs1's two events.
        const auto id = query(s, history, 2).enabled;
        check(f.get(id).zero(), "Expected unused rs2 lane");
        wire(f, id) = 1;
        for (unsigned side : {0, 1}) {
            const auto& src = query(s, history, side);
            const auto& dst = query(s, history, 2 + side);
            for (size_t j = 1; j < 4; ++j)
                wire(f, field(s, dst, j)) = f.get(field(s, src, j));
        }
    });
    damage("wrong public output", 1, 0, [](const Shape& s, Frame& f) {
        wire(f, field(s, query(s, history, 2 * 10 + 1), 3)) += 1;
    });
    damage("discontinuous halt PC", 1, 0, [](const Shape& s, Frame& f) {
        wire(f, field(s, query(s, boundary, 1), 2)) += 4;
    });

    damage("omitted middle block", 0, 1, [](const Shape&, Frame& f) {
        // Keep the public dimensions. An omitted block leaves a zero frame.
        std::fill(f.values.begin(), f.values.end(), F{});
        std::fill(f.triples.begin(), f.triples.end(), F{});
        f.hits.clear();
    });
    auto replay = [&](std::string_view name, auto source, bool relabel) {
        Job changed = prover.job;
        auto& blocks = changed.families[0];
        const auto capture = blocks.capture;
        blocks.capture = [&, capture](size_t i, bool hits) {
            auto f = capture(source(i), hits);
            // A locally correct block from a different run has the same
            // block number. Bind it to run zero to isolate its history.
            if (relabel) wire(f, blocks.shape.bindings.at(0)) = blocks.bindings(i).at(0);
            return f;
        };
        expect_rejection(changed, verifier.job, path, name);
        ++rejected;
    };
    replay("reordered blocks", [](size_t i) { return i < 2 ? 1 - i : i; }, false);
    replay("duplicated block", [](size_t i) { return i == 1 ? 0 : i; }, false);
    replay("mixed run history", [](size_t i) { return i == 1 ? 4 : i; }, true);
    std::cout << rejected << " freshly proved invalid witnesses rejected\n";
}

} // namespace

int main(int argc, char** argv) try {
    const auto path = argc > 1 ? std::filesystem::path(argv[1])
                               : std::filesystem::path(argv[0]).parent_path() / "rv-adversarial.rv";
    exercise(path);
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
