// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/team.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <iostream>
#include <random>
#include <string_view>

using namespace ligero::vm::zkp::rv;

namespace {

auto runner(size_t workers) {
    return [workers](std::function<void(size_t)> fn) {
        std::vector<std::future<void>> tasks;
        for (size_t i = 0; i < workers; ++i)
            tasks.push_back(std::async(std::launch::async, fn, i));
        for (auto& task : tasks) task.get();
    };
}

void test(const Codec& codec, size_t rows, size_t workers, bool bench = false) {
    const size_t k = codec.packing(), n = 4 * k;
    auto run = runner(workers);
    std::mt19937_64 rng(817);
    std::vector<F> raw(rows * k), expected(rows * n), actual(rows * n, 1);
    for (auto& x : raw) {
        for (auto& limb : x.limb) limb = rng();
        x.limb[3] >>= 3;
    }
    if (!raw.empty()) {
        raw.front() = 0;
        raw.back() = -F(1);
    }
    auto timed = [&](bool team) {
        const auto start = std::chrono::steady_clock::now();
        if (team) {
            team_encode(codec, raw, actual, run, workers);
        } else if (rows) {
            const size_t active = std::min(rows, workers);
            runner(active)([&](size_t worker) {
                for (size_t i = worker * rows / active; i < (worker + 1) * rows / active; ++i)
                    codec.encode(std::span(raw).subspan(i * k, k),
                                 std::span(expected).subspan(i * n, n));
            });
        }
        return std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
    };
    timed(false);
    timed(true);
    if (actual != expected) throw std::runtime_error("Team codewords differ from Codec");
    if (!bench) return;

    constexpr size_t repeats = 5;
    std::array<double, repeats> row_ms{}, team_ms{};
    for (size_t i = 0; i < repeats; ++i) {
        for (bool team : {i % 2 == 0, i % 2 != 0})
            (team ? team_ms : row_ms)[i] = timed(team);
        if (actual != expected) throw std::runtime_error("Nondeterministic encoding");
    }
    std::sort(row_ms.begin(), row_ms.end());
    std::sort(team_ms.begin(), team_ms.end());
    const auto whole = row_ms[repeats / 2], split = team_ms[repeats / 2];
    std::cout << "K=" << k << " workers=" << workers << " rows=" << rows
              << " repetitions=" << repeats << " row_median_ms=" << whole
              << " team_median_ms=" << split << " speedup=" << whole / split << '\n';
}

void reject(auto action) {
    try { action(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("Invalid tile accepted");
}

void malformed() {
    const Codec codec(4096);
    std::vector<F> raw(4096), out(16384);
    auto run = runner(3);
    reject([&] { team_encode(codec, raw, out, run, 0); });
    reject([&] { team_encode(codec, raw, out, {}, 3); });
    reject([&] { team_encode(codec, std::span(raw).first(32), out, run, 3); });
    reject([&] { team_encode(codec, raw, std::span(out).first(512), run, 3); });
    reject([&] { team_encode(codec, std::span(out).last(4096), out, run, 3); });
    raw.back() = -F(1);
    ++raw.back().limb[0];
    reject([&] { team_encode(codec, raw, out, run, 3); });
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
            const Codec large(131072);
            for (size_t count : {2, 3, 5}) test(large, count, 8, true);
            return 0;
        }
        malformed();
        for (size_t k : {1, 2048, 4096, 8192}) {
            const Codec codec(k);
            for (size_t workers : {1, 3, 8})
                for (size_t rows : {0, 1, 2, 5, 8}) test(codec, rows, workers);
        }
        test(Codec(65536), 3, 8);
        test(Codec(131072), 2, 8);
        std::cout << "Team NTT parity passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "rv_team: " << e.what() << '\n';
        return 1;
    }
}
