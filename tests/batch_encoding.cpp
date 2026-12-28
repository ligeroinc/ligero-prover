// SPDX-License-Identifier: Apache-2.0
#include <zkp/batch/encoding.hpp>

using ligero::vm::zkp::batch::Encoding;
using Field = ligero::vm::zkp::bn254_gmp;
using Row = std::vector<mpz_class>;

static void check(bool ok, const char* why) {
    if (!ok) {
        throw std::runtime_error(why);
    }
}

static void expect_rejection(auto action) {
    try {
        action();
    } catch (const std::invalid_argument&) {
        return;
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("Invalid transform accepted");
}

int main() {
    constexpr size_t k = 16, n = 4 * k;
    const Encoding plan(k);
    const auto [wk, w2k, wn] = Field::generate_omegas(k, n);

    // The monomial X checks the domain and column ordering independently
    // of the decoder, including the shift away from the message domain.
    Row x(k);
    for (size_t i = 0; i < k; ++i) {
        Field::powmod_ui(x[i], wk, i);
    }
    auto encoded = x;
    plan.encode(encoded);
    check(encoded.size() == n, "Wrong codeword size");
    mpz_class point = 7;
    for (const auto& y : encoded) {
        check(y == point, "Unexpected evaluation point");
        check(std::find(x.begin(), x.end(), y) == x.end(), "Overlapping domains");
        Field::mulmod(point, point, wn);
    }
    plan.decode(encoded, k);
    check(encoded == x, "K round trip failed");

    Row a(k), b(k), mask(2 * k);
    for (size_t i = 0; i < k; ++i) {
        a[i] = Field::modulus - 1 - i * i;
        b[i] = 3 * i + 2;
        mask[2 * i] = i;
        mask[2 * i + 1] = i + 1;
    }
    auto lhs = a, rhs = b;
    plan.encode(lhs);
    plan.encode(rhs);
    plan.encode(mask);
    for (size_t i = 0; i < n; ++i) {
        Field::mulmod(lhs[i], lhs[i], rhs[i]);
        Field::addmod(lhs[i], lhs[i], mask[i]);
    }
    expect_rejection([&] { auto copy = lhs; plan.decode(copy, k); });
    plan.decode(lhs, 2 * k);
    check(lhs.size() == k, "Expected K product evaluations");
    for (size_t i = 0; i < k; ++i) {
        check(lhs[i] == (a[i] * b[i] + i) % Field::modulus, "Masked product failed");
    }

    mask.back() = (mask.back() + 1) % Field::modulus;
    expect_rejection([&] { plan.decode(mask, 2 * k); });
    expect_rejection([&] { plan.decode(rhs, k + 1); });
    expect_rejection([&] { plan.encode(rhs); });
    expect_rejection([&] { Encoding invalid(3); });
    rhs[0] = Field::modulus;
    expect_rejection([&] { plan.decode(rhs, k); });
}
