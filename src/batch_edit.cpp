// SPDX-License-Identifier: Apache-2.0
#include <zkp/batch/edit.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <unordered_set>

// The edit program uses the scalar VM and needs no WebGPU host modules.
#define LIGETRON_CPU_WITNESS
#include <interpreter.hpp>
#include <invoke.hpp>
#include <params.hpp>
#include <zkp/finite_field_gmp.hpp>
#include <zkp/nonbatch_context.hpp>
#undef LIGETRON_CPU_WITNESS
#include <wabt/error-formatter.h>

namespace ligero::vm::zkp::batch {
namespace {

struct Layout {
    size_t k;
    size_t message_size() const {
        if (k <= params::sample_size)
            throw std::invalid_argument("Packing must exceed the padding size");
        return k - params::sample_size;
    }
    size_t padding_size() const { return k; }
};

template <typename Policy>
struct InstancePolicy : Policy {
    static constexpr bool batch_instance = true;
};

std::vector<mpz_class> take_row(mpz_vector& source) {
    return {std::make_move_iterator(source.begin()), std::make_move_iterator(source.end())};
}

template <typename Policy>
struct Capture : nonbatch_context_base<bn254_gmp, Layout, InstancePolicy<Policy>> {
    using Base = nonbatch_context_base<bn254_gmp, Layout, InstancePolicy<Policy>>;
    using Base::Base;
    using typename Base::witness_row_type;

    EditRows output;
    std::vector<std::vector<mpz_class>> quadratic;
    size_t assertions = 0;

    void on_exit(int code) {
        if (code != 0)
            throw std::runtime_error(std::format("Edit program exited with code {}", code));
    }

    exec_result call_host(address_t addr, std::string module, std::string name) {
        if (module == "env" && name == "assert_one" && this->stack_peek().is_witness())
            ++assertions;
        return Base::call_host(addr, std::move(module), std::move(name));
    }

    // The VM flushes linear rows and quadratic triples independently, so a
    // full triple can arrive before the first linear row. Preserve each
    // stream's order and concatenate them only after the final flush.
    static std::vector<mpz_class> capture(witness_row_type row) {
        return take_row(Policy::enable_linear_check ? row.second : row.first);
    }

    void linear_callback(witness_row_type row) override {
        output.rows.push_back(capture(row));
    }

    void quadratic_callback(witness_row_type x, witness_row_type y, witness_row_type z) override {
        quadratic.push_back(capture(x));
        quadratic.push_back(capture(y));
        quadratic.push_back(capture(z));
    }

    void mask_callback(mpz_vector&, mpz_vector&, mpz_vector&) override {
        throw std::logic_error("Mask generation must be shared by the batch");
    }

    EditRows finish() {
        auto& manager = this->backend().manager();
        output.linear_count = manager.linear_count();
        output.quadratic_count = manager.quadratic_count();
        output.constant = this->linear_sums();
        if (assertions != 1)
            throw std::runtime_error("Expected one edit-distance assertion on a witness");
        const size_t limit = this->executor().message_size();
        auto rows = [limit](size_t slots) { return (slots + limit - 1) / limit; };
        if (!output.linear_count || !output.quadratic_count ||
            output.rows.size() != rows(output.linear_count) ||
            quadratic.size() != 3 * rows(output.quadratic_count))
            throw std::runtime_error("Edit-distance row count differs from the VM slot counts");
        output.rows.insert(output.rows.end(), std::make_move_iterator(quadratic.begin()),
                           std::make_move_iterator(quadratic.end()));
        for (const auto& row : output.rows)
            if (row.size() != this->executor().padding_size())
                throw std::runtime_error("Unexpected edit-distance row length");
        return std::move(output);
    }
};

std::vector<uint8_t> c_string(const std::string& s) {
    return {s.c_str(), s.c_str() + s.size() + 1};
}

template <typename Policy>
EditRows execute(const wabt::Module& module, const std::string& secret,
                 const std::string& reference, size_t k, const unsigned char (&seed)[32]) {
    if (secret.size() != reference.size() || reference.empty() || reference.size() > INT32_MAX)
        throw std::invalid_argument("Expected nonempty, equal-length edit-distance inputs");
    Layout layout{k};
    Capture<Policy> ctx(layout);
    if constexpr (Policy::enable_linear_check)
        ctx.backend().manager().linear_random_engine().init(seed, params::ivl);
    else
        ctx.init_encoding_random(seed, params::iv);

    // Match the SDK ABI: argv[1] is private and the two lengths are public i64.
    std::vector<uint8_t> length(8);
    for (size_t i = 0; i < length.size(); ++i)
        length[i] = static_cast<uint8_t>(uint64_t(reference.size()) >> (8 * i));
    run_program(module, ctx, {c_string("Ligero"), c_string(secret), c_string(reference),
                              length, length}, {1});
    return ctx.finish();
}

}  // namespace

struct EditProgram::Program {
    std::vector<uint8_t> bytes;
    wabt::Module module;

    explicit Program(const std::string& path) {
        if (wabt::Failed(wabt::ReadFile(path.c_str(), &bytes)))
            throw std::runtime_error("Could not read " + path);
        wabt::Errors errors;
        if (wabt::Failed(wabt::ReadBinaryIr(path.c_str(), bytes.data(), bytes.size(),
                                             wabt::ReadBinaryOptions{}, &errors, &module)))
            throw std::runtime_error(wabt::FormatErrorsToString(errors, wabt::Location::Type::Binary));
        const auto* start = module.GetExport("_start");
        if (!start || start->kind != wabt::ExternalKind::Func)
            throw std::runtime_error("The edit program must export _start");
    }
};

EditProgram::EditProgram(const std::string& wasm_path)
    : program_(std::make_shared<Program>(wasm_path)) {}

const std::vector<uint8_t>& EditProgram::bytes() const { return program_->bytes; }

EditRows EditProgram::witness(const std::string& secret, const std::string& reference,
                              size_t k, const unsigned char (&seed)[32]) const {
    return execute<stage1_random_policy>(program_->module, secret, reference, k, seed);
}

EditRows EditProgram::coefficients(const std::string& reference, size_t k,
                                   const unsigned char (&seed)[32]) const {
    // Fixed public lengths and oblivious selection give the same trace for
    // every private input. The verifier only needs the public reference.
    return execute<verifier_random_policy>(program_->module, reference, reference, k, seed);
}

std::array<std::vector<mpz_class>, 3> make_masks(size_t k, const unsigned char (&seed)[32]) {
    witness_manager<bn254_gmp, stage1_random_policy> manager(Layout{k}.message_size(), k);
    manager.encoding_random_engine().init(seed, params::iv);
    std::array<std::vector<mpz_class>, 3> result;
    manager.register_mask_callback([&](mpz_vector& code, mpz_vector& linear, mpz_vector& quad) {
        result = {take_row(code), take_row(linear), take_row(quad)};
    });
    manager.process_masks();
    return result;
}

}  // namespace ligero::vm::zkp::batch
