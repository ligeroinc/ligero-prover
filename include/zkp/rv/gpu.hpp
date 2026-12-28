// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <crypto.hpp>
#else
#include <zkp/batch/protocol.hpp>
#endif
#include <zkp/rv/field.hpp>
#include <zkp/rv/ntt.hpp>

namespace ligero::vm::zkp::rv {

// Single submitter. Each raw tile contains complete K-element message rows,
// at most 64 MiB after encoding. Coefficients (messages in the browser,
// codewords natively) must remain immutable at their original addresses
// until finish_tests(), next_family() or the next reset_tests().
class GPU {
public:
#ifdef __EMSCRIPTEN__
    explicit GPU(const Codec& codec);
    void next_family();
#else
    explicit GPU(size_t k) : GPU(k, parse_ntt(default_ntt_name(k))) {}
    GPU(size_t k, NttVariant variant);
    size_t ntt_dispatches() const;
    size_t opening_prefix() const;
#endif
    ~GPU();
    const std::string& adapter() const;

    // Fold a power-of-two chunk on device. A partial last chunk is valid.
    static constexpr size_t commitment_chunk = 8192;
    // An auxiliary tile consists of X,Y,Z triples. Before its NTT the
    // device fills Y=Z/X at data positions, preserving all private tails.
    void push(std::span<const F> tile, bool encoded, bool auxiliary = false);
    batch::Digests finish_commit();
    batch::Digests commit(std::span<const F> raw);
    // Deferred pruned openings are returned in order by the next nondeferred
    // gather. Limit the combined result to 16 MiB and flush before other work.
    std::vector<F> gather(std::span<const F> raw, std::span<const size_t> indices,
                          bool auxiliary = false, bool defer = false);
    void invert(std::span<F> values);

    // A tile contains ordinary rows followed by contiguous X,Y,Z triples.
    // Coefficients and each weight vector are repetition-major. One witness
    // encoding feeds both tests. Output is [repetition][code,linear,quad][N].
    void reset_tests();
    void test(std::span<const F> raw, std::span<const F> coeff,
              std::span<const F> code_weights, std::span<const F> linear_weights,
              std::span<const F> quadratic_weights, bool auxiliary = false);
    std::vector<F> finish_tests();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ligero::vm::zkp::rv
