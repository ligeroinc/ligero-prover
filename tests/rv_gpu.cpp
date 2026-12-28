// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/gpu.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <iostream>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ligero::vm::zkp;
using namespace ligero::vm::zkp::rv;

std::vector<F> elements(size_t count) {
    static std::mt19937_64 random(0x4c696765726f);
    std::vector<F> values(count);
    for (auto& x : values) {
        for (auto& limb : x.limb) limb = random();
        x.limb[3] >>= 3;
    }
    return values;
}

void check_inverse(GPU& gpu) {
    for (size_t count : {0, 1, 31, 32, 33, 4096, 4097, 524291}) {
        auto ref = elements(count);
        if (count) ref[0] = -F(1);
        auto got = ref;
        gpu.invert(got);
        batch_inverse(ref);
        if (ref != got) throw std::runtime_error("WebGPU reciprocal mismatch");
    }
    auto invalid = elements(513);
    invalid.back() = 0;
    try {
        gpu.invert(invalid);
    } catch (const std::domain_error&) {
        return;
    }
    throw std::runtime_error("WebGPU accepted zero denominator");
}

std::vector<F> encode(const Codec& codec, std::span<const F> raw) {
    const size_t k = codec.packing();
    std::vector<F> encoded(4 * raw.size());
    for (size_t i = 0; i < raw.size(); i += k)
        codec.encode(raw.subspan(i, k), std::span(encoded).subspan(4 * i, 4 * k));
    return encoded;
}

void check_commitments(GPU& gpu, const Codec& codec) {
    // Use distinct inputs, a non-power-of-two tail and a pre-encoded mask.
    const size_t k = codec.packing(), n = 4*k;
    for (size_t length : {1, 2, 13, 16, 17}) {
        std::vector<batch::Digests> leaves;
        for (size_t i = 0; i < length; ++i) {
            const bool mask = i+1 == length;
            auto tile = elements(mask ? 3*n : k);
            auto encoded = mask ? tile : encode(codec, tile);
            batch::Words words(encoded.size() * batch::limbs);
            std::memcpy(words.data(), encoded.data(), encoded.size()*sizeof(F));
            leaves.push_back(batch::hash_columns(words, n));
            gpu.push(tile, mask);
        }
        while (leaves.size() > 1) {
            std::vector<batch::Digests> next;
            for (size_t i = 0; i < leaves.size(); i += 2) {
                auto node = std::move(leaves[i]);
                if (i+1 < leaves.size()) node = batch::hash_pair(std::move(node), leaves[i+1]);
                next.push_back(std::move(node));
            }
            leaves = std::move(next);
        }
        if (gpu.finish_commit() != leaves.front())
            throw std::runtime_error("WebGPU binary digest reduction mismatch");
    }
}

void check_cache_bound(GPU& gpu) {
    // Two distinct full tiles fill the 128 MiB cache. Alternate an uncached
    // third tile and a cached one, then check the constant polynomials.
    constexpr size_t k = 32768, n = 4 * k, rows = 16;
    const std::vector<F> raw(rows * k, 2), ones(rows, 1), triples(5, 1);
    std::vector<std::vector<F>> coeff;
    for (size_t i = 1; i <= 3; ++i) coeff.emplace_back(rows * n, F(i));
    gpu.reset_tests();
    for (size_t i : {0, 1, 2, 0, 2}) gpu.test(raw, coeff[i], ones, ones, triples);
    auto result = gpu.finish_tests();
    for (size_t i = 0; i < n; ++i) {
        if (result[i] != F(5 * rows * 2) || result[n + i] != F(10 * rows * 2) ||
            result[2 * n + i] != F(5 * 5 * (2 * 2 - 2)))
            throw std::runtime_error("WebGPU coefficient cache overflow mismatch");
    }
}

void check_plan(const GPU& gpu, size_t k, NttVariant variant) {
    // Count binary stages independently of the dispatch builder. Pruned
    // openings always stop at the 512-point forward stage. The baseline
    // reaches that size with one extra pass after the 256-point tile.
    const bool base = variant == NttVariant::base;
    const size_t tile = base ? 256 : 512;
    const size_t stages = variant == NttVariant::radix8 ? 3 :
                          variant == NttVariant::radix4 ? 2 : 1;
    const auto global = [=](size_t length) {
        return (std::countr_zero(length / tile) + stages - 1) / stages;
    };
    const size_t locals_and_inverse = 2 + global(k);
    if (gpu.ntt_dispatches() != locals_and_inverse + global(4 * k) ||
        gpu.opening_prefix() != locals_and_inverse + size_t(base))
        throw std::runtime_error("Unexpected WebGPU NTT dispatch plan");
}

void compare(size_t k, size_t rows, size_t triples, size_t repeats,
             NttVariant variant = NttVariant::base) {
    const size_t n = 4 * k;
    GPU gpu(k, variant);
    std::cout << gpu.adapter() << " K=" << k << " rows=" << rows
              << " dispatches=" << gpu.ntt_dispatches() << " prefix=" << gpu.opening_prefix() << '\n';
    check_plan(gpu, k, variant);
    if (k == 256) check_inverse(gpu);
    if (k == 32768) check_cache_bound(gpu);
    Codec codec(k);
    if (k == 256) check_commitments(gpu, codec);
    auto raw = elements(rows * k);
    raw.front() = 0;
    raw.back() = -F(1);
    auto words = encode(codec, raw);
    batch::Words packed(words.size() * batch::limbs);
    std::memcpy(packed.data(), words.data(), words.size() * sizeof(F));
    if (gpu.commit(raw) != batch::hash_columns(packed, n))
        throw std::runtime_error("WebGPU column hash mismatch");

    // Unordered samples spanning both signs of every butterfly, then
    // the 256-column limit of the compact NTT and its full-NTT fallback.
    std::vector<size_t> indices(n);
    std::iota(indices.begin(), indices.end(), 0);
    if (k <= 4096 && gpu.gather(raw, indices) != words)
        throw std::runtime_error("WebGPU full codeword mismatch");
    std::shuffle(indices.begin(), indices.end(), std::mt19937(42));
    for (size_t samples : std::array<size_t, 4>{1, batch::samples, 256, 257}) {
        auto selected = std::span(indices).first(samples);
        std::vector<F> expected;
        for (size_t r = 0; r < rows; ++r)
            for (size_t i : selected) expected.push_back(words[r * n + i]);
        if (gpu.gather(raw, selected) != expected)
            throw std::runtime_error("WebGPU column gathering mismatch");
    }

    auto coeff = encode(codec, elements(raw.size()));
    std::vector<F> sums(3 * n);
    gpu.reset_tests();
    for (size_t tile = 0; tile < repeats; ++tile) {
        if (tile && k <= 1024) {
            raw = elements(raw.size());
            words = encode(codec, raw);
        }
        auto code = elements(rows), linear = elements(rows), quadratic = elements(triples);
        if (tile % 2 == 1) {
            for (size_t r = 2; r < rows; ++r) linear[r] = linear[r % 3 == 1 ? 1 : 0];
        }
        gpu.test(raw, coeff, code, linear, quadratic);
        for (size_t i = 0; i < n; ++i) {
            for (size_t r = 0; r < rows; ++r) {
                size_t j = r * n + i;
                sums[i] += words[j] * code[r];
                sums[n + i] += words[j] * coeff[j] * linear[r];
            }
            size_t x = (rows - 3 * triples) * n + i;
            for (auto q : quadratic) {
                sums[2 * n + i] += (words[x] * words[x + n] - words[x + 2 * n]) * q;
                x += 3 * n;
            }
        }
    }
    if (gpu.finish_tests() != sums) throw std::runtime_error("WebGPU test vector mismatch");
    // A new pass can reuse a coefficient address with different contents.
    std::fill(coeff.begin(), coeff.end(), F(0));
    std::vector<F> zero(rows), one(rows, 1);
    gpu.reset_tests();
    gpu.test(raw, coeff, zero, one, {});
    if (gpu.finish_tests() != std::vector<F>(3 * n))
        throw std::runtime_error("WebGPU reset retained stale tests or coefficients");
}

// Optional isolated tile benchmark. Timings include upload, dispatch,
// downloads and synchronization. Full proving timings belong to the CLI.
void benchmark(size_t k) {
    GPU gpu(k);
    constexpr size_t cells = 524288, repeats = 24;
    const size_t rows = cells / k;
    auto raw = elements(cells), coeff = elements(4 * cells);
    auto code = elements(rows), linear = elements(rows), quad = elements(rows / 3);
    for (size_t r = 2; r < rows; ++r) linear[r] = linear[r % 3 == 1 ? 1 : 0];
    std::vector<size_t> indices(batch::samples);
    std::iota(indices.begin(), indices.end(), 0);
    std::cout << gpu.adapter() << " K=" << k << " rows=" << rows
              << " raw_fields=" << cells << " tiles=" << repeats << '\n';
    auto time = [&](const char* stage, auto work) {
        work(1); // warm up the pipeline
        auto start = std::chrono::steady_clock::now();
        work(repeats);
        auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
        std::cout << stage << " ms/tile=" << elapsed.count() * 1000 / repeats
                  << " Mfields/s=" << cells * repeats * 1e-6 / elapsed.count() << '\n';
    };
    time("commit", [&](size_t count) { while (count--) gpu.commit(raw); });
    time("invert", [&](size_t count) { while (count--) gpu.invert(raw); });
    time("tests", [&](size_t count) {
        gpu.reset_tests();
        while (count--) gpu.test(raw, coeff, code, linear, quad);
        gpu.finish_tests();
    });
    time("gather", [&](size_t count) { while (count--) gpu.gather(raw, indices); });
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--benchmark") {
            benchmark(std::stoul(argv[2]));
            return 0;
        }
        if (argc != 1) throw std::invalid_argument("usage: rv_gpu_test [--benchmark K]");
        check_plan(GPU(256), 256, NttVariant::base);
        check_plan(GPU(131072), 131072, NttVariant::radix4);
        compare(256, 1, 0, 2);
        compare(1024, 7, 2, 19); // odd row count, crosses the upload window
        compare(32768, 4, 1, 2);
        compare(65536, 3, 1, 2);
        compare(131072, 3, 1, 2);
        for (auto variant : {NttVariant::shared512, NttVariant::radix4, NttVariant::radix8}) {
            try {
                GPU invalid(256, variant);
                throw std::runtime_error("WebGPU accepted a 512-point tile at K=256");
            } catch (const std::invalid_argument&) {}
            // Exercise zero, one, two and three global inverse stages, so
            // radix-8 covers every remainder in both transform directions.
            for (size_t k : {512, 1024, 2048, 4096, 131072})
                compare(k, 3, 1, 2, variant);
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
