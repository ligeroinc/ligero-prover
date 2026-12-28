// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <zkp/rv/circuit.hpp>

namespace ligero::vm::zkp::rv {
struct Family {
    Shape shape;
    size_t count{};
    std::function<std::vector<uint64_t>(size_t)> bindings;
    std::function<Frame(size_t,bool)> capture; // block index, collect histogram hits
};
struct Job {
    Tables tables;
    std::vector<Family> families;
    std::vector<uint8_t> statement; // canonical public parameters including program bytes
};
} // namespace ligero::vm::zkp::rv
