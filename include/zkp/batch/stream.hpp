// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <zkp/batch/protocol.hpp>

namespace ligero::vm::zkp::batch {

// One pass over the instances. Each worker owns one slot and produces indices
// lane, lane + width, ... in order. Taking a slot lets its producer overlap
// the next VM execution with the consumer's GPU work.
class WitnessStream {
public:
    WitnessStream(size_t count, size_t workers, std::function<Words(size_t)> generate)
        : count_(count), width_(std::min({count, workers, max_workers})),
          generate_(std::move(generate)) {
        if (!width_ || !generate_)
            throw std::invalid_argument("Invalid witness stream configuration");
        try {
            for (size_t lane = 0; lane < width_; ++lane)
                threads_[lane] = std::thread([this, lane] { produce(lane); });
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~WitnessStream() { shutdown(); }

    size_t count() const { return count_; }

    // The single consumer follows the same order as the commitment tree.
    Words take(size_t index) {
        if (index != next_ || index >= count_)
            throw std::invalid_argument("Expected the next witness index");
        auto& slot = slots_[index % width_];
        std::unique_lock lock(mutex_);
        slot.changed.wait(lock, [&] { return slot.ready || slot.error; });
        if (slot.error) std::rethrow_exception(slot.error);
        auto words = std::move(slot.words);
        slot.ready = false;
        ++next_;
        lock.unlock();
        slot.changed.notify_one();
        return words;
    }

private:
    static constexpr size_t max_workers = 8;
    struct Slot {
        std::condition_variable changed;
        Words words;
        std::exception_ptr error;
        bool ready = false;
    };

    void produce(size_t lane) {
        auto& slot = slots_[lane];
        std::unique_lock lock(mutex_);
        for (size_t i = lane; i < count_; i += width_) {
            slot.changed.wait(lock, [&] { return stopping_ || !slot.ready; });
            if (stopping_) return;
            lock.unlock();
            Words words;
            try {
                words = generate_(i);
            } catch (...) {
                // Deliver a failed VM execution at its position in the stream.
                lock.lock();
                slot.error = std::current_exception();
                slot.changed.notify_one();
                return;
            }
            lock.lock();
            slot.words = std::move(words);
            slot.ready = true;
            slot.changed.notify_one();
        }
    }

    void shutdown() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        for (auto& slot : slots_) slot.changed.notify_one();
        for (auto& thread : threads_)
            if (thread.joinable()) thread.join();
    }

    const size_t count_, width_;
    const std::function<Words(size_t)> generate_;
    std::array<Slot, max_workers> slots_;
    std::array<std::thread, max_workers> threads_;
    std::mutex mutex_;
    bool stopping_ = false;
    size_t next_ = 0;
};

} // namespace ligero::vm::zkp::batch
