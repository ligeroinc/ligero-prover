// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <zkp/rv/circuit.hpp>
#include <zkp/rv/machine.hpp>

#include <array>
#include <cstddef>

namespace ligero::vm::zkp::rv {

using Ops = std::array<bool, size_t(Op::Count)>;

struct Ports {
    std::array<V, size_t(Op::Count)> sel{};
    V a, b, imm, result, pc, next_pc, addr, before, after, active;
};

// Public ROM determines the mask. The caller binds selectors, instruction
// fields and input words to ROM, register history and RAM history.
// Returns the constrained word index for RAM history, zero on non-memory slots.
V constrain_isa(Circuit&, const Ops&, const Ports&, const Step&);

} // namespace ligero::vm::zkp::rv
