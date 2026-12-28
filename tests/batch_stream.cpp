// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <zkp/batch/stream.hpp>

using namespace ligero::vm::zkp::batch;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("Witness stream test failed");
}

static void reject(auto fn) {
    try {
        fn();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("Expected invalid witness stream argument");
}

static void ordered(size_t count, size_t workers) {
    const size_t width = std::min({count, workers, size_t{8}});
    std::atomic<size_t> limit{width}, calls{0};
    WitnessStream stream(count, workers, [&](size_t i) {
        check(i < limit.load());
        ++calls;
        return Words{static_cast<uint32_t>(i)};
    });
    check(stream.count() == count);
    reject([&] { stream.take(1); });
    for (size_t i = 0; i < count; ++i) {
        // Taking i can release only the producer of i + width.
        limit = i + width + 1;
        check(stream.take(i) == Words{static_cast<uint32_t>(i)});
        reject([&] { stream.take(i); });
    }
    reject([&] { stream.take(count); });
    check(calls == count);
}

int main() {
    reject([] { WitnessStream stream(0, 1, [](size_t) { return Words{}; }); });
    reject([] { WitnessStream stream(1, 0, [](size_t) { return Words{}; }); });
    reject([] { WitnessStream stream(1, 1, {}); });
    ordered(1, 8);
    ordered(15, 1);
    ordered(101, 3);
    ordered(500, 16);

    // Every slot fills, then the consumer exits without taking a single row.
    std::promise<void> filled;
    auto started = filled.get_future();
    std::atomic<size_t> calls{0};
    {
        WitnessStream stream(1000000, 16, [&](size_t) {
            if (++calls == 8) filled.set_value();
            return Words{};
        });
        check(started.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    }
    check(calls == 8);

    // A failed worker must deliver its exception at the right index even
    // if later lanes are already waiting for the consumer.
    struct FailedWitness {};
    WitnessStream stream(100, 3, [](size_t i) {
        if (i == 10) throw FailedWitness{};
        return Words{};
    });
    for (size_t i = 0; i < 10; ++i) check(stream.take(i).empty());
    try {
        stream.take(10);
    } catch (const FailedWitness&) {
        return 0;
    }
    throw std::runtime_error("Worker exception was lost");
}
