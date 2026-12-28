// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <zkp/rv/field.hpp>
#include <stdexcept>

namespace ligero::vm::zkp::rv::field_arithmetic {

using Wide = unsigned __int128;

inline constexpr F limbs(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    F x(a);
    x.limb[1] = b;
    x.limb[2] = c;
    x.limb[3] = d;
    return x;
}

// BN254 scalar field, R = 2^256.
inline constexpr F p = limbs(0x43e1f593f0000001, 0x2833e84879b97091,
                             0xb85045b68181585d, 0x30644e72e131a029);
inline constexpr F two_p = limbs(0x87c3eb27e0000002, 0x5067d090f372e122,
                                 0x70a08b6d0302b0ba, 0x60c89ce5c2634053);
inline constexpr F r2 = limbs(0x1bb8e645ae216da7, 0x53fe3ab1e35c59e3,
                              0x8c49833d53bb8085, 0x0216d0b17f4e44a5);
inline constexpr uint64_t neg_inv = 0xc2e1f593efffffff; // -1/p mod 2^64
static_assert(neg_inv * p.limb[0] == UINT64_MAX);

inline F add(const F& x, const F& y) {
    F result;
    uint64_t carry = 0;
    for (size_t i = 0; i < 4; ++i) {
        const Wide sum = Wide(x.limb[i]) + y.limb[i] + carry;
        result.limb[i] = uint64_t(sum);
        carry = uint64_t(sum >> 64);
    }
    return result;
}

inline F sub(const F& x, const F& y, uint64_t& borrow) {
    F result;
    borrow = 0;
    for (size_t i = 0; i < 4; ++i) {
        const Wide diff = Wide(x.limb[i]) - y.limb[i] - borrow;
        result.limb[i] = uint64_t(diff);
        borrow = uint64_t(diff >> 127);
    }
    return result;
}

inline F reduce(const F& x, const F& modulus) {
    uint64_t borrow;
    const F diff = sub(x, modulus, borrow);
    return borrow ? x : diff;
}

// Integrated multiply and Montgomery reduction, one 64-bit word at a time.
// x < p, y < R. At each iteration t < x+p, so the top sum never overflows.
// The transform can defer the final subtraction until the next butterfly.
inline F mont_lazy(const F& x, const F& y) {
    F t;
    for (size_t i = 0; i < 4; ++i) {
        uint64_t carry = 0;
        for (size_t j = 0; j < 4; ++j) {
            const Wide u = Wide(x.limb[j]) * y.limb[i] + t.limb[j] + carry;
            t.limb[j] = uint64_t(u);
            carry = uint64_t(u >> 64);
        }
        const uint64_t high = carry;
        const uint64_t m = t.limb[0] * neg_inv;
        carry = 0;
        for (size_t j = 0; j < 4; ++j) {
            const Wide u = Wide(p.limb[j]) * m + t.limb[j] + carry;
            if (j) t.limb[j - 1] = uint64_t(u);
            carry = uint64_t(u >> 64);
        }
        t.limb[3] = high + carry;
    }
    return t;
}

inline void check_elements(std::span<const F> row) {
    for (const auto& x : row) {
        if (!x.valid()) throw std::invalid_argument("Noncanonical BN254 scalar");
    }
}

// Twiddles include a factor of R so one Montgomery operation multiplies
// an ordinary residue by the corresponding root. Shift tables are stored
// in bit-reversed order to match the inverse transform's coefficient order.
inline std::vector<F> powers(F base, size_t count, F start = 1, bool reverse = false) {
    std::vector<F> table(count);
    F value = start.scaled();
    base = base.scaled();
    for (size_t i = 0, j = 0; i < count; ++i) {
        table[reverse ? j : i] = value;
        value = F::mont(base, value);
        if (reverse) {
            size_t bit = count / 2;
            while (j & bit) {
                j ^= bit;
                bit >>= 1;
            }
            j ^= bit;
        }
    }
    return table;
}

// Unnormalized inverse DIF. Keep all entries below 2p, using 4p < 2^256
// for intermediate sums. Normalize together with the coset shift later.
// Both arrays hold 'count' consecutive entries starting at butterfly 'first'.
inline void inverse_range(F* left, F* right, const F* factors, size_t stride,
                          size_t first, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const size_t j = first + i;
        F& a = left[i];
        F& b = right[i];
        uint64_t borrow;
        const F diff = sub(add(a, two_p), b, borrow);
        a = reduce(add(a, b), two_p);
        b = j ? mont_lazy(factors[j * stride], diff) : reduce(diff, two_p);
    }
}

inline void inverse(std::span<F> row, const std::vector<F>& factors) {
    for (size_t half = row.size() / 2; half; half /= 2) {
        const size_t stride = factors.size() / half;
        for (size_t start = 0; start < row.size(); start += 2 * half) {
            F* left = row.data() + start;
            inverse_range(left, left + half, factors.data(), stride, 0, half);
        }
    }
}

// Forward DIT from bit-reversed input. The left and right operands of
// each butterfly reduce below 2p, giving output in [0, 4p).
inline void forward_range(F* left, F* right, const F* factors, size_t stride,
                          size_t first, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const size_t j = first + i;
        F& a = left[i];
        F& b = right[i];
        const F x = reduce(a, two_p);
        const F y = j ? mont_lazy(factors[j * stride], b) : reduce(b, two_p);
        uint64_t borrow;
        b = sub(add(x, two_p), y, borrow);
        a = add(x, y);
    }
}

inline void forward_lazy(std::span<F> row, const std::vector<F>& factors, size_t first) {
    for (size_t half = first; half < row.size(); half *= 2) {
        const size_t stride = factors.size() / half;
        for (size_t start = 0; start < row.size(); start += 2 * half) {
            F* left = row.data() + start;
            forward_range(left, left + half, factors.data(), stride, 0, half);
        }
    }
}

inline void normalize(std::span<F> row) {
    for (auto& x : row) x = reduce(reduce(x, two_p), p);
}

inline void forward(std::span<F> row, const std::vector<F>& factors, size_t first) {
    forward_lazy(row, factors, first);
    normalize(row);
}

} // namespace ligero::vm::zkp::rv::field_arithmetic
