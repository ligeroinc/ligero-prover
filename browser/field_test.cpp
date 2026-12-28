// SPDX-License-Identifier: Apache-2.0
// Compile once natively and once with em++ to compare canonical field data.
// With --dump the two executables emit identical, complete vectors to stdout.
#include <zkp/rv/field.hpp>

#include <array>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string_view>

using namespace ligero::vm::zkp::rv;

int main(int argc, char** argv) {
    const bool dump = argc == 2 && std::string_view(argv[1]) == "--dump";
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("Field mismatch");
    };
    auto emit = [dump](const F& x) {
        if (!dump) return;
        for (auto word : x.limb) std::printf("%016llx", static_cast<unsigned long long>(word));
        std::puts("");
    };
    std::mt19937_64 rng(20261228);
    auto next = [&] {
        F v;
        do {
            for (auto& word : v.limb) word = rng();
        } while (!v.valid());
        return v;
    };
    auto pair = [&](const F& x, const F& y) {
        check((x+y)-y == x && (x*y).valid());
        if (!x.zero()) {
            auto inv = x.inv();
            check(inv*x == 1);
            emit(inv);
        }
        for (auto v : {x+y, x-y, x*y}) emit(v);
    };
    const std::array edge{F(0), F(1), -F(1), F(2), -F(2), F(UINT64_MAX), -F(UINT64_MAX), F(1ULL << 32), -F(1ULL << 32)};
    for (auto x : edge)
        for (auto y : edge) pair(x, y);
    for (size_t i = 0; i < 1000; ++i) {
        const F x = next(), y = next();
        pair(x, y);
        pair(x, edge[i % edge.size()]);
    }
    bool rejected = false;
    try { F{}.inv(); } catch (const std::domain_error&) { rejected = true; }
    check(rejected);

    for (size_t k : {1, 4, 256, 1024}) {
        const Codec codec(k);
        for (auto x : codec.gpu_factors()) emit(x);
        for (size_t m : {k, 2*k}) {
            std::vector<F> raw(m), code(4*k), decoded(k);
            for (auto& x : raw) x = next();
            codec.encode(raw, code);
            for (auto x : code) emit(x);
            codec.decode(code, decoded, m);
            for (size_t j = 0; j < k; ++j) check(decoded[j] == raw[j*(m/k)]);
            if (m == k) {
                const size_t cols[]{0, k, 2*k + 1, 4*k - 1};
                F result[4];
                codec.gather(raw, cols, result);
                for (size_t j = 0; j < 4; ++j) check(result[j] == code[cols[j]]);
            }
        }
    }
}
