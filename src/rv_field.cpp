// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/field.hpp>
#include <zkp/rv/field_arithmetic.hpp>

#include <algorithm>
#include <stdexcept>
#include <limits>

namespace ligero::vm::zkp::rv {
using namespace field_arithmetic;

#ifndef __EMSCRIPTEN__
mpz_class F::to_mpz() const {
    mpz_class n;
    mpz_import(n.get_mpz_t(), 1, -1, sizeof(uint64_t), 0, 0, limb);
    return n;
}

F F::from_mpz(const mpz_class& x) {
    if (x < 0 || mpz_sizeinbase(x.get_mpz_t(), 2) > 64)
        throw std::invalid_argument("Noncanonical Goldilocks element");
    F result;
    mpz_export(result.limb, nullptr, -1, sizeof(uint64_t), 0, 0, x.get_mpz_t());
    if (!result.valid()) throw std::invalid_argument("Noncanonical Goldilocks element");
    return result;
}
#endif

namespace {
constexpr F square_n(F x, unsigned n) {
    while (n--) x *= x;
    return x;
}

// 7^((p-1)/2^32), with exact order 2^32.
constexpr F root{0x185629dcda58878cULL};
static_assert(square_n(root, 31) == -F(1));

// Power-of-two divisors d divide p−1, so d * (p - (p-1)/d) = 1 mod p.
constexpr F inverse_size(size_t d) {
    return F::modulus - (F::modulus - 1) / d;
}
} // namespace

F F::inv() const {
    if (!valid()) throw std::invalid_argument("Noncanonical Goldilocks element");
    if (zero()) throw std::domain_error("Cannot invert zero in Goldilocks");
    // x_k = x^(2^k-1). The addition chain for p-2 takes 63 squarings
    // and 9 other multiplications, with identical steps in native and Wasm.
    const F x = *this;
    const F x2 = x * x * x;
    const F x3 = x2 * x2 * x;
    const F x6 = square_n(x3, 3) * x3;
    const F x12 = square_n(x6, 6) * x6;
    const F x24 = square_n(x12, 12) * x12;
    const F x30 = square_n(x24, 6) * x6;
    const F x31 = x30 * x30 * x;
    const F y = square_n(x31, 32) * x31;
    return y * y * x;
}

void batch_inverse(std::span<F> values) {
    if (values.empty()) return;
    check_elements(values);
    std::vector<F> prefix(values.size());
    F product = values.front();
    for (size_t i = 1; i < values.size(); ++i) {
        prefix[i] = product;
        product *= values[i];
    }
    // Reject a zero denominator before overwriting any input.
    F reciprocal = product.inv();
    for (size_t i = values.size() - 1; i > 0; --i) {
        const F x = values[i];
        values[i] = reciprocal * prefix[i];
        reciprocal *= x;
    }
    values.front() = reciprocal;
}

Codec::Codec(size_t k) : k_(k) {
    if (!std::has_single_bit(k) || k > (uint64_t{1} << 30) ||
        k > std::numeric_limits<size_t>::max() / 4)
        throw std::invalid_argument("Unsupported Goldilocks packing size");
    const size_t n = 4 * k;
    const F wn = square_n(root, 32 - std::countr_zero(n));
    const F w2k = wn * wn, wk = w2k * w2k;
    const F shift = 7;
    if (square_n(shift, std::countr_zero(n)) == 1)
        throw std::logic_error("Overlapping message and codeword domains");

    const F inv_n = wn.inv();
    inv_2k_ = powers(inv_n * inv_n, k);
    fwd_n_ = powers(wn, n / 2);
    shift_k_ = powers(shift, k, inverse_size(k), true);
    shift_2k_ = powers(shift, 2 * k, inverse_size(2 * k), true);
    inv_n_ = powers(inv_n, n / 2);
    fwd_k_ = powers(wk, k / 2);
    unshift_ = powers(shift.inv(), 2 * k, inverse_size(n), true);
}

std::vector<F> Codec::gpu_factors() const {
    std::vector<F> result;
    result.reserve(k_ / 2 + fwd_n_.size() + k_);
    for (size_t i = 0; i < k_ / 2; ++i) result.push_back(inv_2k_[2 * i]);
    result.insert(result.end(), fwd_n_.begin(), fwd_n_.end());
    // Keep the DIF permutation. Adjacent GPU lanes read adjacent factors.
    result.insert(result.end(), shift_k_.begin(), shift_k_.end());
    return result;
}

void Codec::encode(std::span<const F> src, std::span<F> dst) const {
    const size_t m = src.size();
    if ((m != k_ && m != 2 * k_) || dst.size() != 4 * k_)
        throw std::invalid_argument("Expected K or 2K message and 4K codeword");
    check_elements(src);
    if (src.data() != dst.data()) std::copy(src.begin(), src.end(), dst.begin());
    inverse(dst.first(m), inv_2k_);
    const auto& shift = m == k_ ? shift_k_ : shift_2k_;
    // In bit-reversed order, zero extension inserts a run of zeros after
    // each coefficient. The first DIT stages simply copy that coefficient.
    const size_t copies = dst.size() / m;
    for (size_t i = m; i-- > 0;) {
        const F x = shift[i] * dst[i];
        std::fill_n(dst.data() + i * copies, copies, x);
    }
    forward(dst, fwd_n_, copies);
}

void Codec::gather(std::span<const F> raw, std::span<const size_t> indices,
                   std::span<F> out) const {
    const size_t n = 4 * k_, count = indices.size();
    if (raw.size() != k_ || out.size() != count)
        throw std::invalid_argument("Expected K message elements and one output per column");
    for (auto col : indices)
        if (col >= n) throw std::invalid_argument("Opening column outside codeword");
    check_elements(raw);
    if (!count) return;

    // Interpolate once. In bit-reversed order each contiguous group of
    // tile/4 coefficients gives a complete tile-point subtransform.
    std::vector<F> coeff(raw.begin(), raw.end());
    inverse(coeff, inv_2k_);
    const size_t tile = std::max<size_t>(4, std::bit_ceil(std::min(n, count)));
    std::vector<F> local(tile), work(n / tile * count);
    for (size_t block = 0; block < n / tile; ++block) {
        for (size_t i = 0; i < tile; i += 4) {
            const size_t j = (block * tile + i) / 4;
            std::fill_n(local.data() + i, 4, shift_k_[j] * coeff[j]);
        }
        forward(local, fwd_n_, 4);
        for (size_t i = 0; i < count; ++i)
            work[block * count + i] = local[indices[i] & (tile - 1)];
    }

    // Each remaining DIT level needs just one branch per sampled column.
    // Fold the branch sign into its twiddle, reused for every pair of
    // subtransforms. Compact pairs from left to right without extra storage.
    for (size_t half = tile; half < n; half *= 2) {
        const size_t stride = fwd_n_.size() / half;
        for (size_t i = 0; i < count; ++i) {
            const auto col = indices[i];
            const F w = fwd_n_[(col & (half - 1)) * stride];
            local[i] = (col & half) ? -w : w;
        }
        for (size_t pair = 0; pair < n / (2 * half); ++pair) {
            const F* left = work.data() + 2 * pair * count;
            F* dst = work.data() + pair * count;
            for (size_t i = 0; i < count; ++i) {
                dst[i] = left[i] + local[i] * left[i + count];
            }
        }
    }
    std::copy_n(work.begin(), count, out.begin());
}

void Codec::decode(std::span<const F> src, std::span<F> dst, size_t bound) const {
    if (src.size() != 4 * k_ || dst.size() != k_ || (bound != k_ && bound != 2 * k_))
        throw std::invalid_argument("Invalid codeword size or degree bound");
    check_elements(src);
    std::vector<F> coeff(src.begin(), src.end());
    inverse(coeff, inv_n_);
    // High-degree coefficients have a nonzero low bit (or two) after bit
    // reversal.
    const size_t mask = src.size() / bound - 1;
    for (size_t i = 0; i < coeff.size(); ++i) {
        if ((i & mask) && !coeff[i].zero())
            throw std::runtime_error("Batch polynomial exceeds degree bound");
    }
    for (size_t j = 0; j < k_; ++j) {
        // Fold modulo X^K - 1 before evaluating on the K message points.
        F x = unshift_[2 * j] * coeff[4 * j];
        if (bound == 2 * k_)
            x += unshift_[2 * j + 1] * coeff[4 * j + 2];
        dst[j] = x;
    }
    forward(dst, fwd_k_, 1);
}

} // namespace ligero::vm::zkp::rv
