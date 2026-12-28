// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ligero::vm::zkp::rv {

// Protocol constants shared by the field, host and WebGPU test paths.
inline constexpr std::size_t test_repetitions = 2;
inline constexpr std::size_t lookup_repetitions = 2;
inline constexpr std::size_t test_rows = 3 * test_repetitions;

// The radix caps fusion of global stages. The tile controls how many
// elements are transformed locally. Neither changes the public job or proof.
struct NttVariant {
    std::uint32_t radix, tile;
    constexpr bool operator==(const NttVariant&) const = default;
    constexpr bool valid() const {
        return std::has_single_bit(radix) && radix >= 2 && radix <= 16 &&
               std::has_single_bit(tile) && tile >= 256 && tile <= 2048;
    }

    static const NttVariant base, shared512, radix4, radix8;
};

inline constexpr NttVariant NttVariant::base{2, 256};
inline constexpr NttVariant NttVariant::shared512{2, 512};
inline constexpr NttVariant NttVariant::radix4{4, 512};
inline constexpr NttVariant NttVariant::radix8{8, 512};

// Keep the browser default in sync with createGPU in browser/rv-gpu.js.
// Smaller inputs fall back to a tile that fits the message.
constexpr const char* default_ntt_name(std::size_t k) {
#ifndef __EMSCRIPTEN__
    if (k >= 2048) return "r8-t2048";
#endif
    return k == 256 ? "base" : "radix4";
}

constexpr NttVariant parse_ntt(std::string_view mode) {
    if (mode == "base") return NttVariant::base;
    if (mode == "shared512") return NttVariant::shared512;
    if (mode == "radix4") return NttVariant::radix4;
    if (mode == "radix8") return NttVariant::radix8;
    const auto split = mode.find("-t");
    if (split != std::string_view::npos) {
        const auto r = mode.substr(0, split), t = mode.substr(split + 2);
        const NttVariant variant{
            r == "r2" ? 2u : r == "r4" ? 4u : r == "r8" ? 8u : r == "r16" ? 16u : 0u,
            t == "256" ? 256u : t == "512" ? 512u : t == "1024" ? 1024u : t == "2048" ? 2048u : 0u};
        if (variant.valid()) return variant;
    }
    throw std::invalid_argument("Expected NTT mode base, shared512, radix4, radix8 or "
                                "r{2,4,8,16}-t{256,512,1024,2048}");
}

} // namespace ligero::vm::zkp::rv
