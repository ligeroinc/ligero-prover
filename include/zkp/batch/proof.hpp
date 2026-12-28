// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include <zkp/finite_field_gmp.hpp>
#include <zkp/proof_serializer.hpp>

namespace ligero::vm::zkp::batch {

using Digest = params::hasher::digest;
using Tree = merkle_tree<params::hasher>;

struct Statement {
    size_t k;
    size_t instances;
    Digest program_hash;
    std::string reference;
    size_t witness_rows; // derived locally from the public program and K
};

struct Proof {
    Digest root;
    std::array<std::vector<uint32_t>, 3> tests;
    Tree::decommitment opening{};
    std::vector<uint32_t> samples;
};

namespace proof_io {

struct Shape {
    explicit Shape(const Statement& s) {
        if (!std::has_single_bit(s.k) || s.k <= params::sample_size ||
            s.k > UINT32_MAX / 4 || !s.instances || s.instances > UINT32_MAX ||
            s.witness_rows < 4 || s.witness_rows > UINT32_MAX)
            throw std::invalid_argument("Invalid batch dimensions");
        n = 4 * s.k;
        test_words = n * bn254_gmp::num_u32_limbs;
        constexpr size_t words_per_opening = params::sample_size * bn254_gmp::num_u32_limbs;
        if (s.witness_rows * s.instances > std::numeric_limits<int>::max() / words_per_opening)
            throw std::invalid_argument("Batch exceeds the protobuf size limit");
        sample_words = (s.witness_rows * s.instances + 3) * words_per_opening;
        // Packed fixed32 vectors, at most one sibling per sample per level,
        // and room for metadata, leaf indices and protobuf tags.
        max_bytes = (3 * test_words + sample_words) * sizeof(uint32_t) +
                    params::sample_size * std::countr_zero(n) * 40 + 4096;
        if (max_bytes > std::numeric_limits<int>::max())
            throw std::invalid_argument("Batch exceeds the protobuf size limit");
    }

    void check_indices(const auto& indices) const {
        if (indices.size() != params::sample_size ||
            std::adjacent_find(indices.begin(), indices.end(), std::greater_equal<>()) != indices.end() ||
            indices[params::sample_size - 1] >= n)
            throw std::runtime_error("Invalid batch opening indices");
    }

    uint64_t n, test_words, sample_words, max_bytes;
};

} // namespace proof_io

inline void write_proof(const std::string& path, const Statement& s, const Proof& proof) {
    const proof_io::Shape shape(s);
    shape.check_indices(proof.opening.known_index());
    if (proof.opening.size() != 2 * shape.n - 1 || proof.samples.size() != shape.sample_words ||
        std::any_of(proof.tests.begin(), proof.tests.end(),
                    [&](const auto& test) { return test.size() != shape.test_words; }))
        throw std::invalid_argument("Batch proof dimensions do not match the statement");

    ligero::v1::ProofMetadata metadata;
    metadata.set_proof_schema_version(1);
    metadata.set_proof_type(ligero::common::v1::PROOF_TYPE_INSTANCE_BATCH);
    metadata.set_instance_count(s.instances);
    metadata.set_packing_size(s.k);
    metadata.set_codeword_size(shape.n);
    metadata.set_sample_size(params::sample_size);
    digest_to_proto(metadata.mutable_program_hash(), s.program_hash);
    const auto bytes = serialize_proof(proof.root, proof.tests[0], proof.tests[1],
                                       proof.tests[2], proof.opening, proof.samples, &metadata);
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.write(bytes.data(), bytes.size());
    out.close();
}

inline Proof read_proof(const std::string& path, const Statement& s) {
    const proof_io::Shape shape(s);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        throw std::runtime_error("Cannot open batch proof " + path);
    const std::streamoff size = in.tellg();
    if (size <= 0 || static_cast<uint64_t>(size) > shape.max_bytes)
        throw std::runtime_error("Invalid batch proof size");
    std::string bytes(size, '\0');
    ligero::v1::LigeroProofEnvelope envelope;
    if (!in.seekg(0).read(bytes.data(), size) || !envelope.ParseFromString(bytes) ||
        !envelope.has_ligero_proof())
        throw std::runtime_error("Invalid batch proof envelope");

    const auto& metadata = envelope.metadata();
    Digest program_hash;
    proto_to_digest(program_hash, metadata.program_hash());
    if (metadata.proof_schema_version() != 1 ||
        metadata.proof_type() != ligero::common::v1::PROOF_TYPE_INSTANCE_BATCH ||
        metadata.instance_count() != s.instances || metadata.packing_size() != s.k ||
        metadata.codeword_size() != shape.n || metadata.sample_size() != params::sample_size ||
        program_hash != s.program_hash)
        throw std::runtime_error("Batch proof metadata does not match the statement");

    const auto& payload = envelope.ligero_proof();
    const auto& tree = payload.merkle_tree();
    shape.check_indices(tree.leaf_indices());
    if (tree.algorithm() != ligero::common::v1::HASH_ALGORITHM_SHA256 ||
        payload.encoded_code().values_size() != shape.test_words ||
        payload.encoded_linear().values_size() != shape.test_words ||
        payload.encoded_quadratic().values_size() != shape.test_words ||
        payload.sampled_data().values_size() != shape.sample_words)
        throw std::runtime_error("Invalid batch proof payload");

    Proof proof;
    proto_to_decommitment(proof.opening, proof.root, tree, 2 * shape.n - 1);
    fixed32_to_u32_vec(proof.tests[0], payload.encoded_code());
    fixed32_to_u32_vec(proof.tests[1], payload.encoded_linear());
    fixed32_to_u32_vec(proof.tests[2], payload.encoded_quadratic());
    fixed32_to_u32_vec(proof.samples, payload.sampled_data());
    return proof;
}

} // namespace ligero::vm::zkp::batch
