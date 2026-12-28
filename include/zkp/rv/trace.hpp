// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <zkp/rv/isa.hpp>
#include <zkp/rv/job.hpp>

namespace ligero::vm::zkp::rv {

struct Run {
    uint32_t input, output;
};

// A verifier builds just the public statement, tables and constraint shapes.
// prepare() installs private checkpoints for the prover. Family callbacks
// refer to this instance, which must remain live while the job is in use.
class Trace {
public:
    Job job;
    uint64_t retired{};

    Trace(const Program&, std::span<const Run>, uint32_t steps, uint32_t block,
          unsigned limb = 8, unsigned range_limb = 8);
    Trace(const Trace&) = delete;
    Trace& operator=(const Trace&) = delete;

    void prepare(unsigned workers);
    size_t blocks_per_run() const { return blocks_; }
    size_t checkpoint_bytes() const {
        return runs_.size() * (blocks_ / stride_) * sizeof(Checkpoint);
    }

private:
    static constexpr size_t locations = 32 + ram_words;
    struct Checkpoint {
        State state;
        std::array<uint32_t, locations> last{};
    };

    const Program& program_;
    std::vector<Run> runs_;
    uint32_t steps_, block_;
    unsigned limb_, range_limb_;
    size_t blocks_, stride_;
    Ops ops_{};
    uint32_t rom_{};
    std::vector<Checkpoint> checkpoints_;
    bool ready_{};

    void advance(Checkpoint&, size_t to_block) const;
    Checkpoint restore(size_t run, size_t at_block) const;
    Frame capture_block(size_t index, bool hits, Shape* shape = nullptr);
    Frame capture_state(size_t run, bool hits, Shape* shape = nullptr);
};

} // namespace ligero::vm::zkp::rv
