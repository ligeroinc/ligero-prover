// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <zkp/rv/field.hpp>
#include <stdexcept>

namespace ligero::vm::zkp::rv::field_arithmetic {

inline void check_elements(std::span<const F> row) {
    for (const auto& x : row) {
        if (!x.valid()) throw std::invalid_argument("Noncanonical Goldilocks element");
    }
}

// Shift tables use bit-reversed order to match the inverse transform.
inline std::vector<F> powers(F base, size_t count, F start = 1, bool reverse = false) {
    std::vector<F> table(count);
    F value = start;
    for (size_t i = 0, j = 0; i < count; ++i) {
        table[reverse ? j : i] = value;
        value *= base;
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

// Inverse DIF. Fold normalization into the subsequent coset shift.
// Both arrays hold 'count' consecutive entries starting at butterfly 'first'.
inline void inverse_range(F* left, F* right, const F* factors, size_t stride,
                          size_t first, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const size_t j = first + i;
        const F x = left[i], y = right[i];
        left[i] = x + y;
        right[i] = j ? (x - y) * factors[j * stride] : x - y;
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

// Forward DIT from bit-reversed input. Every intermediate is canonical.
inline void forward_range(F* left, F* right, const F* factors, size_t stride,
                          size_t first, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const size_t j = first + i;
        const F x = left[i], y = j ? right[i] * factors[j * stride] : right[i];
        left[i] = x + y;
        right[i] = x - y;
    }
}

inline void forward(std::span<F> row, const std::vector<F>& factors, size_t first) {
    for (size_t half = first; half < row.size(); half *= 2) {
        const size_t stride = factors.size() / half;
        for (size_t start = 0; start < row.size(); start += 2 * half) {
            F* left = row.data() + start;
            forward_range(left, left + half, factors.data(), stride, 0, half);
        }
    }
}

} // namespace ligero::vm::zkp::rv::field_arithmetic
