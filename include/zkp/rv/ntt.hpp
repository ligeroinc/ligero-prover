// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <stdexcept>
#include <string_view>

namespace ligero::vm::zkp::rv {

// Protocol constants shared by the field, host and WebGPU test paths.
inline constexpr std::size_t test_repetitions = 2;
inline constexpr std::size_t lookup_repetitions = 2;
inline constexpr std::size_t test_rows = 3 * test_repetitions;

// An execution choice only. This does not change the public job or proof.
enum class NttVariant { base, shared512, radix4, radix8 };

// A 256-point input is smaller than the 512-element workgroup tile.
constexpr const char* default_ntt_name(std::size_t k) {
    return k == 256 ? "base" : "radix4";
}

constexpr NttVariant parse_ntt(std::string_view mode) {
    if (mode == "base") return NttVariant::base;
    if (mode == "shared512") return NttVariant::shared512;
    if (mode == "radix4") return NttVariant::radix4;
    if (mode == "radix8") return NttVariant::radix8;
    throw std::invalid_argument("Expected NTT mode base, shared512, radix4 or radix8");
}

} // namespace ligero::vm::zkp::rv
