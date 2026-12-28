// SPDX-License-Identifier: Apache-2.0
#include <zkp/batch/batch.hpp>

using namespace ligero::vm::zkp::batch;

static void reject(auto action, std::string_view reason) {
    try {
        action();
    } catch (const std::exception& ex) {
        if (std::string_view(ex.what()).find(reason) != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("Expected rejection: " + std::string(reason));
}

// Check a column directly, scaling each template coefficient before the
// product. This is independent of the prover's tree and dot-product order.
static void check_linear_column(const Statement& s, const EditProgram& program, const Proof& proof) {
    const Challenges checks(s, program, Encoding(s.k), challenge(s, proof.root));
    const auto column = proof.opening.known_index().front();
    const auto& rho = checks.weights.at(1).linear;
    mpz_class power = 1, constant, linear, value;
    for (size_t i = 0; i < s.instances; ++i) {
        if (checks.weights[i].linear != power)
            throw std::runtime_error("Incorrect instance power");
        constant += power * checks.coefficients.constant;
        for (size_t r = 0; r < s.witness_rows; ++r) {
            load(value, proof.samples, (s.witness_rows * i + r) * samples);
            linear += (power * checks.coefficients.rows[r][column]) * value;
        }
        power = (power * rho) % Field::modulus;
    }
    load(value, proof.samples, (s.witness_rows * s.instances + 1) * samples);
    linear += value;
    load(value, proof.tests[1], column);
    if (linear % Field::modulus != value || constant % Field::modulus != checks.constant)
        throw std::runtime_error("Shared linear template mismatch");
}

int main(int argc, char** argv) {
    if (argc != 3) throw std::invalid_argument("Expected WASM and test output paths");
    const EditProgram program(argv[1]);
    Timings times;
    reject([&] { Batch(program, "a", 1u << 26, 1, 1); }, "protobuf size limit");
    reject([&] { Batch(program, "a", 1024, 0, 1); }, "dimensions");
    reject([&] { Batch(program, "a", 1024, 1, 0); }, "configuration");
    // An uneven tree must yield the same openings under different schedules.
    const Batch parallel(program, "a", 1024, 5, 3);
    const Batch serial(program, "a", 1024, 5, 1);
    const std::vector<std::string> words{"a", "b", "c", "d", "e"};
    auto proof = parallel.prove(words, times);
    check_linear_column(parallel.statement(), program, proof);
    write_proof(argv[2], parallel.statement(), proof);
    serial.verify(read_proof(argv[2], serial.statement()));
    parallel.verify(serial.prove(words, times));

    auto other = serial.statement();
    --other.instances;
    reject([&] { read_proof(argv[2], other); }, "metadata");
    reject([&] { Batch(program, "b", 1024, 5, 1).verify(proof); }, "openings");
    proof.samples[4 * 4 * samples * limbs] ^= 1; // last instance
    reject([&] { serial.verify(proof); }, "commitment");
    proof.samples[4 * 4 * samples * limbs] ^= 1;
    proof.samples.back() ^= 1; // batch mask
    reject([&] { serial.verify(proof); }, "commitment");
    proof.samples.back() ^= 1;
    for (auto& test : proof.tests) {
        test[0] ^= 1;
        reject([&] { serial.verify(proof); }, "openings");
        test[0] ^= 1;
    }
    proof.samples.pop_back();
    reject([&] { serial.verify(proof); }, "openings");
    reject([&] { write_proof(argv[2], serial.statement(), proof); }, "dimensions");

    // K=0 selects the smallest field payload. Each instance starts fresh,
    // even if the previous instance has room left in its last row.
    for (auto [count, k] : {std::pair{100, 16384}, {200, 16384}, {500, 32768}}) {
        const Batch chosen(program, "abcdef", 0, count, 8);
        if (chosen.statement().k != k)
            throw std::runtime_error("Unexpected packing for demo inputs");
        // Even the largest allowed multiproof for the chosen packing fits
        // below the fixed field payload of every alternative in this demo.
        const auto trace = program.witness("abcdef", "abcdef", 8192, Digest{}.data);
        const auto upper = proof_io::Shape(chosen.statement()).max_bytes;
        for (size_t candidate = 256; candidate <= 65536; candidate *= 2) {
            if (candidate == k) continue;
            // Compute the lower bound without constructing an envelope.
            // Some small packings already exceed protobuf's size limit.
            const auto rows = RowCounts::for_packing(trace, candidate).total();
            const auto lower = Field::num_bytes *
                (12 * candidate + samples * (rows * count + 3));
            if (upper >= lower)
                throw std::runtime_error("Packing is not a clear minimum");
        }
    }
    const Batch multi(program, "abcdef", 8192, 2, 2);
    auto wide = multi.prove({"abcdef", "xxxxef"}, times);
    check_linear_column(multi.statement(), program, wide);
    write_proof(argv[2], multi.statement(), wide);
    multi.verify(read_proof(argv[2], multi.statement()));
    wide.samples[(2 * multi.statement().witness_rows - 1) * samples * limbs] ^= 1;
    reject([&] { multi.verify(wide); }, "commitment");

    // Single-instance base case, then a bad last witness at distance five.
    const Batch one(EditProgram{argv[1]}, "a", 1024, 1, 8);
    one.verify(one.prove({"b"}, times));
    const Batch bad(program, "abcdef", 32768, 3, 3);
    const auto invalid = bad.prove({"abcdef", "xxxxef", "xxxxxf"}, times);
    reject([&] { bad.verify(invalid); }, "Linear test failed");
}
