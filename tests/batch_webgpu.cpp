// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <atomic>
#include <format>
#include <stdexcept>
#include <string_view>
#include <zkp/batch/webgpu.hpp>

using namespace ligero::vm::zkp::batch;

static std::array<Words, 3> reference_tests(const Encoding& enc,
                                            const std::vector<Words>& witnesses, View masks,
                                            std::vector<Row> coefficients,
                                            const std::vector<Weights>& weights) {
    const size_t n = 4 * enc.packing();
    for (auto& row : coefficients) enc.encode(row);
    Tests tests;
    for (auto& row : tests) row.resize(n);
    Row v(coefficients.size());
    for (size_t j = 0; j < n; ++j) {
        // Accumulate directly over all instances, independent of the GPU reduction.
        for (size_t i = 0; i < witnesses.size(); ++i) {
            const auto& w = weights[i];
            mpz_class linear;
            for (size_t r = 0; r < v.size(); ++r) {
                load(v[r], witnesses[i], r * n + j);
                tests[0][j] += v[r] * w.code[r];
                linear += v[r] * coefficients[r][j];
            }
            tests[1][j] += linear * w.linear;
            size_t x = v.size() - 3 * w.quadratic.size();
            for (const auto& q : w.quadratic) {
                tests[2][j] += (v[x] * v[x + 1] - v[x + 2]) * q;
                x += 3;
            }
        }
        for (auto& row : tests) Field::reduce(row[j], row[j]);
    }
    add_masks(tests, masks);
    std::array<Words, 3> result;
    for (size_t r = 0; r < tests.size(); ++r) append(result[r], tests[r]);
    return result;
}

static void compare(size_t k, size_t instances, size_t rows, size_t triples) {
    const size_t n = 4 * k;
    Encoding enc(k);
    gmp_randclass rng(gmp_randinit_mt);
    rng.seed(12345ul);

    // Give all paths identical full-width field elements. Include boundary
    // values in every input row, including both double-length masks.
    auto random_row = [&](size_t length) {
        Row values(length);
        for (auto& x : values) x = rng.get_z_range(Field::modulus);
        values[0] = 0;
        values[1] = 1;
        values.back() = Field::modulus - 1;
        return values;
    };
    auto row = [&](size_t length, Words& input, Words& expected) {
        Row values = random_row(length);
        append(input, values);
        enc.encode(values);
        append(expected, values);
    };
    std::vector<Words> witnesses(instances), cpu(instances);
    for (size_t i = 0; i < instances; ++i)
        for (size_t r = 0; r < rows; ++r) row(k, witnesses[i], cpu[i]);
    Words masks, cpu_masks;
    for (size_t length : {k, 2 * k, 2 * k}) row(length, masks, cpu_masks);

    auto check_words = [&](View expected, View result, std::string_view label, size_t width) {
        if (expected.size() != result.size())
            throw std::runtime_error(std::format("K={} rows={} unexpected {} size", k, rows, label));
        const auto mismatch = std::mismatch(expected.begin(), expected.end(), result.begin());
        if (mismatch.first != expected.end()) {
            const size_t pos = mismatch.first - expected.begin();
            throw std::runtime_error(std::format(
                "K={} rows={} {} row {} column {} limb {} expected {:08x}, got {:08x}",
                k, rows, label, pos / limbs / width, pos / limbs % width, pos % limbs,
                *mismatch.first, *mismatch.second));
        }
    };

    auto hashes = reduce(0, instances, 1, [&](size_t i) {
        return hash_columns(cpu[i], n);
    }, hash_pair);
    Tree expected;
    expected = hash_pair(std::move(hashes), hash_columns(cpu_masks, n));
    auto check_tree = [&](const Tree& actual) {
        if (actual.size() != expected.size())
            throw std::runtime_error("Unexpected WebGPU Merkle tree size");
        // Compare from the leaves up to localize a column or parent mismatch.
        for (size_t i = expected.size(); i-- > 0;)
            if (actual[i] != expected[i])
                throw std::runtime_error(std::format(
                    "K={} rows={} Merkle node {} differs", k, rows, i));
    };
    {
        WebGPUBatch gpu(enc, Cache::Host, rows);
        auto cached = witnesses;
        auto cached_masks = masks;
        check_tree(gpu.commit(cached, cached_masks));
        if (cached.size() != instances)
            throw std::runtime_error("WebGPU changed the instance count");
        for (size_t i = 0; i < instances; ++i)
            check_words(cpu[i], cached[i], std::format("instance {}", i), n);
        check_words(cpu_masks, cached_masks, "masks", n);
    }

    std::vector<Row> coefficients(rows);
    for (auto& c : coefficients) c = random_row(k);
    std::vector<Weights> weights(instances);
    for (auto& w : weights) {
        w.code.resize(rows);
        w.quadratic.resize(triples);
        for (auto& x : w.code) x = rng.get_z_range(Field::modulus);
        w.linear = rng.get_z_range(Field::modulus);
        for (auto& q : w.quadratic) q = rng.get_z_range(Field::modulus);
    }
    auto require_invalid = [](auto fn) {
        try { fn(); }
        catch (const std::invalid_argument&) { return; }
        throw std::runtime_error("Accepted invalid WebGPU batch input");
    };
    const auto expected_tests = reference_tests(enc, cpu, cpu_masks, coefficients, weights);
    auto check_tests = [&](const std::array<Words, 3>& actual) {
        constexpr std::array labels = {"code", "linear", "quadratic"};
        for (size_t r = 0; r < labels.size(); ++r)
            check_words(expected_tests[r], actual[r], labels[r], n);
    };

    // Span both endpoints and check the original rows survive evaluation.
    std::vector<size_t> indices(samples);
    for (size_t j = 0; j < samples; ++j) indices[j] = j * (n - 1) / (samples - 1);
    Words opened;
    auto gather_cpu = [&](View source) {
        const auto part = pull(source, n, indices);
        opened.insert(opened.end(), part.begin(), part.end());
    };
    for (const auto& witness : cpu) gather_cpu(witness);
    gather_cpu(cpu_masks);
    {
        WebGPUBatch resident(enc, Cache::Device, rows);
        auto raw = witnesses;
        auto raw_masks = masks;
        check_tree(resident.commit(raw, raw_masks));
        if (raw.size() != instances || !raw_masks.empty() ||
            std::any_of(raw.begin(), raw.end(), [](const Words& w) { return !w.empty(); }))
            throw std::runtime_error("Unexpected host cache after device-resident commit");
        const auto first = coefficients[0][0];
        coefficients[0][0] = Field::modulus;
        require_invalid([&] { resident.evaluate(coefficients, weights); });
        coefficients[0][0] = first;
        check_tests(resident.evaluate(coefficients, weights));
        check_words(opened, resident.gather(indices), "opening", samples);
        indices[0] = indices[1];
        require_invalid([&] { resident.gather(indices); });
        indices[0] = 0;
        resident.release();
        require_invalid([&] { resident.gather(indices); });
    }

    // Each stage gets a fresh stream. Check counts after the workers join so
    // a missed or repeated generation cannot hide behind concurrent prefetch.
    auto replay_stage = [&](std::string_view name, auto run) {
        std::vector<std::atomic<size_t>> calls(instances);
        {
            WitnessStream stream(instances, std::min<size_t>(instances, 3), [&](size_t i) {
                ++calls.at(i);
                return witnesses.at(i);
            });
            run(stream);
        }
        for (size_t i = 0; i < instances; ++i) {
            const auto count = calls[i].load();
            if (count != 1)
                throw std::runtime_error(std::format(
                    "{} generated witness {} {} times", name, i, count));
        }
    };
    WebGPUBatch replay(enc, Cache::Regenerate, rows);
    std::vector<Words> empty;
    replay_stage("commit", [&](WitnessStream& stream) {
        check_tree(replay.commit(empty, masks, &stream));
    });
    if (!empty.empty())
        throw std::runtime_error("Regeneration populated a host witness cache");
    require_invalid([&] { replay.evaluate(coefficients, weights); });
    {
        WitnessStream wrong(instances + 1, 1, [&](size_t) { return Words{}; });
        require_invalid([&] { replay.gather(indices, &wrong); });
    }
    replay_stage("evaluate", [&](WitnessStream& stream) {
        check_tests(replay.evaluate(coefficients, weights, &stream));
    });
    replay_stage("gather", [&](WitnessStream& stream) {
        check_words(opened, replay.gather(indices, &stream), "regenerated opening", samples);
    });
    replay.release();
}

int main() {
    compare(1024, 5, 4, 1);
    compare(32768, 1, 4, 1);
    // Exercise odd and even SHA-256 tails, multi-triple tests, and two linear rows.
    compare(1024, 3, 7, 2);
    compare(1024, 3, 13, 4);
    compare(1024, 3, 8, 2);
    // Cross a full 16-instance upload window with an uneven final subtree.
    compare(1024, 17, 7, 2);
}
