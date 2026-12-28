// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/field.hpp>

#include <algorithm>
#include <chrono>
#include <future>
#include <iostream>
#include <numeric>
#include <random>
#include <string_view>

using ligero::vm::zkp::rv::Codec;
using ligero::vm::zkp::rv::F;
using ligero::vm::zkp::rv::batch_inverse;
using Row = std::vector<F>;
static const mpz_class p("18446744069414584321");

static void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template <class Error>
static void reject(auto action) {
    try {
        action();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error("Expected rejection");
}

static void arithmetic(gmp_randclass& rng) {
    check(F(F::modulus).zero() && F(UINT64_MAX) == F(0xfffffffe), "Word reduction failed");
    auto compare = [&](const mpz_class& x, const mpz_class& y) {
        F a = F::from_mpz(x), b = F::from_mpz(y);
        check(a.valid() && a.to_mpz() == x, "GMP conversion failed");
        check((a + b).to_mpz() == (x + y) % p, "Addition failed");
        check((a - b).to_mpz() == (x + p - y) % p, "Subtraction failed");
        check((-a).to_mpz() == (p - x) % p, "Negation failed");
        check((a * b).to_mpz() == (x * y) % p, "Multiplication failed");
        if (!a.zero()) {
            mpz_class inverse;
            mpz_invert(inverse.get_mpz_t(), x.get_mpz_t(), p.get_mpz_t());
            check(a.inv().to_mpz() == inverse, "Inversion failed");
        }
    };
    std::vector<mpz_class> edge{0, 1, p - 1, p - 2};
    for (int bit : {1, 16, 31, 32, 33, 48, 63}) {
        const mpz_class x = mpz_class(1) << bit;
        edge.insert(edge.end(), {x, x - 1, x + 1, p - x, p - x - 1});
    }
    for (const auto& x : edge)
        for (const auto& y : edge) compare(x, y);
    for (int i = 0; i < 20000; ++i) compare(rng.get_z_range(p), rng.get_z_range(p));
    reject<std::invalid_argument>([&] { F::from_mpz(-1); });
    reject<std::invalid_argument>([&] { F::from_mpz(p); });
    reject<std::invalid_argument>([&] { F::from_mpz(mpz_class(1) << 64); });
    reject<std::domain_error>([] { F{}.inv(); });

    for (size_t n : {0, 1, 2, 71, 1024}) {
        Row values(n);
        for (auto& v : values) v = F::from_mpz(1 + rng.get_z_range(p - 1));
        auto inverses = values;
        batch_inverse(inverses);
        for (size_t i = 0; i < n; ++i)
            check(inverses[i] * values[i] == 1, "Batch inversion failed");
    }
    Row values{1, 2, 0, 3};
    reject<std::domain_error>([&] { batch_inverse(values); });
    check(values == Row{1, 2, 0, 3}, "Failed batch inversion modified input");
}

// Independent GMP reference. Evaluate randomly chosen coefficients at the
// message and coset points, without the codec's inverse or bit reversal.
static mpz_class root_of_order(size_t n) {
    const mpz_class generator = 7, exponent = (p - 1) / n;
    mpz_class w;
    mpz_powm(w.get_mpz_t(), generator.get_mpz_t(), exponent.get_mpz_t(), p.get_mpz_t());
    return w;
}

static void evaluate(std::vector<mpz_class>& values, const mpz_class& root) {
    const size_t half = values.size() / 2;
    if (!half) return;
    std::vector<mpz_class> evens(half), odds(half);
    for (size_t i = 0; i < half; ++i) {
        evens[i] = values[2 * i];
        odds[i] = values[2 * i + 1];
    }
    const mpz_class next = root * root % p;
    evaluate(evens, next);
    evaluate(odds, next);
    mpz_class factor = 1;
    for (size_t i = 0; i < half; ++i) {
        const mpz_class y = factor * odds[i] % p;
        values[i] = (evens[i] + y) % p;
        values[i + half] = (evens[i] + p - y) % p;
        factor = factor * root % p;
    }
}

static void transforms(size_t k, gmp_randclass& rng) {
    const Codec codec(k);
    const auto factors = codec.gpu_factors();
    size_t position = 0;
    auto verify_factors = [&](size_t count, const mpz_class& base, mpz_class start = 1) {
        for (size_t i = 0; i < count; ++i) {
            check(factors.at(position++).to_mpz() == start, "WebGPU factor differs from GMP");
            start = start * base % p;
        }
    };
    mpz_class inverse_root, inverse_k, size = k;
    mpz_invert(inverse_root.get_mpz_t(), root_of_order(k).get_mpz_t(), p.get_mpz_t());
    mpz_invert(inverse_k.get_mpz_t(), size.get_mpz_t(), p.get_mpz_t());
    verify_factors(k / 2, inverse_root);
    verify_factors(2 * k, root_of_order(4 * k));
    mpz_class scale = inverse_k;
    for (size_t i = 0; i < k; ++i) {
        size_t reversed = 0;
        for (size_t bit = 1; bit < k; bit <<= 1)
            reversed = 2 * reversed + ((i & bit) != 0);
        check(factors.at(position + reversed).to_mpz() == scale, "WebGPU shift differs from GMP");
        scale = scale * 7 % p;
    }
    position += k;
    check(factors.size() == position, "WebGPU factor count differs");
    for (const size_t m : {k, 2 * k}) {
        Row message(m), encoded(4 * k), decoded(k);
        std::vector<mpz_class> input(m), expected(4 * k);
        mpz_class shift = 1;
        for (size_t i = 0; i < m; ++i) {
            input[i] = rng.get_z_range(p);
            expected[i] = input[i] * shift % p;
            shift = shift * 7 % p;
        }
        evaluate(input, root_of_order(m));
        evaluate(expected, root_of_order(4 * k));
        for (size_t i = 0; i < m; ++i) message[i] = F::from_mpz(input[i]);
        codec.encode(message, encoded);
        for (size_t i = 0; i < encoded.size(); ++i)
            check(encoded[i].to_mpz() == expected[i], "Encoding differs from GMP");

        codec.decode(encoded, decoded, m);
        for (size_t i = 0; i < k; ++i)
            check(decoded[i] == message[i * (m / k)], "Decoded evaluations differ");
        if (m == 2 * k)
            reject<std::runtime_error>([&] { codec.decode(encoded, decoded, k); });
        encoded.back() += 1;
        reject<std::runtime_error>([&] { codec.decode(encoded, decoded, m); });
    }
    auto roundtrip = [&](F value) {
        Row code(4 * k, value);
        auto prefix = std::span(code).first(k);
        codec.encode(prefix, code);
        check(code == Row(4 * k, value), "Constant message encoding failed");
        codec.decode(code, prefix, 2 * k);
        check(code == Row(4 * k, value), "Constant message decoding failed");
    };
    auto worker = std::async(std::launch::async, roundtrip, F{});
    roundtrip(-F{1});
    worker.get();
}

static void openings(size_t k, bool benchmark = false) {
    Codec codec(k);
    std::mt19937_64 rng(98765);
    Row message(k), code(4 * k);
    for (auto& x : message) x = F(rng());
    message.front() = 0;
    message.back() = -F(1);
    std::vector<size_t> columns(code.size());
    std::iota(columns.begin(), columns.end(), 0);
    std::shuffle(columns.begin(), columns.end(), rng);
    // Repeat column zero on small domains to exercise duplicate requests.
    if (columns.size() < 257) columns.resize(257, 0);
    codec.encode(message, code);
    for (size_t count : {0, 1, 4, 15, 192, 257}) {
        auto indices = std::span(columns).first(count);
        Row got(count);
        codec.gather(message, indices, got);
        for (size_t i = 0; i < count; ++i)
            check(got[i] == code[indices[i]], "Pruned opening differs from encoding");
    }
    const size_t invalid[]{code.size()}, valid[]{0};
    Row out(1);
    reject<std::invalid_argument>([&] { codec.gather(message, invalid, out); });
    reject<std::invalid_argument>([&] { codec.gather(message, valid, {}); });
    reject<std::invalid_argument>([&] { codec.gather(code, valid, out); });
    if (!benchmark) return;

    columns.resize(192);
    std::sort(columns.begin(), columns.end());
    Row selected(columns.size()), pruned(columns.size());
    auto timed = [&](bool full) {
        const auto begin = std::chrono::steady_clock::now();
        if (full) {
            codec.encode(message, code);
            for (size_t i = 0; i < columns.size(); ++i) selected[i] = code[columns[i]];
        } else {
            codec.gather(message, columns, pruned);
        }
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        return std::chrono::duration<double, std::milli>(elapsed).count();
    };
    timed(true);
    timed(false);
    constexpr size_t repeats = 20;
    double encode_ms = 0, gather_ms = 0;
    for (size_t i = 0; i < repeats; ++i) {
        for (bool full : {i % 2 == 0, i % 2 == 1})
            (full ? encode_ms : gather_ms) += timed(full);
        check(selected == pruned, "Benchmark opening mismatch");
    }
    std::cout << "K=" << k << " samples=192 repetitions=" << repeats
              << " encode_ms=" << encode_ms / repeats << " gather_ms=" << gather_ms / repeats
              << " speedup=" << encode_ms / gather_ms << '\n';
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark-gather") {
        openings(32768, true);
        return 0;
    }
    for (size_t k : {1, 4, 256, 1024, 32768}) openings(k);
    gmp_randclass rng(gmp_randinit_mt);
    rng.seed(84891);
    arithmetic(rng);
    for (size_t k : {1, 2, 4, 16, 256, 1024}) transforms(k, rng);
    reject<std::invalid_argument>([] { Codec invalid(0); });
    reject<std::invalid_argument>([] { Codec invalid(3); });
    const Codec codec(4);
    Row message(4), encoded(16);
    reject<std::invalid_argument>([&] { codec.encode(encoded, encoded); });
    reject<std::invalid_argument>([&] { codec.encode(message, message); });
    reject<std::invalid_argument>([&] { codec.decode(encoded, message, 5); });
    reject<std::invalid_argument>([&] { codec.decode(message, message, 4); });
    F invalid = -F{1};
    ++invalid.limb[0];
    check(!invalid.valid() && invalid.to_mpz() == p, "p accepted");
    reject<std::invalid_argument>([&] { invalid.inv(); });
    message.back() = invalid;
    encoded.back() = invalid;
    reject<std::invalid_argument>([&] { codec.encode(message, encoded); });
    reject<std::invalid_argument>([&] { codec.decode(encoded, message, 4); });
    const size_t column[]{0};
    reject<std::invalid_argument>([&] { codec.gather(message, column, std::span(encoded).first(1)); });
    reject<std::invalid_argument>([&] { batch_inverse(message); });
}
