// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/field.hpp>
#include <zkp/rv/field_arithmetic.hpp>

#include <algorithm>
#include <stdexcept>
#ifndef __EMSCRIPTEN__
#include <zkp/finite_field_gmp.hpp>
#endif

namespace ligero::vm::zkp::rv {
using namespace field_arithmetic;

bool F::valid() const {
    uint64_t borrow;
    sub(*this, p, borrow);
    return borrow;
}

#ifndef __EMSCRIPTEN__
mpz_class F::to_mpz() const {
    mpz_class n;
    mpz_import(n.get_mpz_t(), 4, -1, sizeof(uint64_t), 0, 0, limb);
    return n;
}

F F::from_mpz(const mpz_class& x) {
    if (x < 0 || x >= bn254_gmp::modulus)
        throw std::invalid_argument("Noncanonical BN254 scalar");
    F result;
    mpz_export(result.limb, nullptr, -1, sizeof(uint64_t), 0, 0, x.get_mpz_t());
    return result;
}

F F::inv() const {
    mpz_class result;
    const mpz_class x = to_mpz();
    if (!mpz_invert(result.get_mpz_t(), x.get_mpz_t(), bn254_gmp::modulus.get_mpz_t()))
        throw std::domain_error("Cannot invert zero in BN254");
    return from_mpz(result);
}
#else
namespace {
// The same two primitive roots of order 2^28 as src/bn254.cpp.
constexpr F root1 = limbs(0xd34f1ed960c37c9c, 0x3215cf6dd39329c8,
                          0x98865ea93dd31f74, 0x03ddb9f5166d18b7);
constexpr F root2 = limbs(0x0ed3e50a414e6dba, 0xb22625f59115aba7,
                          0x1bbe587180f34361, 0x048127174daabc26);
constexpr size_t root_order = size_t(1) << 28;

F root_of_order(F x, size_t order) {
    for (; order < root_order; order *= 2) x *= x;
    return x;
}

F half(F x) {
    for (size_t i = 0; i < 3; ++i)
        x.limb[i] = (x.limb[i] >> 1) | (x.limb[i + 1] << 63);
    x.limb[3] >>= 1;
    return x;
}
} // namespace

F F::inv() const {
    if (!valid()) throw std::invalid_argument("Noncanonical BN254 scalar");
    if (zero()) throw std::domain_error("Cannot invert zero in BN254");
    // Binary extended GCD. Maintain u = a*x and v = b*x mod p, with
    // canonical a and b. Variable time like the native mpz_invert path.
    F u = *this, v = p, a = 1, b = 0;
    const auto remove_twos = [](F& value, F& coefficient) {
        while (!(value.limb[0] & 1)) {
            value = half(value);
            if (coefficient.limb[0] & 1) coefficient = add(coefficient, p);
            coefficient = half(coefficient);
        }
    };
    for (;;) {
        remove_twos(u, a);
        if (u == 1) return a;
        remove_twos(v, b);
        if (v == 1) return b;
        uint64_t borrow;
        const F d = sub(u, v, borrow);
        if (borrow) {
            v = sub(v, u, borrow);
            b -= a;
        } else {
            u = d;
            a -= b;
        }
    }
}
#endif

F operator+(const F& x, const F& y) { return reduce(add(x, y), p); }

F operator-(const F& x, const F& y) {
    uint64_t borrow;
    const F diff = sub(x, y, borrow);
    return borrow ? add(diff, p) : diff;
}

F F::mont(const F& x, const F& y) { return reduce(mont_lazy(x, y), p); }
F F::scaled() const { return mont(*this, r2); }
F operator*(const F& x, const F& y) {
#ifdef __EMSCRIPTEN__
    // The auxiliary trace multiplies each inverse by a signed selector.
    // Most instruction operands also fit in one limb. Avoid two full
    // software Montgomery products for these cases on wasm32.
    const auto small = [](const F& a) { return !(a.limb[1] | a.limb[2] | a.limb[3]); };
    if (small(x)) {
        if (x.limb[0] == 0) return {};
        if (x.limb[0] == 1) return y;
        if (small(y)) {
            const Wide product = Wide(x.limb[0]) * y.limb[0];
            return limbs(uint64_t(product), uint64_t(product >> 64), 0, 0);
        }
    }
    if (small(y)) {
        if (y.limb[0] == 0) return {};
        if (y.limb[0] == 1) return x;
    }
    constexpr F minus_one = limbs(p.limb[0] - 1, p.limb[1], p.limb[2], p.limb[3]);
    if (x == minus_one) return -y;
    if (y == minus_one) return -x;
#endif
    return F::mont(x.scaled(), y);
}

void batch_inverse(std::span<F> values) {
    if (values.empty()) return;
    check_elements(values);
    std::vector<F> prefix(values.size());
    F product = F(1).scaled();
    // Before index i, product = R^(1-i) times the product of values[0..i).
    for (size_t i = 0; i < values.size(); ++i) {
        prefix[i] = product;
        product = F::mont(product, values[i]);
    }
    // The reverse pass cancels all R factors. Zero is rejected here before
    // overwriting any input.
    F reciprocal = product.inv();
    for (size_t i = values.size(); i-- > 0;) {
        const F x = values[i];
        values[i] = F::mont(reciprocal, prefix[i]);
        reciprocal = F::mont(reciprocal, x);
    }
}

Codec::Codec(size_t k) : k_(k) {
#ifdef __EMSCRIPTEN__
    if (!std::has_single_bit(k) || k > root_order / 4)
        throw std::invalid_argument("Unsupported BN254 packing size");
    const size_t n = 4 * k;
    const F w2k = root_of_order(root1, 2*k), wk = w2k*w2k;
    const F wn = root_of_order(root2, n);
#else
    if (!std::has_single_bit(k) ||
        k > (size_t{1} << bn254_gmp::root1_pow2_degree) / 2 ||
        k > (size_t{1} << bn254_gmp::root2_pow2_degree) / 4)
        throw std::invalid_argument("Unsupported BN254 packing size");

    const size_t n = 4 * k;
    const auto [a, b, c] = bn254_gmp::generate_omegas(k, n);
    const F wk = F::from_mpz(a), w2k = F::from_mpz(b), wn = F::from_mpz(c);
#endif
    const F shift = 7;
    F shift_n = shift;
    for (size_t m = 1; m < n; m *= 2) shift_n *= shift_n;
    if (shift_n == 1) throw std::logic_error("Overlapping message and codeword domains");

    inv_2k_ = powers(w2k.inv(), k);
    fwd_n_ = powers(wn, n / 2);
    shift_k_ = powers(shift, k, F(k).inv(), true);
    shift_2k_ = powers(shift, 2 * k, F(2 * k).inv(), true);
    inv_n_ = powers(wn.inv(), n / 2);
    fwd_k_ = powers(wk, k / 2);
    unshift_ = powers(shift.inv(), 2 * k, F(n).inv(), true);
}

std::vector<F> Codec::gpu_factors() const {
    std::vector<F> result;
    result.reserve(k_ / 2 + fwd_n_.size() + k_);
    for (size_t i = 0; i < k_ / 2; ++i) result.push_back(inv_2k_[2 * i]);
    result.insert(result.end(), fwd_n_.begin(), fwd_n_.end());
    // CPU shift factors follow the bit-reversed order of DIF output.
    for (size_t i = 0, j = 0; i < k_; ++i) {
        result.push_back(shift_k_[j]);
        size_t bit = k_ / 2;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
    }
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
        const F x = mont_lazy(shift[i], dst[i]);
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
            std::fill_n(local.data() + i, 4, mont_lazy(shift_k_[j], coeff[j]));
        }
        forward_lazy(local, fwd_n_, 4);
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
                const auto x = reduce(left[i], two_p);
                const auto y = mont_lazy(local[i], left[i + count]);
                dst[i] = add(x, y);
            }
        }
    }
    for (size_t i = 0; i < count; ++i) out[i] = reduce(reduce(work[i], two_p), p);
}

void Codec::decode(std::span<const F> src, std::span<F> dst, size_t bound) const {
    if (src.size() != 4 * k_ || dst.size() != k_ || (bound != k_ && bound != 2 * k_))
        throw std::invalid_argument("Invalid codeword size or degree bound");
    check_elements(src);
    std::vector<F> coeff(src.begin(), src.end());
    inverse(coeff, inv_n_);
    // High-degree coefficients have a nonzero low bit (or two) after bit
    // reversal. Lazy zeroes may be represented by either 0 or p.
    const size_t mask = src.size() / bound - 1;
    for (size_t i = 0; i < coeff.size(); ++i) {
        if ((i & mask) && !coeff[i].zero() && coeff[i] != p)
            throw std::runtime_error("Batch polynomial exceeds degree bound");
    }
    for (size_t j = 0; j < k_; ++j) {
        // Fold modulo X^K - 1 before evaluating on the K message points.
        F x = mont_lazy(unshift_[2 * j], coeff[4 * j]);
        if (bound == 2 * k_)
            x = add(x, mont_lazy(unshift_[2 * j + 1], coeff[4 * j + 2]));
        dst[j] = x;
    }
    forward(dst, fwd_k_, 1);
}

} // namespace ligero::vm::zkp::rv
