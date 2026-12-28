// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <stdexcept>
#include <tuple>
#include <vector>

#include <zkp/finite_field_gmp.hpp>

namespace ligero::vm::zkp::batch {

// A read-only plan shared by all instance workers. Messages use the K or 2K
// roots from the VM. The batch codeword is evaluated on 7 * <omega_N>, a
// disjoint coset, so a column opening never selects a message position.
class Encoding {
    using Field = bn254_gmp;
    using Row = std::vector<mpz_class>;

public:
    explicit Encoding(size_t k) : k_(k) {
        if (!std::has_single_bit(k) ||
            k > (size_t{1} << Field::root1_pow2_degree) / 2 ||
            k > (size_t{1} << Field::root2_pow2_degree) / 4) {
            throw std::invalid_argument("Unsupported BN254 packing size");
        }
        const size_t n = 4 * k;
        const auto [wk, w2k, wn] = Field::generate_omegas(k, n);
        forward_k_ = powers(wk, k / 2);
        inverse_2k_ = powers(inverse(w2k), k);
        forward_n_ = powers(wn, n / 2);
        inverse_n_ = powers(inverse(wn), n / 2);

        // Combine inverse-transform normalization with the coset shift.
        const mpz_class shift = 7;
        mpz_class shift_n;
        Field::powmod_ui(shift_n, shift, n);
        if (shift_n == 1) {
            throw std::logic_error("Overlapping message and codeword domains");
        }
        shift_k_ = powers(shift, k, inverse(k));
        shift_2k_ = powers(shift, 2 * k, inverse(2 * k));
        unshift_n_ = powers(inverse(shift), 2 * k, inverse(n));
    }

    size_t packing() const { return k_; }

    // Upload the same roots and coset as the CPU plan, in the order used by
    // batch_ntt.wgsl. The shader multiplies ordinary inputs by R-scaled factors.
    Row montgomery_factors(size_t m) const {
        if (m != k_ && m != 2 * k_)
            throw std::invalid_argument("Expected K or 2K factors");
        Row table;
        table.reserve(m / 2 + forward_n_.size() + m);
        const mpz_class radix = (mpz_class(1) << 256) % Field::modulus;
        auto push = [&](const mpz_class& x) {
            Field::mulmod(table.emplace_back(), x, radix);
        };
        for (size_t i = 0; i < m / 2; ++i) push(inverse_2k_[i * (2 * k_ / m)]);
        for (const auto& x : forward_n_) push(x);
        for (const auto& x : (m == k_ ? shift_k_ : shift_2k_)) push(x);
        return table;
    }

    void encode(Row& row) const {
        if (row.size() != k_ && row.size() != 2 * k_) {
            throw std::invalid_argument("Expected K or 2K message elements");
        }
        check_elements(row);
        transform(row, inverse_2k_);
        scale(row, row.size() == k_ ? shift_k_ : shift_2k_);
        row.resize(4 * k_);
        transform(row, forward_n_);
    }

    // Verify the degree before folding higher coefficients modulo X^K - 1.
    // For a 2K input this returns evaluations at the even message indices.
    void decode(Row& row, size_t bound) const {
        if (row.size() != 4 * k_ || (bound != k_ && bound != 2 * k_)) {
            throw std::invalid_argument("Invalid codeword size or degree bound");
        }
        check_elements(row);
        transform(row, inverse_n_);
        if (std::any_of(row.begin() + bound, row.end(),
                        [](const mpz_class& x) { return x != 0; })) {
            throw std::runtime_error("Batch polynomial exceeds degree bound");
        }
        row.resize(bound);
        scale(row, unshift_n_);
        if (bound == 2 * k_) {
            for (size_t i = 0; i < k_; ++i) {
                Field::addmod(row[i], row[i], row[i + k_]);
            }
            row.resize(k_);
        }
        transform(row, forward_k_);
    }

    static void check_elements(const Row& row) {
        for (const auto& x : row) {
            if (x < 0 || x >= Field::modulus) {
                throw std::invalid_argument("Noncanonical BN254 field element");
            }
        }
    }

private:
    static mpz_class inverse(const mpz_class& x) {
        mpz_class result;
        Field::invmod(result, x);
        return result;
    }

    static Row powers(const mpz_class& base, size_t count, mpz_class first = 1) {
        Row result(count);
        for (auto& x : result) {
            x = first;
            Field::mulmod(first, first, base);
        }
        return result;
    }

    static void scale(Row& row, const Row& factors) {
        for (size_t i = 0; i < row.size(); ++i) {
            Field::mulmod(row[i], row[i], factors[i]);
        }
    }

    // Unnormalized radix-2 DIT. The same 2K inverse table also covers K
    // since omega_K = omega_2K^2. All scratch storage is local to this call.
    static void transform(Row& row, const Row& twiddles) {
        const size_t n = row.size();
        for (size_t i = 1, reverse = 0; i < n; ++i) {
            size_t bit = n / 2;
            while (reverse & bit) {
                reverse ^= bit;
                bit >>= 1;
            }
            reverse ^= bit;
            if (i < reverse) {
                row[i].swap(row[reverse]);
            }
        }
        mpz_class t;
        for (size_t half = 1; half < n; half *= 2) {
            const size_t stride = twiddles.size() / half;
            for (size_t start = 0; start < n; start += 2 * half) {
                for (size_t j = 0; j < half; ++j) {
                    auto& x = row[start + j];
                    auto& y = row[start + j + half];
                    if (j == 0) {
                        t = y;
                    } else {
                        Field::mulmod(t, y, twiddles[j * stride]);
                    }
                    Field::submod(y, x, t);
                    Field::addmod(x, x, t);
                }
            }
        }
    }

    size_t k_;
    Row forward_k_, inverse_2k_, forward_n_, inverse_n_;
    Row shift_k_, shift_2k_, unshift_n_;
};

}  // namespace ligero::vm::zkp::batch
