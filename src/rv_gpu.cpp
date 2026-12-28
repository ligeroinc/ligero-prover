// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/gpu.hpp>

#include <webgpu/webgpu_cpp.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>

namespace ligero::vm::zkp::rv {
namespace {
using namespace wgpu;
constexpr size_t cell = sizeof(F);
constexpr size_t digest_size = sizeof(batch::Digest);
static_assert(cell == 8 && digest_size == 32 && test_repetitions == 2 && batch::samples == 192);
constexpr size_t max_encoded = 64u << 20;
constexpr size_t max_raw = max_encoded / 4;
constexpr size_t max_cached = 128u << 20;
constexpr size_t window = 32u << 20;

uint32_t groups(size_t items) { return (items + 127) / 128; }

constexpr auto storage = BufferUsage::Storage | BufferUsage::CopySrc | BufferUsage::CopyDst;
constexpr auto staging = BufferUsage::CopyDst | BufferUsage::MapRead;
constexpr auto wait_only = CallbackMode::WaitAnyOnly;

struct Dispatch {
    ComputePipeline kernel;
    BindGroup group;
    uint32_t x;

    void run(const ComputePassEncoder& pass, uint32_t y = 1) const {
        pass.SetPipeline(kernel);
        pass.SetBindGroup(0, group);
        pass.DispatchWorkgroups(x, y);
    }
};
} // namespace

struct GPU::Impl {
    std::mutex error_lock;
    std::string error, name;
    Instance instance;
    Device device;
    Queue queue;
    const uint32_t k, n, tile;
    const size_t row_bytes, digest_bytes;
    Buffer input, encoded, aggregate, readback, roots;
    std::vector<Dispatch> transform;
    size_t opening_prefix = 0;
    std::vector<Buffer> opening_configs;
    ComputePipeline hash, pair, gather, open_columns, evaluate, grouped, invert_stripes, prepare_aux;

    struct Coefficients {
        const F* start;
        size_t bytes;
        Buffer buffer;
    };
    std::vector<Coefficients> cache;
    size_t cached = 0, pending = 0, submissions = 0;
    // Deferred openings occupy a contiguous prefix of the readback buffer.
    size_t opening_bytes = 0;
    bool accumulating = false;
    // At most 13 digest buffers for a chunk of 8192 leaf tiles. The
    // final carry reuses a consumed buffer, including at the root.
    std::vector<Buffer> levels, spare;
    size_t tiles = 0;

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
            tile * cell > limits.maxComputeWorkgroupStorageSize ||
            tile / 2 > limits.maxComputeInvocationsPerWorkgroup ||
            tile / 2 > limits.maxComputeWorkgroupSizeX ||
            max_encoded / row_bytes > limits.maxComputeWorkgroupsPerDimension ||
            max_encoded / cell / 256 > limits.maxComputeWorkgroupsPerDimension ||
            2 * max_encoded > limits.maxStorageBufferBindingSize ||
            2 * max_encoded > limits.maxBufferSize)
            throw std::runtime_error("RV tile exceeds WebGPU device limits");
    }

    Buffer buffer(size_t size, BufferUsage usage = storage) {
        BufferDescriptor desc{.usage = usage, .size = size};
        auto b = device.CreateBuffer(&desc);
        check();
        return b;
    }

    template<class T>
    Buffer upload(std::span<const T> data, BufferUsage usage = BufferUsage::Storage) {
        auto b = buffer(data.size_bytes(), usage | BufferUsage::CopyDst);
        queue.WriteBuffer(b, 0, data.data(), data.size_bytes());
        return b;
    }

    // Limit both byte count and queue depth for queued commitments, tests
    // and openings. Draining leaves any staged opening prefix intact.
    void drain() {
        if (!submissions) return;
        bool done = false;
        wait(queue.OnSubmittedWorkDone(wait_only, [&](QueueWorkDoneStatus status, StringView) {
            done = status == QueueWorkDoneStatus::Success;
        }));
        if (!done) throw std::runtime_error("WebGPU queue failed");
        pending = submissions = 0;
    }

    void read(const CommandEncoder& cmd, const Buffer& from, void* dest, size_t bytes,
              size_t prefix = 0) {
        if (prefix != opening_bytes) throw std::logic_error("Unfinished opening batch");
        const size_t length = prefix + bytes;
        auto src = length <= max_raw ? readback : buffer(length, staging);
        cmd.CopyBufferToBuffer(from, 0, src, prefix, bytes);
        submit(cmd);
        bool ok = false;
        wait(src.MapAsync(MapMode::Read, 0, length, wait_only,
            [&](MapAsyncStatus status, StringView) { ok = status == MapAsyncStatus::Success; }));
        if (!ok) throw std::runtime_error("WebGPU readback failed");
        std::memcpy(dest, src.GetConstMappedRange(0, length), length);
        src.Unmap();
        pending = submissions = opening_bytes = 0;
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

    void init_ntt(NttVariant mode) {
        const auto module = shader(tile == 256 ? "rv_ntt256.wgsl" : "rv_ntt512.wgsl");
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
        // Compile only the distinct pipelines actually used at this packing.
        std::map<std::string_view, ComputePipeline> pipelines;
        const uint32_t max_radix = mode == NttVariant::radix8 ? 8 :
                                   mode == NttVariant::radix4 ? 4 : 2;

        roots = upload<F>(Codec(k).gpu_factors());
        // The row count only controls dispatch Y. Reuse this plan for all
        // tile heights, including a short final tile.
        auto pass = [&](const char* entry, uint32_t length, uint32_t h) {
            auto& kernel = pipelines[entry];
            if (!kernel) kernel = pipeline(module, entry, pl);
            const uint32_t params[] = {k, n, h, 0};
            auto cfg = upload<uint32_t>(params, BufferUsage::Uniform);
            auto group = bind(layout, {
                {.binding = 0, .buffer = input},
                {.binding = 1, .buffer = encoded},
                {.binding = 2, .buffer = roots},
                {.binding = 3, .buffer = cfg}});
            transform.push_back({kernel, group, length / tile});
        };
        // Each fused group covers a power-of-two radix. Its uniform h is
        // the smallest butterfly distance, even for descending inverse DIF.
        auto global = [&](bool inverse, uint32_t h, uint32_t radix) {
            const char* entry = radix == 8 ? (inverse ? "inverse_radix8" : "forward_radix8") :
                                radix == 4 ? (inverse ? "inverse_radix4" : "forward_radix4") :
                                             (inverse ? "inverse_pass" : "forward_pass");
            pass(entry, inverse ? k : n, h);
        };
        for (uint32_t span = k; span > tile;) {
            const uint32_t radix = std::min(max_radix, span / tile);
            span /= radix;
            global(true, span, radix);
        }
        pass("inverse_local", k, 0);
        pass("forward_local", n, 0);
        // All paths hand identical 512-point subtransforms to open_columns.
        if (tile == 256) global(false, 256, 2);
        opening_prefix = transform.size();
        for (uint32_t h = 512; h < n;) {
            const uint32_t radix = std::min(max_radix, n / h);
            global(false, h, radix);
            h *= radix;
        }
        for (uint32_t span = 1024; span <= n; span *= 2) {
            const uint32_t cfg[] = {k, n, span, 0};
            opening_configs.push_back(upload<uint32_t>(cfg, BufferUsage::Uniform));
        }
    }

    Impl(size_t packing, NttVariant mode)
        : k(packing), n(4 * k), tile(mode == NttVariant::base ? 256 : 512),
          row_bytes(cell * n), digest_bytes(digest_size * n) {
        if (packing < tile) throw std::invalid_argument("NTT tile exceeds packing");
        if (packing < 256 || packing > 131072 || !std::has_single_bit(packing))
            throw std::invalid_argument("WebGPU packing must be a power of two in [256,131072]");
        init_device();
        input = buffer(max_raw);
        encoded = buffer(max_encoded);
        readback = buffer(max_raw, staging);
        aggregate = buffer(test_rows * row_bytes);
        init_ntt(mode);
        auto sha = shader("rv_sha256.wgsl");
        hash = pipeline(sha, "hash_goldilocks");
        pair = pipeline(sha, "hash_pair");
        auto module = shader("rv_tests.wgsl");
        gather = pipeline(module, "gather");
        open_columns = pipeline(module, "open_columns");
        evaluate = pipeline(module, "evaluate");
        grouped = pipeline(module, "evaluate_grouped");
        invert_stripes = pipeline(module, "invert_stripes");
        prepare_aux = pipeline(module, "prepare_aux");
    }

    uint32_t rows(std::span<const F> raw) const {
        if (raw.empty() || raw.size() % k || raw.size() > max_raw / cell)
            throw std::invalid_argument("Expected complete RV rows up to 64 MiB encoded");
        return raw.size() / k;
    }

    void encode(const ComputePassEncoder& pass, std::span<const F> raw, bool auxiliary,
                bool opening = false) {
        if (auxiliary && raw.size() % (3 * k))
            throw std::invalid_argument("Expected complete auxiliary triples");
        queue.WriteBuffer(input, 0, raw.data(), raw.size_bytes());
        if (auxiliary) {
            // Prepare Y directly in the NTT input, reusing the encoded buffer
            // for prefix products and the existing K,N uniform.
            auto group = bind(prepare_aux.GetBindGroupLayout(0), {
                {.binding = 4, .buffer = input, .size = raw.size_bytes()},
                {.binding = 5, .buffer = encoded, .size = raw.size_bytes()},
                {.binding = 11, .buffer = opening_configs.front()}});
            Dispatch{prepare_aux, group, groups(raw.size() / (3 * 32))}.run(pass);
        }
        const size_t end = opening ? opening_prefix : transform.size();
        for (size_t i = 0; i < end; ++i) transform[i].run(pass, raw.size() / k);
    }

    // Reuse encoding scratch for two adjacent digest arrays. The newest
    // (right) digest always lives in input, which also receives the result.
    void merge(const CommandEncoder& cmd, const Buffer& left) {
        cmd.CopyBufferToBuffer(left, 0, encoded, 0, digest_bytes);
        cmd.CopyBufferToBuffer(input, 0, encoded, digest_bytes, digest_bytes);
        auto pass = cmd.BeginComputePass();
        auto group = bind(pair.GetBindGroupLayout(0), {
            {.binding = 0, .buffer = encoded, .size = 2 * digest_bytes},
            {.binding = 1, .buffer = input, .size = digest_bytes}});
        Dispatch{pair, group, groups(n)}.run(pass);
        pass.End();
    }

    void push(std::span<const F> tile, bool is_encoded, bool auxiliary) {
        if (accumulating || tiles >= GPU::commitment_chunk)
            throw std::logic_error("Invalid commitment state");
        if (is_encoded && (auxiliary || tile.size() != test_rows * n))
            throw std::invalid_argument("Expected six encoded masks");
        const auto count = is_encoded ? test_rows : rows(tile);
        if (pending + tile.size_bytes() > window || submissions >= 16) drain();
        auto cmd = device.CreateCommandEncoder();
        auto pass = cmd.BeginComputePass();
        if (is_encoded) queue.WriteBuffer(encoded, 0, tile.data(), tile.size_bytes());
        else encode(pass, tile, auxiliary);
        auto group = bind(hash.GetBindGroupLayout(0), {
            {.binding = 0, .buffer = encoded, .size = count * row_bytes},
            {.binding = 1, .buffer = input, .size = digest_bytes}});
        Dispatch{hash, group, groups(n)}.run(pass);
        pass.End();
        size_t level = 0;
        while (level < levels.size() && levels[level]) {
            merge(cmd, levels[level]);
            spare.push_back(std::move(levels[level++]));
        }
        if (level == levels.size()) levels.emplace_back();
        if (spare.empty()) {
            levels[level] = buffer(digest_bytes, BufferUsage::CopySrc | BufferUsage::CopyDst);
        } else {
            levels[level] = std::move(spare.back());
            spare.pop_back();
        }
        cmd.CopyBufferToBuffer(input, 0, levels[level], 0, digest_bytes);
        submit(cmd);
        pending += tile.size_bytes();
        ++submissions;
        ++tiles;
    }

    batch::Digests finish_commit() {
        if (!tiles) throw std::logic_error("Empty commitment");
        auto cmd = device.CreateCommandEncoder();
        bool first = true;
        for (const auto& left : levels) {
            if (!left) continue;
            if (first) cmd.CopyBufferToBuffer(left, 0, input, 0, digest_bytes);
            else merge(cmd, left);
            first = false;
        }
        batch::Digests leaves(n);
        read(cmd, input, leaves.data(), digest_bytes);
        levels.clear();
        spare.clear();
        tiles = 0;
        return leaves;
    }

    std::vector<F> open(std::span<const F> raw, std::span<const size_t> indices,
                        bool auxiliary, bool defer) {
        const auto count = rows(raw);
        if (indices.empty() || indices.size() > n)
            throw std::invalid_argument("Invalid RV sample count");
        std::vector<uint32_t> columns;
        for (size_t i : indices) {
            if (i >= n) throw std::invalid_argument("Invalid RV column");
            columns.push_back(i);
        }
        const auto cells_out = count * columns.size();
        const auto bytes = cell * cells_out;
        if ((defer || opening_bytes) && bytes > max_raw - opening_bytes)
            throw std::invalid_argument("Opening batch exceeds readback capacity");
        const size_t upload_bytes = raw.size_bytes() + columns.size() * sizeof(uint32_t);
        if (pending + upload_bytes > window || submissions >= 16) drain();
        auto ids = upload<uint32_t>(columns);
        auto cmd = device.CreateCommandEncoder();
        auto pass = cmd.BeginComputePass();
        Buffer out;
        if (indices.size() <= 256) {
            // Drop unselected NTT branches after the 512-point stage.
            encode(pass, raw, auxiliary, true);
            out = encoded;
            auto scratch = input;
            size_t cells = cells_out * (n / 1024);
            for (const auto& cfg : opening_configs) {
                auto group = bind(open_columns.GetBindGroupLayout(0), {
                    {.binding = 7, .buffer = out},
                    {.binding = 8, .buffer = scratch, .size = cells * cell},
                    {.binding = 9, .buffer = roots},
                    {.binding = 10, .buffer = ids},
                    {.binding = 11, .buffer = cfg}});
                Dispatch{open_columns, group, groups(cells)}.run(pass);
                std::swap(out, scratch);
                cells /= 2;
            }
        } else {
            encode(pass, raw, auxiliary);
            out = bytes <= max_raw ? input : buffer(bytes);
            auto group = bind(gather.GetBindGroupLayout(0), {
                {.binding = 0, .buffer = out, .size = bytes},
                {.binding = 1, .buffer = encoded, .size = count * row_bytes},
                {.binding = 10, .buffer = ids}});
            Dispatch{gather, group, uint32_t((cells_out + 255) / 256)}.run(pass);
        }
        pass.End();
        if (defer) {
            cmd.CopyBufferToBuffer(out, 0, readback, opening_bytes, bytes);
            submit(cmd);
            opening_bytes += bytes;
            pending += upload_bytes;
            ++submissions;
            return {};
        }
        // Queue order preserves the previous tiles. A single map now
        // delivers all sampled rows in the order required by the proof.
        std::vector<F> result(opening_bytes / cell + cells_out);
        read(cmd, out, result.data(), bytes, opening_bytes);
        return result;
    }

    void invert_tile(std::span<F> values) {
        // One stripe per lane. The GPU inverts each stripe product itself.
        queue.WriteBuffer(input, 0, values.data(), values.size_bytes());
        auto group = bind(invert_stripes.GetBindGroupLayout(0), {
            {.binding = 4, .buffer = input, .size = values.size_bytes()},
            {.binding = 5, .buffer = encoded, .size = values.size_bytes()}});
        auto cmd = device.CreateCommandEncoder();
        auto pass = cmd.BeginComputePass();
        Dispatch{invert_stripes, group, groups((values.size() + 31) / 32)}.run(pass);
        pass.End();
        read(cmd, input, values.data(), values.size_bytes());
    }

    void test(std::span<const F> raw, std::span<const F> coeff,
              std::span<const F> code, std::span<const F> linear,
              std::span<const F> quad, bool auxiliary) {
        if (!accumulating) throw std::logic_error("Call reset_tests before test");
        const auto count = rows(raw);
        if (code.size() != test_repetitions * count || linear.size() != code.size() ||
            quad.size() % test_repetitions || quad.size() / test_repetitions > count / 3 ||
            coeff.size() != code.size() * n)
            throw std::invalid_argument("Invalid RV test tile dimensions");

        std::vector<F> weights;
        weights.reserve(2 * code.size() + quad.size());
        for (auto part : {code, linear, quad})
            weights.insert(weights.end(), part.begin(), part.end());
        Buffer coefficients;
        for (const auto& entry : cache) {
            if (entry.start == coeff.data() && entry.bytes == coeff.size_bytes()) {
                coefficients = entry.buffer;
                break;
            }
        }
        const size_t bytes = raw.size_bytes() + cell * weights.size() +
                             (coefficients ? 0 : coeff.size_bytes());
        // Tiles larger than the window are submitted alone.
        if (pending + bytes > window || submissions >= 16) drain();
        if (!coefficients) {
            coefficients = upload(coeff);
            if (cached + coeff.size_bytes() <= max_cached) {
                cache.push_back({coeff.data(), coeff.size_bytes(), coefficients});
                cached += coeff.size_bytes();
            }
        }

        auto factors = upload<F>(weights);
        bool shared = count > 2;
        for (size_t off = 0; off < linear.size() && shared; off += count)
            for (size_t r = 2; r < count && shared; ++r)
                shared = linear[off + r] == linear[off + (r % 3 == 1 ? 1 : 0)];
        const auto& kernel = shared ? grouped : evaluate;
        auto cmd = device.CreateCommandEncoder();
        auto pass = cmd.BeginComputePass();
        encode(pass, raw, auxiliary);
        auto group = bind(kernel.GetBindGroupLayout(0), {
            {.binding = 0, .buffer = aggregate},
            {.binding = 1, .buffer = encoded, .size = count * row_bytes},
            {.binding = 2, .buffer = coefficients},
            {.binding = 3, .buffer = factors}});
        Dispatch{kernel, group, groups(n)}.run(pass, test_repetitions);
        pass.End();
        submit(cmd);
        pending += bytes;
        ++submissions;
    }

    void reset() {
        drain();
        cache.clear();
        cached = 0;
        auto cmd = device.CreateCommandEncoder();
        cmd.ClearBuffer(aggregate);
        submit(cmd);
        accumulating = true;
    }

    std::vector<F> finish() {
        if (!accumulating) throw std::logic_error("Call reset_tests before finish_tests");
        std::vector<F> result(test_rows * n);
        read(device.CreateCommandEncoder(), aggregate, result.data(), result.size() * cell);
        cache.clear();
        cached = 0;
        accumulating = false;
        return result;
    }
};

GPU::GPU(size_t k, NttVariant mode) : impl_(std::make_unique<Impl>(k, mode)) {}
size_t GPU::ntt_dispatches() const { return impl_->transform.size(); }
size_t GPU::opening_prefix() const { return impl_->opening_prefix; }
GPU::~GPU() = default;
const std::string& GPU::adapter() const { return impl_->name; }
void GPU::push(std::span<const F> tile, bool encoded, bool auxiliary) {
    impl_->push(tile, encoded, auxiliary);
}
batch::Digests GPU::finish_commit() { return impl_->finish_commit(); }
batch::Digests GPU::commit(std::span<const F> raw) {
    if (impl_->tiles) throw std::logic_error("Unfinished commitment");
    push(raw, false);
    return finish_commit();
}

std::vector<F> GPU::gather(std::span<const F> raw, std::span<const size_t> indices,
                           bool auxiliary, bool defer) {
    return impl_->open(raw, indices, auxiliary, defer);
}

void GPU::invert(std::span<F> values) {
    // Reject invalid denominators before overwriting an earlier tile.
    for (const auto& value : values) {
        if (!value.valid()) throw std::invalid_argument("Noncanonical Goldilocks element");
        if (value.zero()) throw std::domain_error("Cannot invert zero in Goldilocks");
    }
    while (!values.empty()) {
        auto tile = values.first(std::min(values.size(), max_raw / cell));
        impl_->invert_tile(tile);
        values = values.subspan(tile.size());
    }
}

void GPU::reset_tests() { impl_->reset(); }

void GPU::test(std::span<const F> raw, std::span<const F> coeff,
               std::span<const F> code, std::span<const F> linear, std::span<const F> quad, bool auxiliary) {
    impl_->test(raw, coeff, code, linear, quad, auxiliary);
}

std::vector<F> GPU::finish_tests() { return impl_->finish(); }

} // namespace ligero::vm::zkp::rv
