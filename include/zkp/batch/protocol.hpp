// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <chrono>
#include <future>
#include <numeric>
#include <span>
#include <utility>

#include <openssl/rand.h>
#include <util/csprng.hpp>
#include <util/portable_sample.hpp>
#include <zkp/batch/edit.hpp>
#include <zkp/batch/encoding.hpp>
#include <zkp/batch/proof.hpp>
#include <zkp/random.hpp>

namespace ligero::vm::zkp::batch {

using Field = bn254_gmp;
using Row = std::vector<mpz_class>;
using Tests = std::array<Row, 3>; // code, linear, quadratic
using Words = std::vector<uint32_t>;
using View = std::span<const uint32_t>;
using Digests = std::vector<Digest>;
constexpr size_t limbs = Field::num_u32_limbs;
constexpr size_t samples = params::sample_size;
static_assert(std::endian::native == std::endian::little);

// Each subtree owns a contiguous range. Worker count changes scheduling only,
// including for an odd-sized batch. Limit live tasks without a thread per leaf.
template<class Leaf, class Join>
auto reduce(size_t first, size_t count, size_t workers, const Leaf& leaf, const Join& join)
    -> std::invoke_result_t<Leaf, size_t> {
    if (!count) throw std::invalid_argument("Cannot reduce an empty batch");
    if (count == 1) return leaf(first);
    const size_t left = count / 2;
    if (workers > 1) {
        auto a = std::async(std::launch::async, [&] {
            return reduce(first, left, workers / 2, leaf, join);
        });
        auto b = reduce(first + left, count - left, workers - workers / 2, leaf, join);
        return join(a.get(), std::move(b));
    }
    auto a = reduce(first, left, 1, leaf, join);
    auto b = reduce(first + left, count - left, 1, leaf, join);
    return join(std::move(a), std::move(b));
}

inline Digest fresh_seed() {
    Digest seed;
    if (RAND_priv_bytes(seed.data, sizeof(seed.data)) != 1)
        throw std::runtime_error("Cannot generate private padding seed");
    return seed;
}

inline byte_view bytes(View words) {
    return {reinterpret_cast<const uint8_t*>(words.data()), words.size_bytes()};
}

inline void append(Words& out, const Row& row) {
    const size_t offset = out.size();
    out.resize(offset + row.size() * limbs);
    for (size_t i = 0; i < row.size(); ++i)
        mpz_export(out.data() + offset + i * limbs, nullptr, -1, sizeof(uint32_t),
                   0, 0, row[i].get_mpz_t());
}

inline void load(mpz_class& value, View words, size_t index) {
    mpz_import(value.get_mpz_t(), limbs, -1, sizeof(uint32_t), 0, 0,
               words.data() + index * limbs);
    if (value >= Field::modulus)
        throw std::runtime_error("Noncanonical field element in proof");
}

inline Digest challenge(const Statement& s, const Digest& root) {
    return hash<params::hasher>("Ligero/EditBatch/v1/commit", s.program_hash,
                                uint64_t(s.k), uint64_t(samples), uint64_t(s.instances),
                                uint64_t(s.reference.size()), s.reference, root);
}

inline std::vector<size_t> sample_columns(const Digest& seed, const Proof& proof, size_t n) {
    auto key = hash<params::hasher>("Ligero/EditBatch/v1/open", seed,
                                    bytes(proof.tests[0]), bytes(proof.tests[1]),
                                    bytes(proof.tests[2]));
    aes256ctr_engine<uint32_t> engine(key.data, params::iv);
    std::vector<size_t> population(n), indices;
    std::iota(population.begin(), population.end(), 0);
    portable_sample(population.begin(), population.end(), std::back_inserter(indices),
                    samples, engine);
    std::sort(indices.begin(), indices.end());
    return indices;
}

// Hash each instance's rows at a column, then hash pairs of instance
// subtrees. The final leaf also binds the three batch masks for this column.
inline Digests hash_columns(View words, size_t width) {
    params::hasher h;
    Digests result(width);
    for (size_t i = 0; i < width; ++i) {
        for (size_t j = i; j < words.size() / limbs; j += width)
            h << bytes(words.subspan(j * limbs, limbs));
        result[i] = h.flush_digest();
    }
    return result;
}

inline Digests hash_pair(Digests left, const Digests& right) {
    params::hasher h;
    for (size_t i = 0; i < left.size(); ++i) {
        h << "Ligero/EditBatch/v1/pair";
        h << left[i] << right[i];
        left[i] = h.flush_digest();
    }
    return left;
}

inline Words pull(View words, size_t n, const std::vector<size_t>& indices) {
    Words result;
    result.reserve(words.size() / n * indices.size());
    for (size_t offset = 0; offset < words.size(); offset += n * limbs) {
        for (auto col : indices) {
            auto x = words.subspan(offset + col * limbs, limbs);
            result.insert(result.end(), x.begin(), x.end());
        }
    }
    return result;
}

// Each X/Y/Z triple shares the same position within its three rows.
struct RowCounts {
    size_t linear, triples;

    size_t total() const { return linear + 3 * triples; }

    static RowCounts for_packing(const EditRows& trace, size_t k) {
        if (!std::has_single_bit(k) || k <= samples)
            throw std::invalid_argument("Invalid batch dimensions");
        const size_t width = k - samples;
        return {1 + (trace.linear_count - 1) / width, 1 + (trace.quadratic_count - 1) / width};
    }

    static size_t smallest_payload(const EditRows& trace, size_t instances) {
        // Three length-4K polynomials and 192 samples from every row.
        // Larger K cannot help after both families fit in one group.
        size_t best_k = 0;
        uint64_t best = UINT64_MAX;
        for (size_t k = std::bit_ceil(samples + 1); k <= UINT32_MAX / 4; k *= 2) {
            const auto rows = for_packing(trace, k).total();
            const uint64_t elements = 12 * k + samples * (rows * instances + 3);
            if (elements < best) {
                best = elements;
                best_k = k;
            }
            if (rows == 4) break;
        }
        return best_k;
    }
};

struct Weights {
    Row code, quadratic;
    mpz_class linear;
};

// Build the unencoded linear rows once using the public statement. The
// challenge rho is independent of the VM's linear constraint challenges.
struct ChallengeInputs {
    EditRows coefficients;
    std::vector<Weights> weights;
    mpz_class constant;

    ChallengeInputs(const Statement& s, const EditProgram& program, const Digest& seed)
        : coefficients(program.coefficients(s.reference, s.k,
              hash<params::hasher>("Ligero/EditBatch/v1/linear", seed).data)),
          weights(s.instances) {
        const auto layout = RowCounts::for_packing(coefficients, s.k);
        if (coefficients.rows.size() != s.witness_rows || layout.total() != s.witness_rows)
            throw std::runtime_error("Wrong coefficient layout");
        mpz_random_engine code(seed.data, params::ivc);
        mpz_random_engine quad(seed.data, params::ivq);
        mpz_random_engine powers(seed.data, params::ivl);
        mpz_class rho, power = 1, sum;
        do { Field::generate_random(rho, powers); } while (rho == 0);
        for (auto& w : weights) {
            w.code.resize(layout.total());
            w.quadratic.resize(layout.triples);
            for (auto& c : w.code) Field::generate_random(c, code);
            for (auto& q : w.quadratic) Field::generate_random(q, quad);
            w.linear = power;
            Field::addmod(sum, sum, power);
            Field::mulmod(power, power, rho);
        }
        Field::mulmod(constant, coefficients.constant, sum);
    }
};

// CPU evaluation, also used for independent verification of device proofs.
struct Challenges : ChallengeInputs {
    Challenges(ChallengeInputs inputs, const Encoding& enc)
        : ChallengeInputs(std::move(inputs)) {
        for (auto& row : coefficients.rows) enc.encode(row);
    }

    Challenges(const Statement& s, const EditProgram& program, const Encoding& enc,
               const Digest& seed)
        : Challenges(ChallengeInputs(s, program, seed), enc) {}

    // The prover visits a block of the full matrix at a time. The verifier
    // uses a compact matrix with just the opened columns, starting at zero.
    Tests evaluate(View words, size_t instance, std::span<const size_t> indices,
                   size_t offset = 0) const {
        const size_t stride = words.size() / (coefficients.rows.size() * limbs);
        const auto& w = weights[instance];
        const size_t width = indices.size();
        Tests tests;
        for (auto& row : tests) row.resize(width);
        Row v(coefficients.rows.size());
        const size_t first_x = v.size() - 3 * w.quadratic.size();
        mpz_class term;
        for (size_t j = 0; j < width; ++j) {
            auto& code = tests[0][j];
            auto& linear = tests[1][j];
            auto& quad = tests[2][j];
            for (size_t r = 0; r < v.size(); ++r) {
                load(v[r], words, r * stride + offset + j);
                code += v[r] * w.code[r];
                linear += v[r] * coefficients.rows[r][indices[j]];
            }
            Field::reduce(code, code);
            Field::reduce(linear, linear);
            // Distribute the same rho^i over all coefficient rows.
            Field::mulmod(linear, linear, w.linear);
            for (size_t t = 0; t < w.quadratic.size(); ++t) {
                const auto x = first_x + 3 * t;
                Field::mulmod(term, v[x], v[x + 1]);
                Field::submod(term, term, v[x + 2]);
                Field::mulmod(term, term, w.quadratic[t]);
                Field::addmod(quad, quad, term);
            }
        }
        return tests;
    }
};

inline Tests add_tests(Tests left, const Tests& right) {
    for (size_t r = 0; r < left.size(); ++r)
        for (size_t j = 0; j < left[r].size(); ++j)
            Field::addmod(left[r][j], left[r][j], right[r][j]);
    return left;
}

inline void add_masks(Tests& tests, View masks, size_t offset = 0) {
    mpz_class x;
    const size_t stride = masks.size() / (3 * limbs);
    for (size_t r = 0; r < tests.size(); ++r) {
        size_t pos = r * stride + offset;
        for (auto& y : tests[r]) {
            load(x, masks, pos++);
            Field::addmod(y, y, x);
        }
    }
}

} // namespace ligero::vm::zkp::batch
