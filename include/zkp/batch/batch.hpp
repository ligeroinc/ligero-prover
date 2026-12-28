// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <zkp/batch/stream.hpp>

namespace ligero::vm::zkp::batch {

struct Timings {
    using Clock = std::chrono::steady_clock;
    Clock::time_point start = Clock::now();
    double stage1, stage2, stage3;
    size_t linear_count, quadratic_count;

    double lap() {
        auto now = Clock::now();
        return std::chrono::duration<double>(now - std::exchange(start, now)).count();
    }
};

enum class Cache { Host, Device, Regenerate };

struct Accelerator {
    const Cache cache;
    explicit Accelerator(Cache mode) : cache(mode) {}
    virtual ~Accelerator() = default;

    // Host mode replaces the inputs with encoded rows. Device mode consumes
    // them and retains the encoded buffers through gathering. Regenerate
    // mode reads one ordered stream per stage and keeps only the masks.
    virtual Tree commit(std::vector<Words>& witnesses, Words& masks,
                        WitnessStream* stream = nullptr) = 0;
    virtual std::array<Words, 3> evaluate(std::span<const Row> coefficients,
                                          const std::vector<Weights>& weights,
                                          WitnessStream* stream = nullptr) = 0;
    virtual Words gather(std::span<const size_t> indices, WitnessStream* stream = nullptr) = 0;
    virtual void release() noexcept = 0;
};

class Batch {
public:
    Batch(const EditProgram& program, std::string reference, size_t k,
          size_t instances, size_t workers)
        : program_(program),
          s_(describe(program, std::move(reference), k, instances)),
          n_(proof_io::Shape(s_).n), workers_(std::min(workers, instances)), enc_(s_.k) {
        if (!workers_)
            throw std::invalid_argument("Invalid batch configuration");
    }

    const Statement& statement() const { return s_; }

    const Encoding& encoding() const { return enc_; }

    Proof prove(const std::vector<std::string>& secrets, Timings& times,
                Accelerator* accelerate = nullptr) const {
        if (secrets.size() != s_.instances)
            throw std::invalid_argument("Wrong number of private strings");
        times.start = Timings::Clock::now();
        const bool replay = accelerate && accelerate->cache == Cache::Regenerate;
        const bool gpu_tests = accelerate && accelerate->cache != Cache::Host;
        // Release device state after the last timer and on any failed pass.
        struct ReleaseCache {
            Accelerator* gpu;
            ~ReleaseCache() { if (gpu) gpu->release(); }
        } cleanup{gpu_tests ? accelerate : nullptr};
        Proof proof;

        // Private per-proof seeds reproduce the exact padded rows each time
        // the VM runs, independent of scheduling. Never include them in Proof.
        Digests padding(s_.instances);
        std::generate(padding.begin(), padding.end(), fresh_seed);
        std::vector<std::pair<size_t, size_t>> slots(s_.instances);
        auto generate = [&](size_t i) {
            auto wit = program_.witness(secrets[i], s_.reference, s_.k, padding[i].data);
            const std::pair counts{wit.linear_count, wit.quadratic_count};
            if (wit.rows.size() != s_.witness_rows || (slots[i].first && slots[i] != counts))
                throw std::runtime_error("Inconsistent witness layout");
            slots[i] = counts;
            return pack(wit.rows, !accelerate);
        };
        auto with_stream = [&](auto stage) {
            if (!replay) return stage(nullptr);
            WitnessStream stream(s_.instances, workers_, generate);
            return stage(&stream);
        };

        // Stage 1. In replay mode no batch-sized witness matrix is allocated.
        std::vector<Words> cache;
        Digests columns;
        if (!replay) {
            cache.resize(s_.instances);
            columns = reduce(0, s_.instances, workers_, [&](size_t i) {
                cache[i] = generate(i);
                return accelerate ? Digests{} : hash_columns(cache[i], n_);
            }, hash_pair);
        }
        auto mask_rows = make_masks(s_.k, fresh_seed().data);
        auto masks = pack(mask_rows, !accelerate);
        Tree tree;
        if (accelerate) {
            tree = with_stream([&](WitnessStream* stream) {
                return accelerate->commit(cache, masks, stream);
            });
        } else {
            tree = hash_pair(std::move(columns), hash_columns(masks, n_));
        }
        proof.root = tree.root();
        times.stage1 = times.lap();

        // Stage 2. All workers read the same coefficient rows. Add the three
        // masks just once, after summing the contributions from all instances.
        const auto seed = challenge(s_, proof.root);
        ChallengeInputs inputs(s_, program_, seed);
        times.linear_count = inputs.coefficients.linear_count;
        times.quadratic_count = inputs.coefficients.quadratic_count;
        for (const auto& [linear, quadratic] : slots)
            if (linear != times.linear_count || quadratic != times.quadratic_count)
                throw std::runtime_error("Instance layout differs from the public template");
        if (gpu_tests) {
            proof.tests = with_stream([&](WitnessStream* stream) {
                return accelerate->evaluate(inputs.coefficients.rows, inputs.weights, stream);
            });
        } else {
            proof.tests = cpu_tests(Challenges(std::move(inputs), enc_), cache, masks);
        }
        times.stage2 = times.lap();

        // Stage 3. Open the same columns in every instance, in instance order.
        const auto indices = sample_columns(seed, proof, n_);
        proof.opening = tree.decommit(indices);
        if (gpu_tests) {
            proof.samples = with_stream([&](WitnessStream* stream) {
                return accelerate->gather(indices, stream);
            });
        } else {
            proof.samples = cpu_gather(cache, masks, indices);
        }
        times.stage3 = times.lap();
        return proof;
    }

    // Verification needs only the public statement and proof, never the
    // prover's cached rows, private inputs or linear template.
    void verify(const Proof& proof) const {
        const auto seed = challenge(s_, proof.root);
        const auto indices = sample_columns(seed, proof, n_);
        if (proof.opening.size() != 2 * n_ - 1 || proof.opening.known_index() != indices ||
            proof.samples.size() != (s_.witness_rows * s_.instances + 3) * samples * limbs)
            throw std::runtime_error("Wrong batch openings");
        const View opened(proof.samples);
        auto witness = [&](size_t i) {
            const size_t width = s_.witness_rows * samples * limbs;
            return opened.subspan(i * width, width);
        };
        const View masks = opened.last(3 * samples * limbs);
        auto leaves = reduce(0, s_.instances, workers_, [&](size_t i) {
            return hash_columns(witness(i), samples);
        }, hash_pair);
        leaves = hash_pair(std::move(leaves), hash_columns(masks, samples));
        if (Tree::recommit(leaves, proof.opening) != proof.root)
            throw std::runtime_error("Column commitment mismatch");

        const Challenges checks(s_, program_, enc_, seed);
        auto expected = reduce(0, s_.instances, workers_, [&](size_t i) {
            return checks.evaluate(witness(i), i, indices);
        }, add_tests);
        add_masks(expected, masks);
        for (size_t r = 0; r < expected.size(); ++r) {
            if (proof.tests[r].size() != n_ * limbs)
                throw std::runtime_error("Incorrect test polynomial size");
            Row row(n_);
            for (size_t j = 0; j < n_; ++j) load(row[j], proof.tests[r], j);
            for (size_t j = 0; j < samples; ++j)
                if (row[indices[j]] != expected[r][j])
                    throw std::runtime_error("Opened column does not match batch test");
            enc_.decode(row, r == 0 ? s_.k : 2 * s_.k);
            if (r == 1) {
                mpz_class total = checks.constant;
                for (size_t j = 0; j < s_.k - samples; ++j)
                    Field::addmod(total, total, row[j]);
                if (total != 0) throw std::runtime_error("Linear test failed");
            } else if (r == 2) {
                for (size_t j = 0; j < s_.k - samples; ++j)
                    if (row[j] != 0) throw std::runtime_error("Quadratic test failed");
            }
        }
    }

private:
    static Statement describe(const EditProgram& program, std::string reference,
                              size_t k, size_t instances) {
        if (reference.empty() || !instances || instances > UINT32_MAX)
            throw std::invalid_argument("Invalid batch dimensions");
        // Count slots on a public dummy execution before allocating buffers
        // or parsing a proof. Never infer the row count from untrusted bytes.
        const auto trace = program.witness(reference, reference, 8192, Digest{}.data);
        if (!k) k = RowCounts::smallest_payload(trace, instances);
        return {k, instances, hash<params::hasher>(byte_view(program.bytes())),
                std::move(reference), RowCounts::for_packing(trace, k).total()};
    }

    std::array<Words, 3> cpu_tests(const Challenges& checks, const std::vector<Words>& cache,
                                   View masks) const {
        std::array<Words, 3> result;
        std::vector<size_t> columns(n_);
        std::iota(columns.begin(), columns.end(), 0);
        // Limit live GMP temporaries at each level of the reduction tree.
        constexpr size_t block = 8192;
        for (auto& row : result) row.reserve(n_ * limbs);
        for (size_t pos = 0; pos < n_; pos += block) {
            const auto slice = std::span(columns).subspan(pos, std::min(block, n_ - pos));
            auto tests = reduce(0, s_.instances, workers_, [&](size_t i) {
                return checks.evaluate(cache[i], i, slice, pos);
            }, add_tests);
            add_masks(tests, masks, pos);
            for (size_t r = 0; r < tests.size(); ++r) append(result[r], tests[r]);
        }
        return result;
    }

    Words cpu_gather(const std::vector<Words>& cache, View masks,
                     const std::vector<size_t>& indices) const {
        auto concat = [](Words left, const Words& right) {
            left.insert(left.end(), right.begin(), right.end());
            return left;
        };
        auto opened = reduce(0, s_.instances, workers_, [&](size_t i) {
            return pull(cache[i], n_, indices);
        }, concat);
        return concat(std::move(opened), pull(masks, n_, indices));
    }

    Words pack(auto& rows, bool encode) const {
        Words result;
        size_t elements = 0;
        for (const auto& row : rows) elements += encode ? n_ : row.size();
        result.reserve(elements * limbs);
        for (auto& row : rows) {
            if (encode) enc_.encode(row);
            append(result, row);
            Row{}.swap(row);
        }
        return result;
    }

    EditProgram program_;
    Statement s_;
    size_t n_, workers_;
    Encoding enc_;
};

} // namespace ligero::vm::zkp::batch
