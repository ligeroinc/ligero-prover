// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/isa.hpp>

namespace ligero::vm::zkp::rv {
namespace {

using enum Op;
constexpr int64_t base = int64_t(1) << 32;

struct Isa {
    Circuit& c;
    const Ops& ops;
    const Ports& p;
    const Step& s;
    V rhs{}, sign_a{}, sign_b{};
    E twice_result{}, taken{};

    // Branches in the circuit builder depend on the public program's set of
    // instructions. Concrete step values are used only to fill witness wires.
    bool has(Op op) const { return ops[size_t(op)]; }
    V sel(Op op) const { return p.sel[size_t(op)]; }
    bool any(std::initializer_list<Op> list) const {
        for (Op op : list) if (has(op)) return true;
        return false;
    }
    E select(std::initializer_list<Op> list) const {
        E out;
        for (Op op : list) if (has(op)) out += sel(op);
        return out;
    }
    V bounded(uint32_t x, unsigned bits = 32) {
        V v = c.wire(x);
        c.range(v, bits);
        return v;
    }
    V top_bit(V x, unsigned bits = 32) {
        const uint32_t half = 1u << (bits - 1);
        V sign = c.bit(x.value & half);
        c.eq(x, half * sign + bounded(x.value & (half - 1), bits - 1));
        return sign;
    }
    V nonzero(const E& x) {
        const V nz = c.mul(x, c.inverse_or_zero(x));
        c.eq(c.mul(1 - nz, x));
        return nz;
    }
    // Summing disjoint contributions forces result=0 for every non-write.
    // Doubling permits an AND/OR/XOR family to share one XOR table lookup.
    void write(std::initializer_list<Op> list, const E& value) {
        if (any(list)) twice_result += 2 * c.mul(select(list), value);
    }

    void operands() {
        const auto immediates = {ADDI, SLTI, SLTIU, XORI, ORI, ANDI, SLLI, SRLI, SRAI};
        rhs = p.b;
        if (any(immediates)) {
            if (any({ADD, SLL, SLT, SLTU, XOR, SRL, SRA, OR, AND, BLT, BGE, BLTU, BGEU,
                     MULH, MULHSU, DIV, REM})) {
                const V use_imm = c.mul(select(immediates), p.imm - p.b);
                rhs = c.wire(s.ins.op >= ADDI && s.ins.op <= SRAI ? s.ins.imm : s.b);
                c.eq(rhs, p.b + use_imm);
            } else {
                rhs = p.imm;
            }
        }
        if (any({SLT, SLTI, BLT, BGE, SRA, SRAI, MULH, MULHSU, DIV, REM}))
            sign_a = top_bit(p.a);
        if (any({SLT, SLTI, BLT, BGE, MULH, DIV, REM}))
            sign_b = top_bit(rhs);
    }

    void arithmetic() {
        write({LUI}, p.imm);
        if (has(AUIPC))
            write({AUIPC}, p.pc + p.imm - base * c.bit(uint64_t(s.pc) + s.ins.imm >= base));
        write({JAL, JALR}, p.pc + 4);
        if (any({ADD, ADDI}))
            write({ADD, ADDI}, p.a + rhs - base * c.bit(s.a + rhs.value >= base));
        if (has(SUB)) write({SUB}, p.a - p.b + base * c.bit(s.a < s.b));
        if (any({XOR, XORI, OR, ORI, AND, ANDI})) {
            V x = c.wire(s.a ^ rhs.value);
            c.logic(XOR, p.a, rhs, x);
            write({XOR, XORI}, x);
            if (any({OR, ORI})) twice_result += c.mul(select({OR, ORI}), p.a + rhs + x);
            if (any({AND, ANDI})) twice_result += c.mul(select({AND, ANDI}), p.a + rhs - x);
        }
    }

    void comparisons() {
        if (any({BEQ, BNE})) {
            // Zero out the difference outside these branches to avoid an inverse per slot.
            const V ne = nonzero(c.mul(select({BEQ, BNE}), p.a - p.b));
            taken += sel(BEQ) + c.mul(sel(BNE) - sel(BEQ), ne);
        }
        if (!any({SLT, SLTI, SLTU, SLTIU, BLT, BGE, BLTU, BGEU})) return;
        const V borrow = c.bit(s.a < rhs.value);
        c.eq(p.a - rhs + base * borrow, bounded(s.a - uint32_t(rhs.value)));
        // If signs differ, unsigned and signed order are reversed.
        const E lt = borrow + sign_a - sign_b;
        write({SLT, SLTI}, lt);
        write({SLTU, SLTIU}, borrow);
        if (any({BLT, BGE})) taken += sel(BGE) + c.mul(sel(BLT) - sel(BGE), lt);
        if (any({BLTU, BGEU})) taken += sel(BGEU) + c.mul(sel(BLTU) - sel(BGEU), borrow);
    }

    void control() {
        if (has(EBREAK)) c.eq(sel(EBREAK));
        E next = p.pc + 4 * (p.active - sel(ECALL));
        bool carry = false;
        if (any({BEQ, BNE, BLT, BGE, BLTU, BGEU, JAL})) {
            next += c.mul(taken + sel(JAL), p.imm - 4);
            carry = s.active && (s.ins.branch() || s.ins.op == JAL) &&
                    s.next_pc != s.pc + 4 && uint64_t(s.pc) + s.ins.imm >= base;
        }
        if (has(JALR)) {
            const V clear = c.bit((s.a + s.ins.imm) & 1);
            next += c.mul(sel(JALR), p.a + p.imm - p.pc - 4 - clear);
            if (s.active && s.ins.op == JALR) carry = uint64_t(s.a) + s.ins.imm >= base;
        }
        if (any({BEQ, BNE, BLT, BGE, BLTU, BGEU, JAL, JALR}))
            next += -base * c.bit(carry);
        c.eq(p.next_pc, next);
        // IALIGN=32. In particular this binds JALR's discarded low bit.
        c.eq(p.next_pc, 4 * bounded(s.next_pc >> 2, 30));
    }

    void shifts() {
        if (!any({SLLI, SLL, SRLI, SRL, SRAI, SRA})) return;
        // Five low bits select the factors of 2^shamt. RV32 ignores bits 5..31.
        const uint32_t n = rhs.value & 31;
        E count = 32 * bounded(rhs.value >> 5, 27);
        E power = 1;
        for (unsigned j = 0; j < 5; ++j) {
            const V bit = c.bit(n & (1u << j));
            count += (1 << j) * bit;
            const E factor = 1 + ((1 << (1 << j)) - 1) * bit;
            power = j == 0 ? factor : E(c.mul(power, factor));
        }
        c.eq(rhs, count);
        if (any({SLL, SLLI})) {
            const V low = bounded(s.a << n);
            const V high = bounded((uint64_t(s.a) << n) >> 32, 31);
            c.eq(c.mul(p.a, power), low + base * high);
            write({SLL, SLLI}, low);
        }
        if (any({SRL, SRLI, SRA, SRAI})) {
            const uint32_t mask = (1u << n) - 1;
            const V q = bounded(s.a >> n);
            const V r = bounded(s.a & mask, 31);
            // The nonnegative slack proves r < 2^shamt.
            c.eq(power - 1 - r, bounded(mask - (s.a & mask), 31));
            c.eq(p.a, c.mul(q, power) + r);
            write({SRL, SRLI}, q);
            if (any({SRA, SRAI})) {
                const V rest = c.wire(base >> n);
                c.eq(c.mul(rest, power), base);
                write({SRA, SRAI}, q + c.mul(sign_a, base - rest));
            }
        }
    }

    void multiply() {
        if (!any({MUL, MULH, MULHU, MULHSU})) return;
        const uint64_t product = uint64_t(s.a) * s.b;
        V low = bounded(uint32_t(product));
        V high = bounded(product >> 32);
        // The largest unsigned product is (2^32-1)^2. Excluding high=2^32-1
        // also keeps the reconstructed low + 2^32*high strictly below p.
        const E headroom = base - 1 - high;
        c.eq(c.mul(headroom, c.inverse_or_zero(headroom)), 1);
        c.eq(c.mul(p.a, p.b), low + base * high);
        write({MUL}, low);
        write({MULHU}, high);
        if (!any({MULH, MULHSU})) return;
        // A negative operand contributes -2^32 to the unsigned factor.
        // The high word correction lies in [-2^32,2^32), hence one wrap bit.
        E corrected = high - c.mul(sign_a, p.b);
        if (has(MULHSU))
            write({MULHSU}, corrected + base * c.bit((s.a >> 31) && s.b));
        if (has(MULH)) {
            corrected += -c.mul(sign_b, p.a);
            const bool negative = ((s.a >> 31) && s.b) || ((s.b >> 31) && s.a);
            write({MULH}, corrected + base * c.bit(negative));
        }
    }

    void divide() {
        if (!any({DIV, DIVU, REM, REMU})) return;
        const E is_signed = select({DIV, REM});
        const V neg_a = c.mul(is_signed, sign_a);
        const V neg_b = c.mul(is_signed, sign_b);
        const E a = p.a + c.mul(neg_a, base - 2 * p.a);
        const E b = p.b + c.mul(neg_b, base - 2 * p.b);
        const uint32_t x = neg_a.value ? -s.a : s.a;
        const uint32_t y = neg_b.value ? -s.b : s.b;
        const V q = bounded(y ? x / y : 0);
        const V r = bounded(y ? x % y : x);
        const V nz = nonzero(b);
        c.eq(a, c.mul(q, b) + r);
        const V slack = bounded(y ? y - 1 - r.value : 0);
        c.eq(slack, c.mul(nz, b - 1 - r));
        // Magnitudes truncate toward zero. A zero divisor forces r=|a| and
        // selects -1 as the quotient. INT_MIN / -1 has magnitude 2^31.
        if (any({DIV, DIVU})) {
            const E neg_q = neg_a + neg_b - 2 * c.mul(neg_a, neg_b);
            const E signed_q = q - 2 * c.mul(neg_q, q);
            const E div = c.mul(nz, signed_q + 1) - 1;
            const bool wrap = !y || (q.value && (neg_a.value != neg_b.value));
            write({DIV, DIVU}, div + base * c.bit(wrap));
        }
        if (any({REM, REMU})) {
            const E rem = r - 2 * c.mul(neg_a, r);
            write({REM, REMU}, rem + base * c.bit(neg_a.value && r.value));
        }
    }

    V store_low(unsigned bits) {
        V low = bounded(s.b & ((1u << bits) - 1), bits);
        c.eq(p.b, low + (1 << bits) * bounded(s.b >> bits, 32 - bits));
        return low;
    }

    V memory() {
        const auto mem = {LB, LBU, LH, LHU, LW, SB, SH, SW};
        if (!any(mem)) {
            c.eq(p.addr);
            c.eq(p.before);
            c.eq(p.after);
            return {};
        }
        const E enabled = select(mem);
        const V carry = c.bit(uint64_t(s.a) + s.ins.imm >= base);
        c.eq(p.addr, c.mul(enabled, p.a + p.imm - base * carry));
        c.eq(c.mul(1 - enabled, p.before));
        E after = p.before;
        if (has(SW)) after += c.mul(sel(SW), p.b - p.before);
        write({LW}, p.before);

        const auto bytes = {LB, LBU, SB};
        const auto halves = {LH, LHU, SH};
        static_assert(ram_words == 256);
        const V index = bounded(s.addr >> 2, 8);
        if (any(bytes) || any(halves)) {
            // Offset bits are enabled only by their corresponding access widths.
            V odd{};
            if (any(bytes)) {
                odd = c.bit(s.addr & 1);
                c.eq(c.mul(1 - select(bytes), odd));
            }
            V upper = c.bit(s.addr & 2);
            c.eq(c.mul(1 - select(bytes) - select(halves), upper));
            c.eq(p.addr, 4 * index + 2 * upper + odd);
            V d[4];
            for (unsigned i = 0; i < 4; ++i) d[i] = bounded((s.before >> (8 * i)) & 255, 8);
            const E low = d[0] + 256 * d[1], high = d[2] + 256 * d[3];
            c.eq(p.before, low + 65536 * high);
            const E half = low + c.mul(upper, high - low);
            if (any(halves)) {
                write({LH, LHU}, half);
                if (has(LH)) {
                    V value = c.wire((s.before >> (8 * (s.addr & 2))) & 65535);
                    c.eq(value, half);
                    write({LH}, (base - 65536) * top_bit(value, 16));
                }
                if (has(SH)) {
                    const V value = store_low(16);
                    const V change = c.mul(value - half, 1 + 65535 * upper);
                    after += c.mul(sel(SH), change);
                }
            }
            if (any(bytes)) {
                const E even_byte = d[0] + c.mul(upper, d[2] - d[0]);
                const E odd_byte = d[1] + c.mul(upper, d[3] - d[1]);
                const E byte = even_byte + c.mul(odd, odd_byte - even_byte);
                write({LB, LBU}, byte);
                if (has(LB)) {
                    V value = c.wire((s.before >> (8 * (s.addr & 3))) & 255);
                    c.eq(value, byte);
                    write({LB}, (base - 256) * top_bit(value, 8));
                }
                if (has(SB)) {
                    const V value = store_low(8);
                    const V scale = c.mul(1 + 65535 * upper, 1 + 255 * odd);
                    const V change = c.mul(value - byte, scale);
                    after += c.mul(sel(SB), change);
                }
            }
        } else {
            c.eq(p.addr, 4 * index);
        }
        c.eq(p.after, after);
        return index;
    }

    V build() {
        operands();
        arithmetic();
        comparisons();
        control();
        shifts();
        multiply();
        divide();
        const V index = memory();
        c.eq(2 * p.result, twice_result);
        c.range(p.result);
        return index;
    }
};

} // namespace

V constrain_isa(Circuit& c, const Ops& ops, const Ports& p, const Step& s) {
    return Isa{c, ops, p, s}.build();
}

} // namespace ligero::vm::zkp::rv
