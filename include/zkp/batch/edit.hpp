// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gmpxx.h>

namespace ligero::vm::zkp::batch {

struct EditRows {
    // All linear rows, then one X, Y, Z triple per group of quadratic slots.
    std::vector<std::vector<mpz_class>> rows;
    size_t linear_count = 0;
    size_t quadratic_count = 0;
    mpz_class constant;
};

class EditProgram {
public:
    explicit EditProgram(const std::string& wasm_path);
    const std::vector<uint8_t>& bytes() const;
    EditRows witness(const std::string& secret, const std::string& reference,
                     size_t k, const unsigned char (&seed)[32]) const;
    EditRows coefficients(const std::string& reference, size_t k,
                          const unsigned char (&seed)[32]) const;

private:
    struct Program;
    std::shared_ptr<const Program> program_;
};

std::array<std::vector<mpz_class>, 3>
make_masks(size_t k, const unsigned char (&seed)[32]);

}  // namespace ligero::vm::zkp::batch
