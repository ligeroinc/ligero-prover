// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/trace.hpp>

#include <atomic>
#include <bit>
#include <future>

namespace ligero::vm::zkp::rv {
namespace {

constexpr uint32_t rom_tag = 100;
constexpr uint32_t history_tag = 101;
constexpr uint32_t boundary_tag = 102;
constexpr size_t checkpoint_budget = size_t{192} << 20;
constexpr uint32_t output_register = 10;

// Lookup row zero denotes an inactive instruction. Every active PC has one
// exact decoded tuple. The last columns are one-hot over this ELF's opcodes.
enum Column { active, pc, word, rd, rs1, rs2, imm, read1, read2, write, memory, selectors };
constexpr size_t max_columns = selectors + size_t(Op::Count);
using Record = std::array<uint64_t, max_columns>;

Record record(const Instruction& ins, bool enabled, uint32_t address, const Ops& ops) {
    if (!enabled) return {};
    Record row{1, address, ins.word, ins.rd, ins.rs1, ins.rs2, ins.imm,
               ins.reads1(), ins.reads2(), ins.writes() && ins.rd, ins.load() || ins.store()};
    size_t col = selectors;
    for (size_t i = 0; i < ops.size(); ++i)
        if (ops[i]) row[col++] = i == size_t(ins.op);
    return row;
}

V fixed(Circuit& c, uint32_t value) {
    auto x = c.wire(value);
    c.eq(x, value);
    return x;
}

Frame reserve_frame(const Family& family, bool hits) {
    Frame f;
    f.values.reserve(family.shape.wires + 1);
    f.triples.reserve(3 * family.shape.products);
    if (hits) f.hits.reserve(family.shape.queries.size());
    return f;
}

void append_u32(std::vector<uint8_t>& out, uint32_t n) {
    for (size_t i = 0; i < 4; ++i) out.push_back(uint8_t(n >> (8 * i)));
}

} // namespace

Trace::Trace(const Program& program, std::span<const Run> runs, uint32_t steps,
             uint32_t block, unsigned limb, unsigned range_limb)
    : program_(program), steps_(steps), block_(block), limb_(limb), range_limb_(range_limb) {
    if (!steps || steps > UINT32_MAX / 4 || !block || block > 4096 ||
        runs.empty() || runs.size() > UINT32_MAX || (limb != 4 && limb != 8))
        throw std::invalid_argument("Invalid RV trace parameters");
    const auto canonical = parse_elf(program.elf);
    if (canonical.entry != program.entry || canonical.code != program.code ||
        canonical.initial_ram != program.initial_ram)
        throw std::invalid_argument("Decoded program differs from its ELF");

    runs_.assign(runs.begin(), runs.end());
    blocks_ = (size_t(steps) + block - 1) / block;
    constexpr size_t limit = checkpoint_budget / sizeof(Checkpoint);
    stride_ = 1 + (blocks_ * runs.size() - 1) / limit;

    // All lengths and integers are little-endian. The ELF specifies the full
    // immutable program and initial RAM image. The verifier redecodes both.
    constexpr std::string_view env = "RV32IM-LE/ELF32/a0-in-out/ecall-halt/ebreak-trap/v1";
    auto& out = job.statement;
    out.insert(out.end(), env.begin(), env.end());
    for (uint32_t v : {text_base, uint32_t(ram_words), program.entry, steps, block,
                       uint32_t(limb), uint32_t(program.elf.size())})
        append_u32(out, v);
    out.insert(out.end(), program.elf.begin(), program.elf.end());
    append_u32(out, uint32_t(runs.size()));
    for (auto run : runs) {
        append_u32(out, run.input);
        append_u32(out, run.output);
    }
    // The original v1 statement ends after the counted run list and implies
    // 8-bit range checks. Bind an opt-in width as an additional u32.
    if (range_limb_ != 8) append_u32(out, range_limb_);

    for (const auto& ins : program.code) ops_[size_t(ins.op)] = true;
    const size_t width = selectors + std::count(ops_.begin(), ops_.end(), true);
    const Record zero{};
    rom_ = job.tables.append(rom_tag, std::span(zero).first(width));
    for (size_t i = 0; i < program.code.size(); ++i) {
        const Record row = record(program.code[i], true, text_base + 4 * i, ops_);
        job.tables.append(rom_tag, std::span(row).first(width));
    }

    job.families.resize(2);
    auto& blocks = job.families[0];
    blocks.count = runs.size() * blocks_;
    blocks.bindings = [this](size_t i) {
        return std::vector<uint64_t>{i / blocks_, i % blocks_, i % blocks_ + 1 == blocks_};
    };
    blocks.capture = [this](size_t i, bool hits) { return capture_block(i, hits); };
    capture_block(0, false, &blocks.shape);

    auto& states = job.families[1];
    states.count = runs.size();
    states.bindings = [this](size_t i) {
        return std::vector<uint64_t>{i, runs_.at(i).input, runs_.at(i).output};
    };
    states.capture = [this](size_t i, bool hits) { return capture_state(i, hits); };
    capture_state(0, false, &states.shape);
}

// Inactive padding has no history accesses. A checkpoint includes each
// location's previous event timestamp, in addition to the machine state.
void Trace::advance(Checkpoint& cp, size_t to_block) const {
    const size_t stop = std::min<size_t>(steps_, to_block * block_);
    while (!cp.state.halted && cp.state.clock < stop) {
        const auto s = step(program_, cp.state);
        const auto& d = s.ins;
        if (d.reads1()) cp.last[d.rs1] = 4 * s.clock + 1;
        if (d.reads2()) cp.last[d.rs2] = 4 * s.clock + 2;
        if (d.writes() && d.rd) cp.last[d.rd] = 4 * s.clock + 3;
        if (d.load() || d.store()) cp.last[32 + s.addr / 4] = 4 * s.clock + 4;
    }
}

Trace::Checkpoint Trace::restore(size_t run, size_t at_block) const {
    if (!ready_) throw std::logic_error("Trace has no prover checkpoints");
    const size_t saved = at_block / stride_;
    Checkpoint cp = saved ? checkpoints_.at(run * (blocks_ / stride_) + saved - 1)
                          : Checkpoint{initial(program_, runs_.at(run).input)};
    if (at_block % stride_) advance(cp, at_block);
    return cp;
}

void Trace::prepare(unsigned workers) {
    if (!workers || workers > 256) throw std::invalid_argument("Invalid RV worker count");
    ready_ = false;
    retired = 0;
    const size_t per_run = blocks_ / stride_;
    checkpoints_.resize(runs_.size() * per_run);
    std::atomic_size_t next{};
    std::vector<std::future<uint64_t>> tasks;
    for (size_t w = 0; w < std::min<size_t>(workers, runs_.size()); ++w) {
        tasks.push_back(std::async(std::launch::async, [&] {
            uint64_t count = 0;
            for (;;) {
                const size_t run = next.fetch_add(1);
                if (run >= runs_.size()) break;
                Checkpoint cp{initial(program_, runs_[run].input)};
                for (size_t i = 0; i < per_run; ++i) {
                    advance(cp, (i + 1) * stride_);
                    checkpoints_[run * per_run + i] = cp;
                }
                advance(cp, blocks_);
                if (!cp.state.halted) throw Trap("Step bound exhausted");
                if (cp.state.regs[output_register] != runs_[run].output)
                    throw Trap("Incorrect expected output");
                count += cp.state.clock;
            }
            return count;
        }));
    }
    uint64_t total = 0;
    for (auto& task : tasks) total += task.get();
    retired = total;
    ready_ = true;
}

Frame Trace::capture_block(size_t index, bool hits, Shape* shape) {
    const Family& family = job.families[0];
    if (index >= family.count) throw std::out_of_range("RV block index");
    auto cp = shape ? Checkpoint{} : restore(index / blocks_, index % blocks_);
    if (shape) cp.state.halted = true; // shape generation never executes the guest
    auto f = reserve_frame(family, hits);
    Circuit c(shape, job.tables, f, hits, limb_, range_limb_);
    V run = c.bind(index / blocks_);
    V block = c.bind(index % blocks_);
    V last = c.bind(index % blocks_ + 1 == blocks_);
    V current = c.wire(cp.state.pc);
    V running = c.bit(!cp.state.halted);
    c.event(boundary_tag, {run, block, current, running}, -1);

    const unsigned time_bits = std::bit_width(4 * steps_);
    for (uint32_t slot = 0; slot < block_; ++slot) {
        if (steps_ % block_ && slot == steps_ % block_)
            c.eq(c.mul(last, running)); // disallow retirement beyond the public bound

        uint32_t overwritten = 0;
        if (!cp.state.halted) {
            const auto& d = program_.fetch(cp.state.pc);
            if (d.writes() && d.rd) overwritten = cp.state.regs[d.rd];
        }
        Step s;
        if (shape) s.halted = true;
        else s = step(program_, cp.state);

        const Record row = record(s.ins, s.active, s.pc, ops_);
        std::array<V, max_columns> fields;
        fields[active] = running;
        fields[pc] = c.mul(running, current);
        for (size_t i = word; i < selectors; ++i) fields[i] = c.wire(row[i]);
        Ports p;
        size_t width = selectors;
        E sum;
        for (size_t i = 0; i < ops_.size(); ++i) {
            if (!ops_[i]) continue;
            p.sel[i] = fields[width] = c.wire(row[width]);
            if (shape) sum += p.sel[i];
            ++width;
        }
        c.eq(sum, running);
        const uint32_t hit = s.active ? rom_ + 1 + (s.pc - text_base) / 4 : rom_;
        c.lookup(rom_tag, std::span(fields).first(width), hit);

        p.active = running;
        p.pc = current;
        p.next_pc = c.wire(s.next_pc);
        p.imm = fields[imm];
        p.a = c.wire(s.a);
        p.b = c.wire(s.b);
        p.result = c.wire(s.result);
        p.addr = c.wire(s.addr);
        p.before = c.wire(s.before);
        p.after = c.wire(s.after);
        // All inputs are 32-bit by induction over the timestamped histories.
        // The ISA constrains every rd value to 32 bits, and RAM writes
        // preserve that bound. See docs/rv-trace.md for the induction.
        const V word_index = constrain_isa(c, ops_, p, s);

        // Registers occupy keys 0..31 and RAM words 32..287. Each access
        // consumes exactly the previous value and emits a new timestamp,
        // even for a read. Valid producers are initial time zero or publicly
        // numbered active lanes. A range-checked nonnegative gap therefore
        // orders the access strictly after its producer without wraparound.
        auto access = [&](uint32_t lane, V enabled, V key, V before, V after) {
            V now = c.mul(enabled, block * (4 * block_) + (4 * slot + lane));
            const uint32_t prior = enabled.value ? cp.last.at(key.value) : 0;
            V previous = c.wire(prior);
            V gap = c.wire(enabled.value ? now.value - prior - 1 : 0);
            c.range(gap, time_bits);
            c.eq(previous + gap + enabled, now);
            c.eq(c.mul(1 - enabled, previous));
            // The ISA already zeros the RAM port when unused.
            if (lane != 4) c.eq(c.mul(1 - enabled, before));
            c.event(history_tag, {run, key, previous, before}, -1, enabled);
            c.event(history_tag, {run, key, now, after}, +1, enabled);
            if (enabled.value) cp.last.at(key.value) = uint32_t(now.value);
        };
        access(1, fields[read1], fields[rs1], p.a, p.a);
        access(2, fields[read2], fields[rs2], p.b, p.b);
        // The ROM disables the destination port for rd=x0. There is no
        // other writer of key zero, whose unique initial value is zero.
        access(3, fields[write], fields[rd], c.wire(overwritten), p.result);
        V key = c.wire(32 + s.addr / 4);
        c.eq(key, 32 + word_index);
        access(4, fields[memory], key, p.before, p.after);

        // Once ECALL retires, the PC freezes and no later slot can restart.
        V next = c.bit(!s.halted);
        c.eq(next, running - p.sel[size_t(Op::ECALL)]);
        current = p.next_pc;
        running = next;
    }
    V next_block = c.wire(block.value + 1);
    c.eq(next_block, block + 1);
    c.event(boundary_tag, {run, next_block, current, running}, +1);
    c.finish();
    return f;
}

Frame Trace::capture_state(size_t run_id, bool hits, Shape* shape) {
    const auto& io = runs_.at(run_id);
    const auto cp = shape ? Checkpoint{} : restore(run_id, blocks_);
    auto f = reserve_frame(job.families[1], hits);
    Circuit c(shape, job.tables, f, hits, limb_, range_limb_);
    V run = c.bind(run_id);
    V input = c.bind(io.input);
    V output = c.bind(io.output);
    V one = fixed(c, 1);
    V entry = fixed(c, program_.entry);
    V end = fixed(c, uint32_t(blocks_));
    V halted_pc = c.wire(cp.state.pc);
    c.event(boundary_tag, {run, V{}, entry, one}, +1);
    c.event(boundary_tag, {run, end, halted_pc, V{}}, -1);
    // Enumerate every location once on both sides. Untouched locations
    // cancel at time zero. Only a0 is loaded from the per-run public input.
    for (uint32_t i = 0; i < locations; ++i) {
        V key = fixed(c, i);
        V start = i >= 32 ? fixed(c, program_.initial_ram[i - 32])
                           : i == output_register ? input : V{};
        V final = c.wire(i < 32 ? cp.state.regs[i] : cp.state.ram[i - 32]);
        if (i == output_register) c.eq(final, output);
        if (i == 0) c.eq(final);
        c.event(history_tag, {run, key, V{}, start}, +1);
        c.event(history_tag, {run, key, c.wire(cp.last[i]), final}, -1);
    }
    c.finish();
    return f;
}

} // namespace ligero::vm::zkp::rv
