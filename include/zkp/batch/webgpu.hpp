// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <memory>
#include <zkp/batch/batch.hpp>

namespace ligero::vm::zkp::batch {

// Native Dawn device. The same object can serve successive batches of the
// same packing size. Each stage waits for its own output before returning.
class WebGPUBatch final : public Accelerator {
public:
    WebGPUBatch(const Encoding& plan, Cache mode, size_t rows = 4);
    ~WebGPUBatch() override;
    const std::string& adapter() const;

    Tree commit(std::vector<Words>& witnesses, Words& masks,
                WitnessStream* stream = nullptr) override;
    std::array<Words, 3> evaluate(std::span<const Row> coefficients,
                                  const std::vector<Weights>& weights,
                                  WitnessStream* stream = nullptr) override;
    Words gather(std::span<const size_t> indices, WitnessStream* stream = nullptr) override;
    void release() noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ligero::vm::zkp::batch
