// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <zkp/rv/job.hpp>
#include <zkp/rv/ntt.hpp>
#include <array>
#include <filesystem>
#include <iosfwd>

namespace ligero::vm::zkp::rv {

// Non-overlapping elapsed time on the submitting thread, in seconds.
// Background replay and device work can overlap any of these operations.
struct ControllerTimes {
    double wait{}, base{}, auxiliary{}, backend{}, histogram{}, masks{}, coefficients{}, output{};
};
struct Metrics {
    std::array<ControllerTimes,4> controller{};
    std::string controller_json() const;
    uint64_t base_rows{}, aux_rows{}, fields{}, triples{}, queries{}, equations{}, bytes{};
    uint64_t template_bytes{}, window{};
    double commit{}, reciprocal{}, tests{}, open{};
    std::string adapter;
    size_t ntt_dispatches{}, opening_prefix{};
};
struct Options {
    size_t k=1024, workers=8;
    bool gpu=false;
    NttVariant ntt=parse_ntt(default_ntt_name(k));
};
Metrics describe(const Job&,size_t k);
Metrics prove(const Job&,Options,const std::filesystem::path&);
Metrics prove_to_stream(const Job&,Options,std::ostream&);
void verify(const Job&,Options,const std::filesystem::path&);

namespace testing {
// Only used by the conformance tests. The CLI never supplies a padding seed.
struct Hooks {
    uint64_t seed{};
    std::function<void(size_t,size_t,std::span<F>)> change_aux;
};
Metrics prove(const Job&,Options,const std::filesystem::path&,const Hooks&);
}
} // namespace ligero::vm::zkp::rv
