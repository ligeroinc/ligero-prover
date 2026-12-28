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
    uint64_t limb[4]{};

    constexpr F() = default;
    constexpr F(uint64_t x) : limb{x} {}

    constexpr bool operator==(const F&) const = default;
    constexpr bool zero() const { return !(limb[0] | limb[1] | limb[2] | limb[3]); }
    bool valid() const;
#ifndef __EMSCRIPTEN__
    mpz_class to_mpz() const;
    static F from_mpz(const mpz_class& x);
#endif
    F inv() const;

    friend F operator+(const F& x, const F& y);
    friend F operator-(const F& x, const F& y);
    friend F operator*(const F& x, const F& y);
    F operator-() const { return F{} - *this; }
    F& operator+=(const F& y) { return *this = *this + y; }
    F& operator-=(const F& y) { return *this = *this - y; }
    F& operator*=(const F& y) { return *this = *this * y; }

    // Precompute a constant's R multiple once for many products, R = 2^256.
    F scaled() const;
    static F mont(const F& x, const F& y); // x*y/R modulo the scalar modulus
};

static_assert(std::endian::native == std::endian::little && sizeof(F) == 32);
static_assert(std::is_standard_layout_v<F> && std::is_trivially_copyable_v<F>);

void batch_inverse(std::span<F> values);

// Read-only transform plan, shared by all block workers. The input message
// occupies K or 2K elements, the coset codeword 4K, and the decoded row K.
class Codec {
public:
    explicit Codec(size_t k);
    size_t packing() const { return k_; }
    // R-scaled inverse, forward and shift factors in batch_ntt.wgsl order.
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
