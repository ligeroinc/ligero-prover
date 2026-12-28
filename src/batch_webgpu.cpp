// SPDX-License-Identifier: Apache-2.0
#include <zkp/batch/webgpu.hpp>

#include <webgpu/webgpu_cpp.h>

#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>

namespace ligero::vm::zkp::batch {
namespace {
using namespace wgpu;
constexpr size_t cell = Field::num_bytes;
static_assert(cell == sizeof(Digest) && cell == 32);
constexpr auto storage = BufferUsage::Storage | BufferUsage::CopySrc | BufferUsage::CopyDst;
constexpr auto staging = BufferUsage::CopyDst | BufferUsage::MapRead;
constexpr auto wait_only = CallbackMode::WaitAnyOnly;

struct Dispatch {
    ComputePipeline kernel;
    BindGroup group;
    uint32_t x, y;

    void run(const ComputePassEncoder& pass) const {
        pass.SetPipeline(kernel);
        pass.SetBindGroup(0, group);
        pass.DispatchWorkgroups(x, y);
    }
};
} // namespace

struct WebGPUBatch::Impl {
    std::mutex error_lock;
    std::string error, name;
    Instance instance;
    Device device;
    Queue queue;
    const Cache mode;
    const uint32_t k, n, witness_rows;
    const size_t row_bytes;
    Buffer input, encoded, pair_scratch;
    std::vector<Dispatch> witness_plan, mask_plan;
    ComputePipeline hash_witness, hash_masks, hash_pair, hash_parent;
    ComputePipeline evaluate_tests, add_rows, gather_columns;
    // Masks survive all three stages. Only device-cache mode retains witnesses.
    std::vector<Buffer> cached;
    Buffer masks_gpu;
    size_t committed = 0;

    void check() {
        std::lock_guard guard(error_lock);
        if (!error.empty()) throw std::runtime_error("WebGPU: " + error);
    }

    void wait(Future task) {
        if (instance.WaitAny(task, UINT64_MAX) != WaitStatus::Success)
            throw std::runtime_error("WebGPU wait failed");
        check();
    }

    void init_device() {
        const auto timed = InstanceFeatureName::TimedWaitAny;
        InstanceDescriptor desc{.requiredFeatureCount = 1, .requiredFeatures = &timed};
        instance = CreateInstance(&desc);
        if (!instance) throw std::runtime_error("Cannot create Dawn instance");
        Adapter adapter;
        RequestAdapterOptions options{.powerPreference = PowerPreference::HighPerformance};
        wait(instance.RequestAdapter(&options, wait_only,
            [&](RequestAdapterStatus status, Adapter value, StringView msg) {
                if (status == RequestAdapterStatus::Success) adapter = std::move(value);
                else error = std::string_view(msg);
            }));
        AdapterInfo info;
        if (!adapter || adapter.GetInfo(&info) != Status::Success ||
            info.backendType == BackendType::Null ||
            (info.adapterType != AdapterType::IntegratedGPU &&
             info.adapterType != AdapterType::DiscreteGPU))
            throw std::runtime_error("WebGPU requires a hardware GPU adapter");
        name = std::string_view(info.device);
        name += " / ";
        name += std::string_view(info.description);
        DeviceDescriptor settings;
        settings.SetUncapturedErrorCallback(
            [](const Device&, ErrorType, StringView msg, Impl* self) {
                std::lock_guard guard(self->error_lock);
                if (self->error.empty()) self->error = std::string_view(msg);
            }, this);
        wait(adapter.RequestDevice(&settings, wait_only,
            [&](RequestDeviceStatus status, Device value, StringView msg) {
                if (status == RequestDeviceStatus::Success) device = std::move(value);
                else error = std::string_view(msg);
            }));
        if (!device) throw std::runtime_error("Cannot create WebGPU device");
        queue = device.GetQueue();
        Limits limits;
        if (device.GetLimits(&limits) != Status::Success ||
            witness_rows > limits.maxComputeWorkgroupsPerDimension ||
            (3 * n + 127) / 128 > limits.maxComputeWorkgroupsPerDimension ||
            (witness_rows * samples + 127) / 128 > limits.maxComputeWorkgroupsPerDimension ||
            witness_rows * row_bytes > limits.maxStorageBufferBindingSize ||
            witness_rows * row_bytes > limits.maxBufferSize)
            throw std::runtime_error("Batch layout exceeds WebGPU device limits");
    }

    Buffer buffer(size_t size, BufferUsage usage = storage) {
        BufferDescriptor desc{.usage = usage, .size = size};
        auto b = device.CreateBuffer(&desc);
        check();
        return b;
    }

    Buffer upload(View data, BufferUsage usage) {
        auto b = buffer(data.size_bytes(), usage | BufferUsage::CopyDst);
        queue.WriteBuffer(b, 0, data.data(), data.size_bytes());
        return b;
    }

    void read(const Buffer& src, void* dest, size_t length) {
        bool ok = false;
        wait(src.MapAsync(MapMode::Read, 0, length, wait_only,
            [&](MapAsyncStatus status, StringView) { ok = status == MapAsyncStatus::Success; }));
        if (!ok) throw std::runtime_error("WebGPU readback failed");
        std::memcpy(dest, src.GetConstMappedRange(0, length), length);
        src.Unmap();
    }

    void submit(const CommandEncoder& command) {
        auto cmd = command.Finish();
        queue.Submit(1, &cmd);
        check();
    }

    ShaderModule shader(const char* file) {
        std::ifstream in(std::string(BATCH_SHADER_DIR) + "/" + file);
        if (!in) throw std::runtime_error(std::string("Cannot open shader ") + file);
        std::string source(std::istreambuf_iterator<char>{in}, {});
        ShaderSourceWGSL wgsl;
        wgsl.code = std::string_view(source);
        ShaderModuleDescriptor desc{.nextInChain = &wgsl, .label = file};
        auto module = device.CreateShaderModule(&desc);
        check();
        return module;
    }

    ComputePipeline pipeline(ShaderModule module, const char* entry, PipelineLayout layout = {}) {
        ComputePipelineDescriptor desc{.label = entry, .layout = layout,
                                       .compute = {.module = module, .entryPoint = entry}};
        auto result = device.CreateComputePipeline(&desc);
        check();
        return result;
    }

    BindGroup bind(BindGroupLayout layout, std::initializer_list<BindGroupEntry> entries) {
        BindGroupDescriptor desc{.layout = layout, .entryCount = entries.size(),
                                 .entries = entries.begin()};
        auto group = device.CreateBindGroup(&desc);
        check();
        return group;
    }

    void init_ntt(const Encoding& enc) {
        const auto module = shader("batch_ntt.wgsl");
        using enum BufferBindingType;
        const BufferBindingType types[] = {Storage, Storage, ReadOnlyStorage, Uniform};
        BindGroupLayoutEntry entries[4];
        for (uint32_t i = 0; i < 4; ++i) {
            entries[i].binding = i;
            entries[i].visibility = ShaderStage::Compute;
            entries[i].buffer.type = types[i];
        }
        BindGroupLayoutDescriptor bg_desc{.entryCount = 4, .entries = entries};
        auto layout = device.CreateBindGroupLayout(&bg_desc);
        PipelineLayoutDescriptor desc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &layout};
        auto pl = device.CreatePipelineLayout(&desc);
        const auto inv = pipeline(module, "inverse_pass", pl);
        const auto inv_local = pipeline(module, "inverse_local", pl);
        const auto fwd_local = pipeline(module, "forward_local", pl);
        const auto fwd = pipeline(module, "forward_pass", pl);

        for (auto m : {k, 2 * k}) {
            Words factors;
            append(factors, enc.montgomery_factors(m));
            auto table = upload(factors, BufferUsage::Storage);
            // One dispatch spans all rows of equal length in this instance.
            // The first mask occupies K elements, followed by two 2K masks.
            auto plan = [&](std::vector<Dispatch>& passes, uint32_t rows) {
                auto pass = [&](ComputePipeline kernel, uint32_t length, uint32_t h) {
                    auto cfg = upload(std::array<uint32_t, 4>{m, n, h, 0}, BufferUsage::Uniform);
                    auto group = bind(layout, {
                        {.binding = 0, .buffer = input, .offset = m == k ? 0 : cell * k,
                         .size = cell * m * rows},
                        {.binding = 1, .buffer = encoded, .offset = m == k ? 0 : row_bytes,
                         .size = row_bytes * rows},
                        {.binding = 2, .buffer = table},
                        {.binding = 3, .buffer = cfg}});
                    passes.push_back({kernel, group, length / 256, rows});
                };
                for (uint32_t h = m / 2; h >= 256; h /= 2) pass(inv, m, h);
                pass(inv_local, m, 0);
                pass(fwd_local, n, 0);
                for (uint32_t h = 256; h < n; h *= 2) pass(fwd, n, h);
            };
            if (m == k) plan(witness_plan, witness_rows);
            plan(mask_plan, m == k ? 1 : 2);
        }
    }

    Impl(const Encoding& enc, Cache cache, size_t rows)
        : mode(cache), k(enc.packing()), n(4 * k), witness_rows(rows), row_bytes(cell * n) {
        if (rows < 4 || rows > UINT32_MAX) throw std::invalid_argument("Invalid WebGPU row count");
        if (k < 256) throw std::invalid_argument("WebGPU requires packing of at least 256");
        init_device();
        input = buffer(std::max(5u, witness_rows) * k * cell);
        encoded = buffer(witness_rows * row_bytes);
        pair_scratch = buffer(2 * row_bytes);
        init_ntt(enc);
        const auto module = shader("batch_sha256.wgsl");
        hash_witness = pipeline(module, "hash_witness");
        hash_masks = pipeline(module, "hash_masks");
        hash_pair = pipeline(module, "hash_pair");
        hash_parent = pipeline(module, "hash_parent");
        if (mode != Cache::Host) {
            const auto tests = shader("batch_tests.wgsl");
            evaluate_tests = pipeline(tests, witness_rows == 4 ? "evaluate" : "evaluate_rows");
            add_rows = pipeline(tests, "add_rows");
            gather_columns = pipeline(tests, "gather");
        }
    }

    void hash(const CommandEncoder& cmd, const ComputePipeline& kernel,
              const Buffer& from, const Buffer& to, uint32_t count) {
        auto group = bind(kernel.GetBindGroupLayout(0), {
            {.binding = 0, .buffer = from},
            {.binding = 1, .buffer = to, .size = cell * count}});
        auto pass = cmd.BeginComputePass();
        Dispatch{kernel, group, (count + 127) / 128, 1}.run(pass);
        pass.End();
    }

    // Fold ordered pairs of instance digests without mapping intermediate
    // results. The left slot becomes the parent and the right can be reused.
    void combine(const Buffer& left, const Buffer& right) {
        auto cmd = device.CreateCommandEncoder();
        cmd.CopyBufferToBuffer(left, 0, pair_scratch, 0, row_bytes);
        cmd.CopyBufferToBuffer(right, 0, pair_scratch, row_bytes, row_bytes);
        hash(cmd, hash_pair, pair_scratch, left, n);
        submit(cmd);
    }

    Tree merkle(Buffer layer, Buffer next) {
        Digests nodes(2 * n - 1);
        const size_t size = nodes.size() * cell;
        auto result = buffer(size, staging);
        auto cmd = device.CreateCommandEncoder();
        // Store each level in the same heap order as merkle_tree::decommit.
        for (uint32_t width = n; width; width /= 2) {
            cmd.CopyBufferToBuffer(layer, 0, result, (width - 1) * cell, width * cell);
            if (width == 1) break;
            hash(cmd, hash_parent, layer, next, width / 2);
            std::swap(layer, next);
        }
        submit(cmd);
        read(result, nodes.data(), size);
        return Tree::from_nodes(std::move(nodes));
    }

    // Match the CPU midpoint splits, including odd sizes. Depth-first scheduling
    // needs one live vector per level. The left child becomes the parent.
    template<class Leaf, class Join>
    std::vector<Buffer> fold(size_t count, size_t bytes, Leaf leaf, Join join) {
        std::vector<Buffer> stack(std::bit_width(count) + 1);
        for (auto& b : stack) b = buffer(bytes);
        auto visit = [&](auto&& self, size_t first, size_t length, size_t depth) -> void {
            if (length == 1) {
                leaf(first, stack[depth]);
                return;
            }
            const size_t left = length / 2;
            self(self, first, left, depth);
            self(self, first + left, length - left, depth + 1);
            join(stack[depth], stack[depth + 1]);
        };
        visit(visit, 0, count, 0);
        return stack;
    }

    // WriteBuffer copies data into driver-managed staging. Limit the number
    // of outstanding uploads as well as the number of CPU producer slots.
    Words next_words(WitnessStream& stream, size_t i) {
        constexpr size_t window = 16;
        if (i && i % window == 0) {
            bool done = false;
            wait(queue.OnSubmittedWorkDone(wait_only, [&](QueueWorkDoneStatus status, StringView) {
                done = status == QueueWorkDoneStatus::Success;
            }));
            if (!done) throw std::runtime_error("WebGPU witness upload failed");
        }
        auto words = stream.take(i);
        if (words.size() != witness_rows * k * limbs)
            throw std::invalid_argument("Wrong streamed witness dimensions");
        return words;
    }

    void release() noexcept {
        committed = 0;
        cached.clear();
        masks_gpu = nullptr;
    }

    void validate_stream(WitnessStream* stream) const {
        if (!committed || !masks_gpu || (mode == Cache::Regenerate) != bool(stream) ||
            (stream && stream->count() != committed))
            throw std::invalid_argument("Missing or mismatched witness source");
    }

    Tree commit(std::vector<Words>& witnesses, Words& masks, WitnessStream* stream) {
        release();
        const size_t count = stream ? stream->count() : witnesses.size();
        if (!count || (mode == Cache::Regenerate) != bool(stream) ||
            (stream && !witnesses.empty()) || masks.size() != 5 * k * limbs ||
            std::any_of(witnesses.begin(), witnesses.end(),
                        [&](const Words& row) { return row.size() != witness_rows * k * limbs; }))
            throw std::invalid_argument("Wrong Stage 1 input dimensions");

        if (mode == Cache::Device) cached.reserve(count);
        // Host mode keeps a small ring of readbacks outstanding. The WebGPU queue orders
        // uploads, dispatches and copies, so all instances can reuse the same
        // device input and output buffers.
        struct Slot {
            Buffer buffer;
            Words* dest = nullptr;
        };
        std::array<Slot, 4> ring;
        size_t cursor = 0;
        auto drain = [&](Slot& slot) {
            if (slot.dest) {
                read(slot.buffer, slot.dest->data(), slot.dest->size() * sizeof(uint32_t));
                slot.dest = nullptr;
            }
        };
        auto leaf = [&](Words& words, const Buffer& digest, bool mask) {
            queue.WriteBuffer(input, 0, words.data(), words.size() * sizeof(uint32_t));
            auto cmd = device.CreateCommandEncoder();
            auto pass = cmd.BeginComputePass();
            for (const auto& d : (mask ? mask_plan : witness_plan)) d.run(pass);
            pass.End();
            hash(cmd, mask ? hash_masks : hash_witness, encoded, digest, n);
            const size_t size = (mask ? 3 : witness_rows) * row_bytes;
            if (mode != Cache::Host) {
                if (mask || mode == Cache::Device) {
                    auto& dest = mask ? masks_gpu : cached.emplace_back();
                    dest = buffer(size, BufferUsage::Storage | BufferUsage::CopyDst);
                    cmd.CopyBufferToBuffer(encoded, 0, dest, 0, size);
                }
                Words{}.swap(words);
            } else {
                Slot& slot = ring[cursor++ % ring.size()];
                drain(slot);
                if (!slot.buffer) slot.buffer = buffer(witness_rows * row_bytes, staging);
                cmd.CopyBufferToBuffer(encoded, 0, slot.buffer, 0, size);
                words = Words(size / sizeof(uint32_t));
                slot.dest = &words;
            }
            submit(cmd);
        };

        auto stack = fold(count, row_bytes,
            [&](size_t i, const Buffer& dest) {
                if (stream) {
                    auto words = next_words(*stream, i);
                    leaf(words, dest, false);
                } else {
                    leaf(witnesses[i], dest, false);
                }
            },
            [&](const Buffer& a, const Buffer& b) { combine(a, b); });
        leaf(masks, stack[1], true);
        combine(stack[0], stack[1]);
        auto tree = merkle(stack[0], stack[1]);
        for (auto& slot : ring) drain(slot);
        committed = count;
        return tree;
    }

    // Every instance has an aligned binding. Only bind the data itself, since
    // evaluate_rows infers the number of triples from the binding length.
    struct Scalars {
        Buffer buffer;
        size_t stride, bytes;
    };

    Scalars upload_weights(const std::vector<Weights>& weights) {
        const size_t triples = weights.front().quadratic.size();
        if (!triples || triples > (witness_rows - 1) / 3)
            throw std::invalid_argument("Invalid quadratic layout");
        const size_t count = witness_rows + 1 + 2 * triples;
        const size_t stride = (count + 7) / 8 * 8; // 256-byte alignment
        const mpz_class radix = (mpz_class(1) << 256) % Field::modulus;
        const mpz_class squared = radix * radix % Field::modulus;
        Row scaled(weights.size() * stride);
        for (size_t i = 0; i < weights.size(); ++i) {
            const auto& w = weights[i];
            if (w.code.size() != witness_rows || w.quadratic.size() != triples)
                throw std::invalid_argument("Invalid WebGPU weight dimensions");
            auto* block = scaled.data() + i * stride;
            for (size_t r = 0; r < witness_rows; ++r)
                Field::mulmod(block[r], w.code[r], radix);
            Field::mulmod(block[witness_rows], w.linear, squared);
            for (size_t t = 0; t < triples; ++t) {
                const auto j = witness_rows + 1 + 2 * t;
                Field::mulmod(block[j], w.quadratic[t], squared);
                Field::mulmod(block[j + 1], w.quadratic[t], radix);
            }
        }
        Words packed;
        append(packed, scaled);
        const auto usage = witness_rows == 4 ? BufferUsage::Uniform : BufferUsage::Storage;
        return {upload(packed, usage), stride * cell, count * cell};
    }

    Words download(const CommandEncoder& cmd, const Buffer& src, size_t size) {
        auto result = buffer(size, staging);
        cmd.CopyBufferToBuffer(src, 0, result, 0, size);
        submit(cmd);
        Words out(size / sizeof(uint32_t));
        read(result, out.data(), size);
        return out;
    }

    // For a replayed witness, submit all uses of the previous encoding
    // before overwriting the input buffer. Queue order also preserves the
    // fold's live partial sums across these command boundaries.
    const Buffer& witness(size_t i, WitnessStream* stream, CommandEncoder& cmd,
                          ComputePassEncoder& pass) {
        if (!stream) return cached[i];
        if (i) {
            pass.End();
            submit(cmd);
            cmd = device.CreateCommandEncoder();
            pass = cmd.BeginComputePass();
        }
        auto words = next_words(*stream, i);
        queue.WriteBuffer(input, 0, words.data(), words.size() * sizeof(uint32_t));
        for (const auto& d : witness_plan) d.run(pass);
        return encoded;
    }

    std::array<Words, 3> evaluate(std::span<const Row> coefficients,
                                  const std::vector<Weights>& weights, WitnessStream* stream) {
        validate_stream(stream);
        if (coefficients.size() != witness_rows || weights.size() != committed)
            throw std::invalid_argument("Stage 2 dimensions do not match the commitment");
        // Reuse the Stage 1 transform for the single linear template.
        Words packed;
        packed.reserve(witness_rows * k * limbs);
        for (const auto& row : coefficients) {
            if (row.size() != k) throw std::invalid_argument("Wrong coefficient row length");
            Encoding::check_elements(row);
            append(packed, row);
        }
        queue.WriteBuffer(input, 0, packed.data(), packed.size() * sizeof(uint32_t));
        auto scalars = upload_weights(weights);
        auto cmd = device.CreateCommandEncoder();
        auto pass = cmd.BeginComputePass();
        for (const auto& d : witness_plan) d.run(pass);

        // In replay mode the following NTTs reuse the encoding scratch.
        Buffer table = encoded;
        if (stream) {
            pass.End();
            table = buffer(witness_rows * row_bytes, BufferUsage::Storage | BufferUsage::CopyDst);
            cmd.CopyBufferToBuffer(encoded, 0, table, 0, witness_rows * row_bytes);
            submit(cmd);
            cmd = device.CreateCommandEncoder();
            pass = cmd.BeginComputePass();
        }

        auto evaluate_layout = evaluate_tests.GetBindGroupLayout(0);
        auto add_layout = add_rows.GetBindGroupLayout(0);
        auto leaf = [&](size_t i, const Buffer& out) {
            const auto& source = witness(i, stream, cmd, pass);
            auto group = bind(evaluate_layout, {
                {.binding = 0, .buffer = out},
                {.binding = 1, .buffer = source},
                {.binding = 2, .buffer = table},
                {.binding = witness_rows == 4 ? 3u : 5u, .buffer = scalars.buffer,
                 .offset = i * scalars.stride, .size = scalars.bytes}});
            Dispatch{evaluate_tests, group, (n + 127) / 128, 1}.run(pass);
        };
        auto add = [&](const Buffer& left, const Buffer& right) {
            auto group = bind(add_layout, {
                {.binding = 0, .buffer = left},
                {.binding = 1, .buffer = right}});
            Dispatch{add_rows, group, (3 * n + 127) / 128, 1}.run(pass);
        };
        auto stack = fold(weights.size(), 3 * row_bytes, leaf, add);
        add(stack[0], masks_gpu); // apply the three batch masks once
        pass.End();

        // Fiat-Shamir sampling needs only the final three masked polynomials.
        auto flat = download(cmd, stack[0], 3 * row_bytes);
        std::array<Words, 3> tests;
        auto it = flat.begin();
        for (auto& row : tests) {
            row.assign(it, it + n * limbs);
            it += n * limbs;
        }
        return tests;
    }

    Words gather(std::span<const size_t> indices, WitnessStream* stream) {
        validate_stream(stream);
        if (indices.size() != samples || indices.back() >= n ||
            !std::is_sorted(indices.begin(), indices.end()) ||
            std::adjacent_find(indices.begin(), indices.end()) != indices.end())
            throw std::invalid_argument("Invalid opening columns");
        auto columns = upload(Words(indices.begin(), indices.end()), BufferUsage::Storage);
        const size_t size = (committed * witness_rows + 3) * samples * cell;
        auto result = buffer(size);
        auto layout = gather_columns.GetBindGroupLayout(0);
        auto cmd = device.CreateCommandEncoder();
        auto pass = cmd.BeginComputePass();
        size_t offset = 0;
        for (size_t i = 0; i <= committed; ++i) {
            const auto& source = i == committed ? masks_gpu : witness(i, stream, cmd, pass);
            const uint32_t count = (i == committed ? 3 : witness_rows) * samples;
            auto group = bind(layout, {
                {.binding = 0, .buffer = result, .offset = offset, .size = count * cell},
                {.binding = 1, .buffer = source},
                {.binding = 4, .buffer = columns}});
            Dispatch{gather_columns, group, (count + 127) / 128, 1}.run(pass);
            offset += count * cell;
        }
        pass.End();
        return download(cmd, result, size);
    }
};

WebGPUBatch::WebGPUBatch(const Encoding& plan, Cache mode, size_t rows)
    : Accelerator(mode), impl_(std::make_unique<Impl>(plan, mode, rows)) {}
WebGPUBatch::~WebGPUBatch() = default;
const std::string& WebGPUBatch::adapter() const { return impl_->name; }

Tree WebGPUBatch::commit(std::vector<Words>& witnesses, Words& masks, WitnessStream* stream) {
    return impl_->commit(witnesses, masks, stream);
}

std::array<Words, 3> WebGPUBatch::evaluate(std::span<const Row> coefficients,
                                           const std::vector<Weights>& weights,
                                           WitnessStream* stream) {
    return impl_->evaluate(coefficients, weights, stream);
}

Words WebGPUBatch::gather(std::span<const size_t> indices, WitnessStream* stream) {
    return impl_->gather(indices, stream);
}

void WebGPUBatch::release() noexcept {
    impl_->release();
}

} // namespace ligero::vm::zkp::batch
