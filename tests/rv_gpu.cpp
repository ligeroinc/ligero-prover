// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/gpu.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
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
    for (auto& x : values) x = F(random());
    return values;
}

batch::Digests reference_hash(std::span<const F> rows, size_t n) {
    ligero::vm::params::hasher hash;
    batch::Digests leaves(n);
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = i; j < rows.size(); j += n)
            hash << byte_view(reinterpret_cast<const uint8_t*>(&rows[j]), sizeof(F));
        leaves[i] = hash.flush_digest();
    }
    return leaves;
}

// Constant-polynomial witnesses make exact carry/borrow cases observable
// through both test repetitions without a separate arithmetic-only shader.
void check_carries(GPU& gpu) {
    constexpr size_t k = 256, n = 4 * k;
    constexpr F cases[] = {0, 1, 2, F::epsilon - 1, F::epsilon, F::epsilon + 1,
                           F::epsilon + 2, 1ULL << 63, F::modulus - 2, F::modulus - 1};
    const std::array<F, 2> ones{1, 1};
    std::vector<F> raw(k), coeff(2 * n);
    for (size_t i = 0; i < coeff.size(); ++i) coeff[i] = cases[i % std::size(cases)];
    for (F x : cases) {
        std::fill(raw.begin(), raw.end(), x);
        gpu.reset_tests();
        gpu.test(raw, coeff, ones, ones, {});
        auto sums = gpu.finish_tests();
        for (size_t rep = 0; rep < test_repetitions; ++rep)
            for (size_t j = 0; j < n; ++j)
                if (sums[(rep * 3 + 1) * n + j] != x * coeff[rep * n + j])
                    throw std::runtime_error("Goldilocks GPU carry mismatch");
    }
}

void check_inverse(GPU& gpu) {
    for (size_t count : {0, 1, 31, 32, 33, 4096, 4097, 221988, 524291, 2097153}) {
        auto ref = elements(count);
        if (count) ref[0] = -F(1);
        if (count > 3) {
            ref[1] = 1;
            ref[2] = F::epsilon;
            ref[3] = F::modulus - 2;
        }
        auto got = ref;
        gpu.invert(got);
        batch_inverse(ref);
        if (ref != got) throw std::runtime_error("WebGPU reciprocal mismatch");
    }
    auto invalid = elements(513);
    invalid.back().limb[0] = F::modulus;
    try {
        gpu.invert(invalid);
        throw std::runtime_error("WebGPU accepted a noncanonical denominator");
    } catch (const std::invalid_argument&) {}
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

// Compare the pre-NTT LogUp pass to host-prepared Y=Z/X. The randomized
// X,Y,Z tails, zero denominators in unused slots and disabled events must
// survive each of commitment, test and opening replay.
void check_auxiliary(GPU& gpu, const Codec& codec) {
    const size_t k = codec.packing(), n = 4 * k, rows = 6;
    auto raw = elements(rows * k);
    auto expected = raw;
    for (size_t offset = 0; offset < raw.size(); offset += 3 * k) {
        for (size_t col = 0; col < k - batch::samples; ++col) {
            const size_t x = offset + col;
            const bool unused = col % 11 == 0;
            const F z = unused || col % 5 == 0 ? F{} :
                        col % 7 == 0 ? F(19) : col % 2 ? F(1) : -F(1);
            if (unused) raw[x] = expected[x] = 0;
            raw[x + k] = 0;
            expected[x + k] = z.zero() ? F{} : z * raw[x].inv();
            raw[x + 2 * k] = expected[x + 2 * k] = z;
        }
    }
    const auto encoded = encode(codec, expected);
    gpu.push(raw, false, true);
    if (gpu.finish_commit() != reference_hash(encoded, n))
        throw std::runtime_error("WebGPU auxiliary commitment mismatch");
    std::vector<size_t> columns(k == 256 ? n : batch::samples);
    std::iota(columns.begin(), columns.end(), 0);
    auto opened = gpu.gather(raw, columns, true);
    for (size_t r = 0; r < rows; ++r)
        for (size_t i = 0; i < columns.size(); ++i)
            if (opened[r * columns.size() + i] != encoded[r * n + columns[i]])
                throw std::runtime_error("WebGPU auxiliary opening mismatch");
    auto coeff = elements(2 * rows * n), code = elements(2 * rows);
    auto linear = elements(2 * rows), quad = elements(2 * rows / 3);
    gpu.reset_tests();
    gpu.test(raw, coeff, code, linear, quad, true);
    auto prepared = gpu.finish_tests();
    gpu.reset_tests();
    gpu.test(expected, coeff, code, linear, quad);
    if (gpu.finish_tests() != prepared)
        throw std::runtime_error("WebGPU auxiliary test mismatch");
}

void check_batched_openings(GPU& gpu, const Codec& codec) {
    const size_t k = codec.packing(), n = 4 * k;
    // Mix tile sizes and sample counts. Include an auxiliary tile and flush
    // on a single histogram-like row, then make sure the next batch is clean.
    auto columns = std::vector<size_t>(batch::samples);
    std::iota(columns.begin(), columns.end(), 0);
    for (size_t repeat = 0; repeat < 2; ++repeat) {
        std::vector<F> expected;
        for (size_t rows : {2, 3, 5, 1}) {
            const bool aux = rows == 3, defer = rows != 1;
            auto raw = elements(rows * k);
            auto input = raw;
            if (aux) {
                for (size_t i = 0; i < k - batch::samples; ++i) {
                    input[k + i] = 0;
                    raw[k + i] = raw[2 * k + i] * raw[i].inv();
                }
            }
            auto encoded = encode(codec, raw);
            auto ids = std::span(columns).first(aux ? 7 : columns.size());
            for (size_t r = 0; r < rows; ++r)
                for (size_t i : ids) expected.push_back(encoded[r * n + i]);
            auto got = gpu.gather(input, ids, aux, defer);
            if (defer ? !got.empty() : got != expected)
                throw std::runtime_error("WebGPU batched opening order mismatch");
        }
    }
}

void check_commitments(GPU& gpu, const Codec& codec) {
    // Use distinct inputs, a non-power-of-two tail and a pre-encoded mask.
    const size_t k = codec.packing(), n = 4*k;
    for (size_t length : {1, 2, 13, 16, 17}) {
        std::vector<batch::Digests> leaves;
        for (size_t i = 0; i < length; ++i) {
            const bool mask = i+1 == length;
            auto tile = elements(mask ? test_rows * n : (i + 1) * k);
            auto encoded = mask ? tile : encode(codec, tile);
            leaves.push_back(reference_hash(encoded, n));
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
    constexpr size_t k = 32768, n = 4 * k, rows = 32, gates = rows / 3;
    const std::vector<F> raw(rows * k, 2), ones(2 * rows, 1), triples(2 * gates, 1);
    std::vector<std::vector<F>> coeff;
    for (size_t i = 1; i <= 3; ++i) coeff.emplace_back(2 * rows * n, F(i));
    gpu.reset_tests();
    for (size_t i : {0, 1, 2, 0, 2}) gpu.test(raw, coeff[i], ones, ones, triples);
    auto result = gpu.finish_tests();
    for (size_t rep = 0; rep < test_repetitions; ++rep) {
        for (size_t i = 0; i < n; ++i) {
            const size_t j = 3 * rep * n + i;
            if (result[j] != F(5 * rows * 2) || result[n + j] != F(10 * rows * 2) ||
                result[2 * n + j] != F(5 * gates * (2 * 2 - 2)))
                throw std::runtime_error("WebGPU coefficient cache overflow mismatch");
        }
    }
}

void check_plan(const GPU& gpu, size_t k, NttVariant variant) {
    // Count binary stages independently of the dispatch builder. The
    // smallest tile needs one extra pass before pruning can start.
    const size_t tile = variant.tile, stages = std::countr_zero(variant.radix);
    const auto global = [=](size_t ratio) {
        return (std::countr_zero(ratio) + stages - 1) / stages;
    };
    const size_t prefix = 2 + global(k / tile) + (tile == 256);
    const size_t suffix = global(4 * k / std::max<size_t>(tile, 512));
    if (gpu.ntt_dispatches() != prefix + suffix || gpu.opening_prefix() != prefix)
        throw std::runtime_error("Unexpected WebGPU NTT dispatch plan");
}

void compare(size_t k, size_t rows, size_t triples, size_t repeats,
             NttVariant variant = NttVariant::base) {
    const size_t n = 4 * k;
    GPU gpu(k, variant);
    std::cout << gpu.adapter() << " K=" << k << " rows=" << rows
              << " radix=" << variant.radix << " tile=" << variant.tile
              << " dispatches=" << gpu.ntt_dispatches() << " prefix=" << gpu.opening_prefix() << '\n';
    check_plan(gpu, k, variant);
    if (k == 256) {
        check_carries(gpu);
        check_inverse(gpu);
    }
    if (k == 32768) check_cache_bound(gpu);
    Codec codec(k);
    if (k == 256) check_commitments(gpu, codec);
    if (k == 1024 && variant == NttVariant::radix4) check_batched_openings(gpu, codec);
    if (k == 256 || (k == 131072 && (variant == NttVariant::radix4 || variant == NttVariant{8, 2048})))
        check_auxiliary(gpu, codec);
    auto raw = elements(rows * k);
    raw.front() = 0;
    raw.back() = -F(1);
    auto words = encode(codec, raw);
    if (gpu.commit(raw) != reference_hash(words, n))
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

    auto coeff = encode(codec, elements(2 * raw.size()));
    std::vector<F> sums(test_rows * n);
    gpu.reset_tests();
    for (size_t tile = 0; tile < repeats; ++tile) {
        if (tile && k <= 1024) {
            raw = elements(raw.size());
            words = encode(codec, raw);
        }
        auto code = elements(2 * rows), linear = elements(2 * rows), quadratic = elements(2 * triples);
        if (tile % 2 == 1) {
            for (size_t off : {size_t(0), rows})
                for (size_t r = 2; r < rows; ++r)
                    linear[off + r] = linear[off + (r % 3 == 1 ? 1 : 0)];
        }
        gpu.test(raw, coeff, code, linear, quadratic);
        for (size_t rep = 0; rep < test_repetitions; ++rep) {
            auto offset = rep * rows;
            auto out = std::span(sums).subspan(rep * 3 * n, 3 * n);
            for (size_t i = 0; i < n; ++i) {
                for (size_t r = 0; r < rows; ++r) {
                    size_t j = r * n + i;
                    out[i] += words[j] * code[offset + r];
                    out[n + i] += words[j] * coeff[offset * n + j] * linear[offset + r];
                }
                size_t x = (rows - 3 * triples) * n + i;
                for (size_t t = 0; t < triples; ++t) {
                    out[2 * n + i] += (words[x] * words[x + n] - words[x + 2 * n]) *
                                      quadratic[rep * triples + t];
                    x += 3 * n;
                }
            }
        }
    }
    if (gpu.finish_tests() != sums) throw std::runtime_error("WebGPU test vector mismatch");
    // A new pass can reuse a coefficient address with different contents.
    std::fill(coeff.begin(), coeff.end(), F(0));
    std::vector<F> zero(2 * rows), one(2 * rows, 1);
    gpu.reset_tests();
    gpu.test(raw, coeff, zero, one, {});
    if (gpu.finish_tests() != std::vector<F>(test_rows * n))
        throw std::runtime_error("WebGPU reset retained stale tests or coefficients");
}

// Optional isolated tile benchmark. Timings include upload, dispatch,
// downloads and synchronization. Full proving timings belong to the CLI.
void benchmark(size_t k) {
    GPU gpu(k);
    constexpr size_t cells = 524288, repeats = 24;
    const size_t rows = cells / k;
    auto raw = elements(cells), coeff = elements(8 * cells);
    auto code = elements(2 * rows), linear = elements(2 * rows), quad = elements(2 * (rows / 3));
    for (size_t off : {size_t(0), rows})
        for (size_t r = 2; r < rows; ++r)
            linear[off + r] = linear[off + (r % 3 == 1 ? 1 : 0)];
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
        check_plan(GPU(1024), 1024, NttVariant::radix4);
        check_plan(GPU(2048), 2048, {8, 2048});
        check_plan(GPU(131072), 131072, {8, 2048});
        compare(131072, 3, 1, 2, {8, 2048});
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
        // At K=16384 each tile needs at least one fused radix-16 pass
        // on the forward path when enabled. Include the shorter remainders.
        for (auto tile : {256u, 512u, 1024u, 2048u}) {
            for (auto radix : {2u, 4u, 8u, 16u}) {
                auto mode = parse_ntt("r" + std::to_string(radix) + "-t" + std::to_string(tile));
                if (mode != NttVariant{radix, tile}) throw std::runtime_error("Wrong NTT mode");
                compare(16384, 3, 1, 2, mode);
            }
        }
        for (auto tile : {1024u, 2048u}) {
            compare(tile, 3, 1, 2, {16, tile});
            try {
                GPU invalid(tile / 2, {16, tile});
                throw std::runtime_error("WebGPU accepted a tile larger than K");
            } catch (const std::invalid_argument&) {}
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
