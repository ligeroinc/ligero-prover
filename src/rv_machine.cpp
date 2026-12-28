// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/machine.hpp>

#include <algorithm>
#include <bit>
#include <fstream>
#include <limits>

namespace ligero::vm::zkp::rv {
namespace {

constexpr size_t ram_bytes = 4 * ram_words;
constexpr size_t max_elf = 16 * 1024 * 1024;
constexpr size_t elf_header_size = 52;
constexpr size_t ph_size = 32;

constexpr uint32_t sign_extend(uint32_t v, unsigned width) {
    const uint32_t sign = 1u << (width - 1);
    return (v ^ sign) - sign;
}

constexpr int32_t signed_word(uint32_t x) {
    return std::bit_cast<int32_t>(x);
}

void require(bool ok, const char* reason) {
    if (!ok) throw std::invalid_argument(reason);
}

bool in_bounds(size_t offset, size_t length, size_t end) {
    return offset <= end && length <= end - offset;
}

} // namespace

std::string_view mnemonic(Op op) {
    static constexpr std::string_view names[] = {
        "LUI", "AUIPC", "JAL", "JALR", "BEQ", "BNE", "BLT", "BGE", "BLTU", "BGEU",
        "LB", "LH", "LW", "LBU", "LHU", "SB", "SH", "SW",
        "ADDI", "SLTI", "SLTIU", "XORI", "ORI", "ANDI", "SLLI", "SRLI", "SRAI",
        "ADD", "SUB", "SLL", "SLT", "SLTU", "XOR", "SRL", "SRA", "OR", "AND",
        "FENCE", "ECALL", "EBREAK",
        "MUL", "MULH", "MULHSU", "MULHU", "DIV", "DIVU", "REM", "REMU"
    };
    static_assert(std::size(names) == size_t(Op::Count));
    if (size_t(op) >= std::size(names)) throw std::invalid_argument("Invalid RV opcode");
    return names[size_t(op)];
}

Instruction decode(uint32_t w) {
    using enum Op;
    constexpr Op branches[] = {BEQ, BNE, Count, Count, BLT, BGE, BLTU, BGEU};
    constexpr Op loads[] = {LB, LH, LW, Count, LBU, LHU, Count, Count};
    constexpr Op stores[] = {SB, SH, SW, Count, Count, Count, Count, Count};
    constexpr Op immediates[] = {ADDI, SLLI, SLTI, SLTIU, XORI, SRLI, ORI, ANDI};
    constexpr Op arithmetic[] = {ADD, SLL, SLT, SLTU, XOR, SRL, OR, AND};
    constexpr Op multiply[] = {MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU};
    const uint32_t funct3 = (w >> 12) & 7;
    const uint32_t funct7 = w >> 25;
    const uint32_t rd = (w >> 7) & 31;
    const uint32_t rs2 = (w >> 20) & 31;
    Instruction d{w, 0, Count};
    switch (w & 127) {
    case 0x37: d.op = LUI; d.imm = w & 0xfffff000; break;
    case 0x17: d.op = AUIPC; d.imm = w & 0xfffff000; break;
    case 0x6f:
        d.op = JAL;
        d.imm = sign_extend((w >> 31) << 20 | (w & 0xff000) |
                            (w >> 20 & 1) << 11 | (w >> 21 & 1023) << 1, 21);
        break;
    case 0x67:
        if (!funct3) d.op = JALR;
        d.imm = sign_extend(w >> 20, 12);
        break;
    case 0x63:
        d.op = branches[funct3];
        d.imm = sign_extend((w >> 31) << 12 | (rd & 1) << 11 |
                            (funct7 & 63) << 5 | (rd & 30), 13);
        break;
    case 0x03:
        d.op = loads[funct3];
        d.imm = sign_extend(w >> 20, 12);
        break;
    case 0x23:
        d.op = stores[funct3];
        d.imm = sign_extend(funct7 << 5 | rd, 12);
        break;
    case 0x13:
        d.op = immediates[funct3];
        if (d.op == SLLI || d.op == SRLI) {
            if (d.op == SRLI && funct7 == 32) d.op = SRAI;
            else if (funct7 != 0) d.op = Count;
            d.imm = rs2;
        } else {
            d.imm = sign_extend(w >> 20, 12);
        }
        break;
    case 0x33:
        if (!funct7) d.op = arithmetic[funct3];
        else if (funct7 == 1) d.op = multiply[funct3];
        else if (funct7 == 32 && funct3 == 0) d.op = SUB;
        else if (funct7 == 32 && funct3 == 5) d.op = SRA;
        break;
    case 0x0f:
        // The base ISA ignores reserved operands and conservatively fences.
        if (!funct3) d.op = FENCE;
        break;
    case 0x73:
        if (w == 0x00000073) d.op = ECALL;
        if (w == 0x00100073) d.op = EBREAK;
        break;
    }
    require(d.op != Count, "Unsupported RV32IM instruction encoding");
    if (d.writes()) d.rd = rd;
    if (d.reads1()) d.rs1 = (w >> 15) & 31;
    if (d.reads2()) d.rs2 = rs2;
    return d;
}

const Instruction& Program::fetch(uint32_t pc) const {
    const uint32_t offset = pc - text_base;
    if (pc < text_base || offset % 4 || offset / 4 >= code.size())
        throw Trap("Invalid instruction fetch");
    return code[offset / 4];
}

Program load_elf(const std::string& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Cannot open RV32 ELF file " + path);
    const std::streamoff length = input.tellg();
    require(length > 0 && length <= std::streamoff(max_elf), "Invalid ELF file size");
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    if (!input.seekg(0).read(reinterpret_cast<char*>(bytes.data()), length))
        throw std::runtime_error("Cannot read RV32 ELF file " + path);
    return parse_elf(bytes);
}

Program parse_elf(std::span<const uint8_t> bytes) {
    // Decode little-endian fields individually. Never overlay a host struct on guest bytes.
    require(bytes.size() >= elf_header_size && bytes.size() <= max_elf, "Invalid ELF file size");
    auto u16 = [&](size_t p) -> uint32_t { return bytes[p] | uint32_t(bytes[p + 1]) << 8; };
    auto u32 = [&](size_t p) -> uint32_t { return u16(p) | (u16(p + 2) << 16); };
    require(u32(0) == 0x464c457f && bytes[4] == 1 && bytes[5] == 1 && bytes[6] == 1,
            "Expected little-endian ELF32");
    require(u16(16) == 2 && u16(18) == 243 && u32(20) == 1 && !u32(36) &&
            u16(40) == elf_header_size, "Expected RV32IM ELF executable");
    const size_t table = u32(28);
    const size_t count = u16(44);
    require(table >= elf_header_size && !(table % 4) && u16(42) == ph_size &&
            count && count < 0xffff && in_bounds(table, count * ph_size, bytes.size()),
            "Invalid program header table");
    const size_t sections = u32(32), section_count = u16(48), names = u16(50);
    if (section_count) {
        require(sections >= elf_header_size && !(sections % 4) && u16(46) == 40 &&
                in_bounds(sections, 40 * section_count, bytes.size()) && names < section_count,
                "Invalid section header table");
    } else {
        require(!sections && !names, "Unsupported extended section headers");
    }

    Program program;
    program.entry = u32(24);
    std::array<bool, ram_bytes> occupied{};
    for (size_t j = 0; j < count; ++j) {
        const size_t p = table + j * ph_size;
        const uint32_t kind = u32(p);
        if (kind == 0) continue; // PT_NULL
        const size_t offset = u32(p + 4), va = u32(p + 8);
        const size_t filesz = u32(p + 16), memsz = u32(p + 20);
        const uint32_t flags = u32(p + 24), align = u32(p + 28);
        require(in_bounds(offset, filesz, bytes.size()), "Invalid ELF segment extent");
        // PT_NOTE, PT_PHDR, RISC-V attributes and a non-executable GNU stack
        // neither install mappings nor change this execution environment.
        if (kind == 4 || kind == 6 || kind == 0x70000003 ||
            (kind == 0x6474e551 && !(flags & 1))) continue;
        require(kind == 1, "Unsupported program segment type");
        require(filesz <= memsz && memsz != 0, "Invalid ELF load dimensions");
        require(align <= 1 || (std::has_single_bit(align) && va % align == offset % align),
                "Invalid load segment alignment");
        if (flags == 5) {
            require(program.code.empty() && va == text_base && filesz == memsz &&
                    !(filesz % 4) && filesz <= max_code_words * 4, "Invalid immutable text");
            program.code.reserve(filesz / 4);
            for (size_t i = 0; i < filesz; i += 4) program.code.push_back(decode(u32(offset + i)));
        } else {
            require(flags == 6 && in_bounds(va, memsz, ram_bytes), "Invalid data mapping");
            for (size_t i = 0; i < memsz; ++i) {
                const size_t a = va + i;
                require(!occupied[a], "Overlapping RAM segments");
                occupied[a] = true;
                if (i < filesz)
                    program.initial_ram[a / 4] |= uint32_t(bytes[offset + i]) << (8 * (a % 4));
            }
        }
    }
    require(program.entry >= text_base && !(program.entry % 4) &&
            (program.entry - text_base) / 4 < program.code.size(), "Invalid ELF entry point");
    program.elf.assign(bytes.begin(), bytes.end());
    return program;
}

State initial(const Program& program, uint32_t input) {
    State state;
    state.pc = program.entry;
    state.ram = program.initial_ram;
    state.regs[10] = input;
    return state;
}

Step step(const Program& program, State& state) {
    using enum Op;
    Step s{state.clock, state.pc, state.pc};
    if (state.halted) {
        s.halted = true;
        return s;
    }
    if (state.clock == UINT32_MAX) throw Trap("Step clock overflow");
    if (state.regs[0]) throw Trap("Nonzero x0");
    s.active = true;
    s.next_pc += 4;
    const Instruction& d = program.fetch(s.pc);
    s.ins = d;
    const uint32_t a = s.a = state.regs[d.rs1];
    const uint32_t b = s.b = state.regs[d.rs2];
    const uint32_t imm = d.imm;
    const int32_t sa = signed_word(a), sb = signed_word(b);
    uint32_t& z = s.result;
    auto branch_if = [&](bool condition) {
        if (condition) s.next_pc = s.pc + imm;
    };
    switch (d.op) {
    case LUI: z = imm; break;
    case AUIPC: z = s.pc + imm; break;
    case JAL: z = s.pc + 4; s.next_pc = s.pc + imm; break;
    case JALR: z = s.pc + 4; s.next_pc = (a + imm) & ~1u; break;
    case BEQ: branch_if(a == b); break;
    case BNE: branch_if(a != b); break;
    case BLT: branch_if(sa < sb); break;
    case BGE: branch_if(sa >= sb); break;
    case BLTU: branch_if(a < b); break;
    case BGEU: branch_if(a >= b); break;
    case LB: case LH: case LW: case LBU: case LHU: case SB: case SH: case SW: {
        const unsigned width = (d.op == LW || d.op == SW) ? 4 :
                               (d.op == LH || d.op == LHU || d.op == SH) ? 2 : 1;
        s.addr = a + imm;
        if (s.addr % width) throw Trap("Misaligned memory access");
        if (s.addr >= ram_bytes) throw Trap("Out-of-range memory access");
        s.after = s.before = state.ram[s.addr / 4];
        const uint32_t mask = UINT32_MAX >> (32 - 8 * width);
        const unsigned offset = 8 * (s.addr % 4);
        if (d.load()) {
            z = (s.before >> offset) & mask;
            if (d.op == LB || d.op == LH) z = sign_extend(z, 8 * width);
        } else {
            s.after = (s.before & ~(mask << offset)) | ((b & mask) << offset);
        }
        break;
    }
    case ADDI: z = a + imm; break;
    case SLTI: z = sa < signed_word(imm); break;
    case SLTIU: z = a < imm; break;
    case XORI: z = a ^ imm; break;
    case ORI: z = a | imm; break;
    case ANDI: z = a & imm; break;
    case SLLI: z = a << imm; break;
    case SRLI: z = a >> imm; break;
    case SRAI: z = sa >> imm; break;
    case ADD: z = a + b; break;
    case SUB: z = a - b; break;
    case SLL: z = a << (b & 31); break;
    case SLT: z = sa < sb; break;
    case SLTU: z = a < b; break;
    case XOR: z = a ^ b; break;
    case SRL: z = a >> (b & 31); break;
    case SRA: z = sa >> (b & 31); break;
    case OR: z = a | b; break;
    case AND: z = a & b; break;
    case FENCE: break;
    case ECALL: s.halted = true; s.next_pc = s.pc; break;
    case EBREAK: throw Trap("Breakpoint");
    case MUL: z = a * b; break;
    case MULH: z = uint64_t(int64_t(sa) * sb) >> 32; break;
    case MULHSU: z = uint64_t(int64_t(sa) * int64_t(b)) >> 32; break;
    case MULHU: z = (uint64_t(a) * b) >> 32; break;
    // Widen the dividend before signed division to cover INT32_MIN / -1.
    case DIV: z = b ? uint32_t(int64_t(sa) / sb) : UINT32_MAX; break;
    case DIVU: z = b ? a / b : UINT32_MAX; break;
    case REM: z = b ? uint32_t(int64_t(sa) % sb) : a; break;
    case REMU: z = b ? a % b : a; break;
    case Count: throw Trap("Invalid operation");
    }

    if (s.next_pc % 4) throw Trap("Misaligned control transfer");
    if (d.store()) state.ram[s.addr / 4] = s.after;
    if (d.writes() && d.rd) state.regs[d.rd] = z;
    state.pc = s.next_pc;
    state.halted = s.halted;
    ++state.clock;
    return s;
}

State execute(const Program& program, uint32_t input, uint32_t max_steps) {
    auto state = initial(program, input);
    while (!state.halted && state.clock < max_steps) step(program, state);
    if (!state.halted) throw Trap("Step bound exhausted");
    return state;
}

std::vector<uint8_t> make_elf(std::span<const uint32_t> words, std::span<const uint32_t> data) {
    require(!words.empty() && words.size() <= max_code_words && data.size() <= ram_words,
            "Invalid ELF fixture dimensions");
    const uint32_t code_offset = elf_header_size + 2 * ph_size;
    const uint32_t data_offset = code_offset + static_cast<uint32_t>(words.size_bytes());
    std::vector<uint8_t> out(data_offset + data.size_bytes());
    auto put = [&](size_t p, uint32_t v) {
        for (size_t i = 0; i < 4; ++i) out[p + i] = static_cast<uint8_t>(v >> (8 * i));
    };
    put(0, 0x464c457f); // ELF
    put(4, 0x00010101); // 32-bit, little endian, current version
    put(16, 243u << 16 | 2); // EM_RISCV, ET_EXEC
    put(20, 1);
    put(24, text_base);
    put(28, elf_header_size);
    put(40, ph_size << 16 | elf_header_size);
    put(44, 2);
    auto segment = [&](size_t p, uint32_t offset, uint32_t addr, uint32_t bytes,
                       uint32_t length, uint32_t flags) {
        put(p, 1); // PT_LOAD
        put(p + 4, offset);
        put(p + 8, addr);
        put(p + 12, addr);
        put(p + 16, bytes);
        put(p + 20, length);
        put(p + 24, flags);
        put(p + 28, 4);
    };
    segment(elf_header_size, code_offset, text_base, words.size_bytes(), words.size_bytes(), 5);
    segment(elf_header_size + ph_size, data_offset, 0, data.size_bytes(), ram_bytes, 6);
    for (size_t i = 0; i < words.size(); ++i) put(code_offset + 4 * i, words[i]);
    for (size_t i = 0; i < data.size(); ++i) put(data_offset + 4 * i, data[i]);
    return out;
}

namespace {
Ram loop_data() {
    Ram data;
    for (uint32_t i = 0; i < data.size(); ++i) data[i] = 0x9e3779b9u * (i + 1);
    return data;
}
} // namespace

std::vector<uint8_t> loop_elf(uint32_t steps) {
    require(steps >= 11, "Loop needs at least 11 instructions");
    const uint32_t rounds = (steps - 3) / 8;
    std::vector<uint32_t> words = {
        ((rounds + 0x800) & 0xfffff000) | 0x000000b7, // lui x1, hi(rounds)
        (rounds << 20) | 0x00008093,                  // addi x1, x1, lo(rounds)
        0x00012183,                                  // lw x3, 0(x2)
        0x00350533,                                  // add a0, a0, x3
        0x00354533,                                  // xor a0, a0, x3
        0x00a12023,                                  // sw a0, 0(x2)
        0x00410113,                                  // addi x2, x2, 4
        0x3ff17113,                                  // andi x2, x2, 1023
        0xfff08093,                                  // addi x1, x1, -1
        0xfe0092e3,                                  // bne x1, zero, -28
    };
    words.insert(words.end(), (steps - 3) % 8, 0x00000013); // addi zero, zero, 0
    words.push_back(0x00000073); // ecall
    return make_elf(words, loop_data());
}

uint32_t loop_output(uint32_t steps, uint32_t input) {
    require(steps >= 11, "Loop needs at least 11 instructions");
    auto words = loop_data();
    for (size_t i = 0; i < (steps - 3) / 8; ++i) {
        auto& lane = words[i % ram_words];
        input = (input + lane) ^ lane;
        lane = input;
    }
    return input;
}

} // namespace ligero::vm::zkp::rv
