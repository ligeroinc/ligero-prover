// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <zkp/rv/field.hpp>

namespace ligero::vm::zkp::rv {

// Encode a row-major tile of K-element messages as 4K-element codewords.
// The two buffers must be disjoint. 'run' invokes the supplied body once per
// worker with distinct IDs [0, workers), concurrently, and joins before return.
void team_encode(const Codec& codec, std::span<const F> raw, std::span<F> encoded,
                 const std::function<void(std::function<void(size_t)>)>& run,
                 size_t workers);

} // namespace ligero::vm::zkp::rv
