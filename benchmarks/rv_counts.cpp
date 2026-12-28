// SPDX-License-Identifier: Apache-2.0
// Account for a single run of the same vector loop as riscv_batch fixture.
// The public shapes determine storage. One streaming emulation counts live
// ports, which can be disabled even though their query triples still exist.
#include <zkp/rv/ntt.hpp>
#include <zkp/rv/trace.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <iomanip>
#include <iostream>
#include <map>
#include <string_view>

using namespace ligero::vm::zkp::rv;

namespace {
constexpr uint64_t samples = 192;
constexpr uint32_t history = 101, boundary = 102;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Cost {
    uint64_t wires, products, queries;
    // A logical query contributes one triple per independent LogUp challenge.
    uint64_t aux_triples() const { return lookup_repetitions * queries; }
    uint64_t fields() const { return wires + 3 * (products + aux_triples()); }
    uint64_t frame_bytes() const { return sizeof(F) * (1 + wires + 3*products + 2*aux_triples()); }
};

Cost cost(const Shape& s) { return {s.wires, s.products, s.queries.size()}; }

void emit_cost(Cost c) {
    std::cout << "{\"wires\":" << c.wires << ",\"base_products\":" << c.products
              << ",\"base_fields\":" << c.wires + 3*c.products
              << ",\"queries\":" << c.queries << ",\"aux_fields\":" << 3*c.aux_triples()
              << ",\"fields\":" << c.fields() << '}';
}

void report(uint32_t steps, uint32_t block, uint32_t k, uint32_t limb, uint32_t range_limb) {
    check(steps >= 11 && steps <= UINT32_MAX / 4, "Unsupported loop length");
    check(std::has_single_bit(k) && k > samples && k <= 131072, "Unsupported packing");
    const auto program = parse_elf(loop_elf(steps));
    constexpr uint32_t input = 17;
    const std::array runs{Run{input, loop_output(steps, input)}};
    const Trace trace(program, runs, steps, block, limb, range_limb);
    const auto& body = trace.job.families.at(0);
    const auto& endpoint = trace.job.families.at(1).shape;
    const uint64_t blocks = body.count, slots = blocks*block;
    const uint64_t tables = trace.job.tables.size();
    const Cost frame = cost(body.shape), state = cost(endpoint);

    // Differentiate the shape at block sizes 1 and 2. Partial blocks add one
    // bound check (a product) to the common block shape, even in full blocks.
    auto probe = [&](uint32_t size) {
        const Trace t(program, runs, steps, size, limb, range_limb);
        return cost(t.job.families.at(0).shape);
    };
    const Cost a = probe(1), b = probe(2);
    const Cost slot{b.wires - a.wires, b.products - a.products - (steps % 2),
                    b.queries - a.queries};
    const Cost fixed{a.wires - slot.wires, a.products - slot.products + (steps % block != 0),
                     a.queries - slot.queries};
    check(frame.wires == block*slot.wires + fixed.wires &&
          frame.products == block*slot.products + fixed.products &&
          frame.queries == block*slot.queries + fixed.queries, "Nonuniform instruction shape");

    struct Tag {
        uint64_t per_slot{}, per_block{}, endpoints{}, entries{};
    };
    std::map<uint32_t, Tag> tags;
    for (auto tag : trace.job.tables.tags) ++tags[tag].entries;
    for (auto q : body.shape.queries) {
        check((q.enabled != UINT32_MAX) == (q.tag == history), "Unexpected gated query");
        ++tags[q.tag].per_block;
    }
    for (auto q : endpoint.queries) {
        check(q.enabled == UINT32_MAX, "Unexpected gated endpoint");
        ++tags[q.tag].endpoints;
    }
    uint64_t member = 0, range = 0;
    for (auto& [id, tag] : tags) {
        if (id == boundary) continue;
        check(tag.per_block % block == 0, "Nonuniform query shape");
        tag.per_slot = tag.per_block / block;
        if (id != history) member += tag.per_slot;
        if (id >= 1 && id <= 13) range += tag.per_slot;
    }
    const auto bits = std::bit_width(4 * steps);
    const uint64_t gap_ranges = 4 * ((bits + range_limb - 1) / range_limb);
    check(gap_ranges <= range && member + tags[history].per_slot == slot.queries &&
          tags[history].per_slot == 8 && tags[boundary].per_block == fixed.queries,
          "Unexpected history shape");

    auto cpu = initial(program, input);
    uint64_t rs1 = 0, rs2 = 0, rd = 0, ram = 0;
    while (cpu.clock < steps && !cpu.halted) {
        const auto d = step(program, cpu).ins;
        rs1 += d.reads1();
        rs2 += d.reads2();
        rd += d.writes() && d.rd != 0;
        ram += d.load() || d.store();
    }
    check(cpu.halted && cpu.clock == steps && cpu.regs[10] == runs[0].output,
          "Loop reference mismatch");
    const uint64_t active = 2 * (rs1 + rs2 + rd + ram);
    const uint64_t disabled = tags[history].per_slot*slots - active;
    const uint64_t queries = blocks*frame.queries + state.queries;
    const uint64_t fields = blocks*frame.fields() + state.fields() + tables;
    const uint64_t products = blocks*frame.products + state.products;
    const auto equations = [](const Shape& s) {
        return s.ends.size() + s.bindings.size() + 2*lookup_repetitions*s.queries.size();
    };
    const auto rows = [&](uint64_t n) { return (n + k-samples-1)/(k-samples); };
    const auto base_rows = [&](Cost c) { return rows(c.wires) + 3*rows(c.products); };
    const auto aux_rows = [&](Cost c) { return 3*rows(c.aux_triples()); };
    const uint64_t base = blocks*base_rows(frame) + base_rows(state) + rows(tables);
    const uint64_t aux = blocks*aux_rows(frame) + aux_rows(state);
    const uint64_t template_bytes = test_repetitions * sizeof(F) * 4 * k *
        std::max(base_rows(frame) + aux_rows(frame), base_rows(state) + aux_rows(state));
    const uint64_t fixed_bytes = 80 + sizeof(F)*(test_rows*4*k + samples*(base + aux + test_rows));
    const uint64_t occupied = (base + aux) * k;
    const uint64_t random_tail = (base + aux) * samples;

    std::cout << std::setprecision(14)
              << "{\n  \"retired\":" << steps << ",\"block\":" << block << ",\"blocks\":" << blocks
              << ",\"packing\":" << k << ",\"limb\":" << limb << ",\"range_limb\":" << range_limb << ",\"slots\":" << slots
              << ",\"padding\":" << slots - steps << ",\n  \"slot\":";
    emit_cost(slot);
    std::cout << ",\n  \"block_overhead\":";
    emit_cost(fixed);
    std::cout << ",\n  \"endpoints\":";
    emit_cost(state);
    std::cout << ",\n  \"padding_fields\":" << (slots - steps)*slot.fields()
              << ",\"padding_queries\":" << (slots - steps)*slot.queries
              << ",\"multiplicity_fields\":" << tables
              << ",\n  \"gap_bits\":" << bits << ",\"gap_ranges_per_slot\":" << gap_ranges
              << ",\"other_ranges_per_slot\":" << range - gap_ranges
              << ",\"table_lookups_per_slot\":" << member
              << ",\n  \"ports\":{\"rs1\":" << rs1 << ",\"rs2\":" << rs2 << ",\"rd\":" << rd
              << ",\"ram\":" << ram << "},\n  \"history_events\":{\"enabled\":" << active
              << ",\"disabled_retired\":" << steps*tags[history].per_slot - active
              << ",\"disabled_padding\":" << (slots-steps)*tags[history].per_slot
              << ",\"disabled_total\":" << disabled << "},\n  \"by_tag\":{";
    bool first = true;
    for (auto [id, tag] : tags) {
        auto total = tag.per_block*blocks + tag.endpoints;
        std::cout << (first ? "\n" : ",\n") << "    \"" << id
                  << "\":{\"per_slot\":" << tag.per_slot
                  << ",\"per_block\":" << tag.per_block << ",\"endpoints\":" << tag.endpoints
                  << ",\"entries\":" << tag.entries << ",\"queries\":" << total
                  << ",\"enabled\":" << total - (id == history ? disabled : 0) << '}';
        first = false;
    }
    std::cout << "\n  },\n  \"queries\":" << queries << ",\"enabled_queries\":" << queries - disabled
              << ",\"fields\":" << fields << ",\"triples\":" << products + lookup_repetitions*queries
              << ",\"equations\":" << blocks*equations(body.shape) + equations(endpoint)
              << ",\n  \"fields_per_retired\":" << double(fields)/steps
              << ",\"queries_per_retired\":" << double(queries)/steps
              << ",\"enabled_queries_per_retired\":" << double(queries-disabled)/steps
              << ",\n  \"base_rows\":" << base+test_rows << ",\"aux_rows\":" << aux
              << ",\"field_bytes\":" << sizeof(F) << ",\"test_rows\":" << test_rows
              << ",\"lookup_repetitions\":" << lookup_repetitions
              << ",\"template_bytes\":" << template_bytes
              << ",\"frame_bytes\":" << std::max(frame.frame_bytes(), state.frame_bytes())
              << ",\"fixed_bytes\":" << fixed_bytes
              << ",\"message_fields_excluding_masks\":" << occupied
              << ",\"random_tail_fields\":" << random_tail
              << ",\"unused_fields\":" << occupied-random_tail-fields
              << ",\"mask_input_fields\":" << test_repetitions*5ULL*k
              << ",\"encoded_fields_per_full_pass\":" << 4*(base+aux+test_rows)*k << "\n}\n";
}
} // namespace

int main(int argc, char** argv) try {
    std::map<std::string_view, uint32_t> opts;
    for (int i = 1; i < argc; i += 2) {
        check(i+1 < argc, "Missing argument value");
        std::string_view s = argv[i+1];
        uint32_t value;
        const auto [end, error] = std::from_chars(s.begin(), s.end(), value);
        check(error == std::errc{} && end == s.end(), "Expected unsigned integer");
        check(opts.emplace(argv[i], value).second, "Duplicate argument");
    }
    check(opts.size() == 4 + opts.contains("--range-limb") && opts.contains("--steps") && opts.contains("--packing") &&
          opts.contains("--limb") && opts.contains("--block"),
          "usage: rv_counts --steps 10000000 --block 3444 --packing 131072 --limb 8 [--range-limb 8|13]");
    report(opts.at("--steps"), opts.at("--block"), opts.at("--packing"), opts.at("--limb"),
           opts.contains("--range-limb") ? opts.at("--range-limb") : 8);
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
