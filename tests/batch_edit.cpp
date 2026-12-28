// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <future>
#include <iostream>
#include <stdexcept>

#include <params.hpp>
#include <zkp/batch/edit.hpp>
#include <zkp/finite_field_gmp.hpp>

using namespace ligero::vm::zkp::batch;
using Field = ligero::vm::zkp::bn254_gmp;
using ligero::vm::params::sample_size;

static void check(bool ok, const char* why) {
    if (!ok)
        throw std::runtime_error(why);
}

static bool satisfies(const EditRows& w, const EditRows& coefficients, size_t k) {
    const size_t capacity = k - sample_size;
    const size_t linear = (w.linear_count + capacity - 1) / capacity;
    const size_t triples = (w.quadratic_count + capacity - 1) / capacity;
    check(w.rows.size() == linear + 3 * triples && w.rows.size() == coefficients.rows.size(),
          "Inconsistent number of rows");
    check(w.linear_count == coefficients.linear_count &&
          w.quadratic_count == coefficients.quadratic_count, "Inconsistent row shapes");
    mpz_class sum = coefficients.constant;
    for (size_t i = 0; i < w.rows.size(); ++i) {
        const auto& row = w.rows[i];
        const auto& r = coefficients.rows[i];
        check(row.size() == k && r.size() == k, "Invalid row length");
        const size_t remaining = i < linear ? w.linear_count - i * capacity
                                            : w.quadratic_count - (i - linear) / 3 * capacity;
        const size_t used = std::min(capacity, remaining);
        check(used && used <= capacity, "Invalid slot count");
        for (size_t j = 0; j < k; ++j) {
            if (j >= used) {
                check(r[j] == 0, "Nonzero padding coefficient");
                if (j < capacity)
                    check(row[j] == 0, "Nonzero unused slot");
            }
            sum += row[j] * r[j];
        }
    }
    for (size_t i = linear; i < w.rows.size(); i += 3)
        for (size_t j = 0; j < capacity; ++j)
            check((w.rows[i][j] * w.rows[i + 1][j] - w.rows[i + 2][j]) % Field::modulus == 0,
                  "Invalid quadratic slot");
    return sum % Field::modulus == 0;
}

int main(int argc, char** argv) {
    check(argc == 2, "Expected the SDK edit_distance.wasm path");
    constexpr size_t k = 32768;
    constexpr size_t capacity = k - sample_size;
    const EditProgram program(argv[1]);
    const std::string reference = "abcdef";
    const unsigned char challenge[32] = {1}, pad_a[32] = {2}, pad_b[32] = {3};
    const auto coefficients = program.coefficients(reference, k, challenge);

    // Use one coefficient matrix for two private strings straddling the
    // SDK's strict distance < 5 assertion, and for a repeat with fresh padding.
    auto near = std::async(std::launch::async, [&] {
        return program.witness("xxxxef", reference, k, pad_a);
    });
    auto far = std::async(std::launch::async, [&] {
        return program.witness("xxxxxf", reference, k, pad_b);
    });
    auto repeat = program.witness("xxxxef", reference, k, pad_b);
    auto first = near.get();
    check(first.rows.size() == 4, "Expected a four-row reference witness at K=32768");
    std::cout << first.linear_count << " linear and " << first.quadratic_count
              << " quadratic slots\n";
    check(satisfies(first, coefficients, k), "Rejected distance 4");
    check(!satisfies(far.get(), coefficients, k), "Accepted distance 5");
    check(satisfies(repeat, coefficients, k), "Different padding changed the result");
    for (size_t i = 0; i < first.rows.size(); ++i) {
        const auto& a = first.rows[i];
        const auto& b = repeat.rows[i];
        check(std::equal(a.begin(), a.begin() + capacity, b.begin()), "Witness data changed");
        check(!std::equal(a.begin() + capacity, a.end(), b.begin() + capacity),
              "Witness padding reused");
    }

    const unsigned char mask_seed[32] = {4};
    auto [code, linear, quad] = make_masks(k, mask_seed);
    check(code.size() == k && linear.size() == 2 * k && quad.size() == 2 * k,
          "Invalid mask lengths");
    mpz_class odd_sum;
    for (size_t j = 0; j < capacity; ++j) {
        check(linear[2 * j] == 0 && quad[2 * j] == 0, "Mask changed a message slot");
        odd_sum += linear[2 * j + 1];
    }
    check(odd_sum % Field::modulus == 0, "Linear mask sum mismatch");
    for (size_t j = capacity; j < k; ++j)
        check(code[j] == 0, "Invalid code mask padding");

    // Smaller packings force early quadratic flushes. At 2048 the linear
    // stream also spans multiple rows. The same VM slots must survive in order.
    for (size_t packing : {16384, 8192, 4096, 2048}) {
        const size_t width = packing - sample_size;
        const auto w = program.witness("xxxxef", reference, packing, pad_a);
        const auto c = program.coefficients(reference, packing, challenge);
        std::cout << "K=" << packing << " uses " << w.rows.size() << " rows\n";
        check(satisfies(w, c, packing), "Multi-row witness failed verification");
        check(!satisfies(program.witness("xxxxxf", reference, packing, pad_b), c, packing),
              "Multi-row witness accepted distance 5");
        check(w.linear_count == first.linear_count && w.quadratic_count == first.quadratic_count,
              "Slot counts changed with packing");
        const size_t linear = (w.linear_count + width - 1) / width;
        for (size_t r = 0; r < first.rows.size(); ++r) {
            const size_t count = r == 0 ? w.linear_count : w.quadratic_count;
            for (size_t j = 0; j < count; ++j) {
                const size_t row = r == 0 ? j / width : linear + 3 * (j / width) + r - 1;
                check(first.rows[r][j] == w.rows[row][j % width], "Witness order changed");
                check(coefficients.rows[r][j] == c.rows[row][j % width], "Coefficient order changed");
            }
        }
    }

    const auto longer = program.witness("abcdefg", "abcdefg", k, pad_a);
    check(satisfies(longer, program.coefficients("abcdefg", k, challenge), k),
          "Rejected a longer multi-row instance");
}
