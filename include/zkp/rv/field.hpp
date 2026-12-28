// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <bit>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>
#ifndef __EMSCRIPTEN__
#include <gmpxx.h>
#endif

namespace ligero::vm::zkp::rv {

// The CPU, WebGPU and proof I/O share the canonical little-endian encoding.
// Arithmetic requires canonical inputs. Check valid() on deserialized values.
struct F {
    // 2^64 = epsilon (mod p), and epsilon^2 = -2^32 (mod p).
    static constexpr uint64_t epsilon = 0xffffffffULL;
    static constexpr uint64_t modulus = 0xffffffff00000001ULL;
    uint64_t limb[1]{};

    constexpr F() = default;
    constexpr F(uint64_t x) : limb{x >= modulus ? x - modulus : x} {}

    constexpr bool operator==(const F&) const = default;
    constexpr bool zero() const { return limb[0] == 0; }
    constexpr bool valid() const { return limb[0] < modulus; }
#ifndef __EMSCRIPTEN__
    mpz_class to_mpz() const;
    static F from_mpz(const mpz_class& x);
#endif
    F inv() const;

    friend constexpr F operator+(F x, F y) {
        return sum(x.limb[0], y.limb[0]);
    }
    friend constexpr F operator-(F x, F y) {
        const uint64_t a = x.limb[0], b = y.limb[0];
        x.limb[0] = a - b - (a < b ? epsilon : 0);
        return x;
    }
    friend constexpr F operator*(F x, F y) {
        const uint64_t a = x.limb[0], b = y.limb[0];
#ifdef __wasm__
        // Use i64.mul directly, avoiding the compiler-rt 128-bit multiply.
        const uint64_t a0 = uint32_t(a), a1 = a >> 32;
        const uint64_t b0 = uint32_t(b), b1 = b >> 32;
        const uint64_t t0 = a0 * b0;
        const uint64_t t1 = a1 * b0 + (t0 >> 32);
        const uint64_t t2 = a0 * b1 + uint32_t(t1);
        const uint64_t lo = (t2 << 32) | uint32_t(t0);
        const uint64_t hi = a1 * b1 + (t1 >> 32) + (t2 >> 32);
#else
        const auto wide = static_cast<unsigned __int128>(a) * b;
        const uint64_t lo = uint64_t(wide), hi = uint64_t(wide >> 64);
#endif
        // Fold the two high 32-bit words using 2^96 = -1 mod p.
        // The corrected difference fits a word. Even at its maximum,
        // adding epsilon^2 gives at most 2p-2, so one reduction suffices.
        const uint64_t top = hi >> 32;
        return sum(lo - top - (lo < top ? epsilon : 0), uint32_t(hi) * epsilon);
    }
    constexpr F operator-() const { return F{} - *this; }
    constexpr F& operator+=(F y) { return *this = *this + y; }
    constexpr F& operator-=(F y) { return *this = *this - y; }
    constexpr F& operator*=(F y) { return *this = *this * y; }

private:
    // Precondition: the integer sum is below 2p.
    static constexpr F sum(uint64_t a, uint64_t b) {
        F result;
        const uint64_t s = a + b;
        result.limb[0] = s + (((s < a) | (s >= modulus)) ? epsilon : 0);
        return result;
    }
};

static_assert(std::endian::native == std::endian::little && sizeof(F) == 8);
static_assert(std::is_standard_layout_v<F> && std::is_trivially_copyable_v<F>);

void batch_inverse(std::span<F> values);

// Read-only transform plan, shared by all block workers. The input message
// occupies K or 2K elements, the coset codeword 4K, and the decoded row K.
class Codec {
public:
    explicit Codec(size_t k);
    size_t packing() const { return k_; }
    // Canonical inverse and forward factors followed by bit-reversed shifts.
    std::vector<F> gpu_factors() const;
    void encode(std::span<const F> src, std::span<F> dst) const;
    // Open selected columns of a single K-element message in caller order.
    void gather(std::span<const F> raw, std::span<const size_t> indices,
                std::span<F> out) const;
    void decode(std::span<const F> src, std::span<F> dst, size_t bound) const;

private:
    friend void team_encode(const Codec&, std::span<const F>, std::span<F>,
        const std::function<void(std::function<void(size_t)>)>&, size_t);
    size_t k_;
    std::vector<F> inv_2k_, fwd_n_, shift_k_, shift_2k_;
    std::vector<F> inv_n_, fwd_k_, unshift_;
};

} // namespace ligero::vm::zkp::rv
