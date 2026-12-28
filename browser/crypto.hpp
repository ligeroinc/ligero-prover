// SPDX-License-Identifier: Apache-2.0
#pragma once

// A small WebAssembly adapter for the same SHA-256 and AES-256-CTR
// transcript used by the native RV protocol. The build links four upstream
// OpenSSL objects directly, without the filesystem-backed provider loader.
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <future>
#include <limits>
#include <numeric>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unistd.h>
#include <vector>

#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/aes.h>
#include <openssl/modes.h>
#include <zkp/merkle_tree.hpp>
#include <util/portable_sample.hpp>

namespace ligero::vm::zkp {

struct BrowserSHA256 : overload_hash<BrowserSHA256> {
    using overload_hash<BrowserSHA256>::operator<<;
    using digest = sha256::digest;
    static constexpr size_t digest_size = SHA256_DIGEST_LENGTH;

    BrowserSHA256() { init(); }
    BrowserSHA256(const BrowserSHA256&) = delete;
    BrowserSHA256& operator=(const BrowserSHA256&) = delete;

    BrowserSHA256& operator<<(byte_view in) {
        if (SHA256_Update(&ctx_, in.data(), in.size()) != 1)
            throw hash_error("Could not update browser SHA-256");
        return *this;
    }
    BrowserSHA256& operator<<(const digest& in) { return *this << byte_view(in.data); }
    digest flush_digest() {
        digest out;
        if (SHA256_Final(out.data, &ctx_) != 1)
            throw hash_error("Could not finalize browser SHA-256");
        init();
        return out;
    }
private:
    SHA256_CTX ctx_;
    void init() {
        if (SHA256_Init(&ctx_) != 1)
            throw hash_error("Could not initialize browser SHA-256");
    }
};

template<class T>
class aes256ctr_engine {
    static_assert(std::endian::native == std::endian::little);
    static_assert(std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>);
    AES_KEY key_;
    unsigned char iv_[AES_BLOCK_SIZE], block_[AES_BLOCK_SIZE]{};
    unsigned int used_{};
    std::array<T, 4096 / sizeof(T)> words_{};
    size_t position_ = words_.size();

    static void encrypt(const unsigned char* in, unsigned char* out, const void* key) {
        AES_encrypt(in, out, static_cast<const AES_KEY*>(key));
    }
public:
    using result_type = T;
    static constexpr T min() { return 0; }
    static constexpr T max() { return std::numeric_limits<T>::max(); }
    aes256ctr_engine(const unsigned char (&key)[32], const unsigned char (&iv)[16]) {
        if (AES_set_encrypt_key(key, 256, &key_) != 0)
            throw std::runtime_error("Could not initialize browser AES-CTR");
        std::memcpy(iv_, iv, sizeof(iv_));
    }
    T operator()() {
        if (position_ == words_.size()) {
            static constexpr unsigned char zeros[sizeof(words_)]{};
            CRYPTO_ctr128_encrypt(zeros, reinterpret_cast<unsigned char*>(words_.data()),
                                  sizeof(words_), &key_, iv_, block_, &used_, encrypt);
            position_ = 0;
        }
        return words_[position_++];
    }
};

// Same bottom-up sibling order as proof_serializer.hpp, without Protobuf.
// The transcript yields sorted, distinct indices. Coalesce siblings while
// stepping to their parents so only O(samples) scratch is needed.
inline std::vector<size_t> compute_sibling_positions(std::vector<size_t> level,
                                                     size_t total_count) {
    std::vector<size_t> result;
    for (size_t start = total_count/2; start; start = (start-1)/2) {
        size_t out = 0;
        for (size_t i = 0; i < level.size(); ++i) {
            const size_t at = level[i];
            if ((at & 1) == 0 && i+1 < level.size() && level[i+1] == at+1)
                ++i;
            else
                result.push_back(start + (at^1));
            level[out++] = at/2;
        }
        level.resize(out);
    }
    return result;
}

} // namespace ligero::vm::zkp

namespace ligero::vm::params {
using hasher = zkp::BrowserSHA256;
inline constexpr unsigned char iv[16]{};
}

namespace ligero::vm::zkp::batch {
using Digest = params::hasher::digest;
using Tree = merkle_tree<params::hasher>;
using Digests = std::vector<Digest>;
using View = std::span<const uint32_t>;
inline constexpr size_t samples = 192;
inline constexpr size_t limbs = 8;

inline Digest fresh_seed() {
    Digest seed;
    // Emscripten calls the browser's crypto.getRandomValues via WASI.
    if (getentropy(seed.data, sizeof(seed.data)) != 0)
        throw std::runtime_error("Browser system entropy unavailable");
    return seed;
}

inline Digests hash_columns(View words, size_t width) {
    params::hasher h;
    Digests result(width);
    for (size_t i = 0; i < width; ++i) {
        for (size_t j = i; j < words.size()/limbs; j += width)
            h << byte_view(reinterpret_cast<const uint8_t*>(words.data()+j*limbs),
                           sizeof(uint32_t)*limbs);
        result[i] = h.flush_digest();
    }
    return result;
}

inline Digests hash_pair(Digests left, const Digests& right) {
    params::hasher h;
    for (size_t i = 0; i < left.size(); ++i) {
        h << "Ligero/EditBatch/v1/pair";
        h << left[i] << right[i];
        left[i] = h.flush_digest();
    }
    return left;
}
} // namespace ligero::vm::zkp::batch
