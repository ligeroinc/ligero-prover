// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/team.hpp>
#include <zkp/rv/field_arithmetic.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>

namespace ligero::vm::zkp::rv {

void team_encode(const Codec& codec, std::span<const F> raw, std::span<F> encoded,
                 const std::function<void(std::function<void(size_t)>)>& run,
                 size_t workers) {
    using namespace field_arithmetic;
    const size_t k = codec.packing();
    if (!workers || workers > size_t(std::barrier<>::max()) || !run)
        throw std::invalid_argument("Invalid encoding team");
    if (raw.size() % k || encoded.size() % 4 || encoded.size() / 4 != raw.size())
        throw std::invalid_argument("Expected K input and 4K output elements per row");
    if (raw.empty()) return;
    const std::less<const F*> before;
    if (before(raw.data(), encoded.data() + encoded.size()) &&
        before(encoded.data(), raw.data() + raw.size()))
        throw std::invalid_argument("Team encoding requires disjoint buffers");

    // Each chunk starts in the first quarter of its own destination span.
    // This leaves room for expansion in place, without a tile-sized copy.
    constexpr size_t chunk = 2048;
    const size_t rows = raw.size() / k;
    if (workers == 1 || k <= chunk) {
        run([&](size_t id) {
            for (size_t i = id; i < rows; i += workers)
                codec.encode(raw.subspan(i * k, k), encoded.subspan(4 * i * k, 4 * k));
        });
        return;
    }

    // Fail before launching the team. No worker can throw out of a barrier.
    check_elements(raw);
    const size_t chunks = raw.size() / chunk;
    std::atomic_size_t next{};
    std::barrier sync(std::ptrdiff_t(workers), [&]() noexcept {
        next.store(0, std::memory_order_relaxed);
    });
    run([&](size_t) {
        auto jobs = [&](size_t count, auto fn) {
            for (;;) {
                const size_t index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= count) break;
                fn(index * chunk);
            }
        };
        // Split every butterfly layer into disjoint pairs of chunks. A row
        // boundary is always a group boundary because half divides K/2.
        for (size_t half = k / 2; half >= chunk; half /= 2) {
            jobs(chunks / 2, [&](size_t i) {
                const size_t first = i & (half - 1);
                const size_t start = 2 * i - first;
                F* left = encoded.data() + 4 * start;
                F* right = left + 4 * half;
                if (half == k / 2) {
                    std::copy_n(raw.data() + start, chunk, left);
                    std::copy_n(raw.data() + start + half, chunk, right);
                }
                inverse_range(left, right, codec.inv_2k_.data(), k / half, first, chunk);
            });
            sync.arrive_and_wait();
        }
        // The remaining inverse layers, shift, and first forward layers all
        // fit in one independent chunk. Reuse it while hot without barriers.
        jobs(chunks, [&](size_t i) {
            auto row = encoded.subspan(4 * i, 4 * chunk);
            inverse(row.first(chunk), codec.inv_2k_);
            const F* shift = codec.shift_k_.data() + (i % k);
            for (size_t j = chunk; j-- > 0;) {
                const F x = mont_lazy(shift[j], row[j]);
                std::fill_n(row.data() + 4 * j, 4, x);
            }
            forward_lazy(row, codec.fwd_n_, 4);
        });
        sync.arrive_and_wait();
        // Expanded chunks are contiguous. Normalize each pair as soon as
        // its last layer is computed. The runner joins the final layer.
        for (size_t half = 4 * chunk; half < 4 * k; half *= 2) {
            jobs(2 * chunks, [&](size_t i) {
                const size_t first = i & (half - 1);
                F* left = encoded.data() + 2 * i - first;
                F* right = left + half;
                forward_range(left, right, codec.fwd_n_.data(), 2 * k / half, first, chunk);
                if (half == 2 * k) {
                    normalize({left, chunk});
                    normalize({right, chunk});
                }
            });
            if (half < 2 * k) sync.arrive_and_wait();
        }
    });
}

} // namespace ligero::vm::zkp::rv
