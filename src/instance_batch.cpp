// SPDX-License-Identifier: Apache-2.0
#include <charconv>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <thread>

#include <zkp/batch/batch.hpp>
#ifdef LIGERO_BATCH_WEBGPU
#include <zkp/batch/webgpu.hpp>
#endif

using namespace ligero::vm::zkp::batch;

namespace {

struct Options {
    std::string wasm = "edit_distance.wasm", proof = "batch.pb", reference = "abcdef", inputs;
    std::string stage1, stage2, cache;
    size_t k = 32768, count = 100;
    size_t workers = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
};

size_t number(std::string_view value) {
    size_t x = 0;
    const auto end = value.data() + value.size();
    auto [p, ec] = std::from_chars(value.data(), end, x);
    if (ec != std::errc{} || p != end || !x)
        throw std::invalid_argument("Expected a positive integer");
    return x;
}

std::vector<std::string> private_inputs(const Options& opt) {
    std::vector<std::string> words;
    if (opt.inputs.empty()) {
        if (opt.reference != "abcdef" || opt.count > 1036)
            throw std::invalid_argument("Supply --inputs for a custom reference or more than 1036 instances");
        // Preserve 00..99 and continue with A0..ZZ. Every prefix differs
        // from "ab" at both positions, with up to two more substitutions.
        constexpr std::string_view digits = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        for (size_t i = 0; i < opt.count; ++i) {
            auto word = opt.reference;
            word[0] = i < 100 ? digits[i / 10] : digits[10 + (i - 100) / 36];
            word[1] = i < 100 ? digits[i % 10] : digits[(i - 100) % 36];
            if (i % 3 >= 1) word[2] = 'X';
            if (i % 3 == 2) word[3] = 'Y';
            words.push_back(std::move(word));
        }
    } else {
        std::ifstream in(opt.inputs);
        if (!in) throw std::runtime_error("Cannot read private inputs");
        for (std::string word; std::getline(in, word);) {
            if (word.ends_with('\r')) word.pop_back();
            if (word.size() != opt.reference.size() || word.find('\0') != std::string::npos)
                throw std::invalid_argument("Private word has wrong byte length or contains NUL");
            words.push_back(std::move(word));
        }
        if (in.bad() || words.size() != opt.count)
            throw std::invalid_argument("Expected one private word per instance");
    }
    return words;
}

} // namespace

int main(int argc, char** argv) try {
    const std::string_view action = argc > 1 ? argv[1] : "";
    if ((action != "prove" && action != "verify") || argc % 2) {
        std::cerr << "Usage: instance_batch prove|verify [--wasm FILE] [--proof FILE] "
                     "[--packing 32768|auto] [--instances 100] [--workers N] "
                     "[--stage1 cpu|webgpu] [--stage2 cpu|webgpu] "
                     "[--witness-cache regenerate|device] [--reference abcdef] [--inputs FILE (prove only)]\n";
        return action == "--help" ? 0 : 1;
    }
    Options opt;
    for (int i = 2; i < argc; i += 2) {
        const std::string_view key = argv[i];
        const char* value = argv[i + 1];
        if (key == "--wasm") opt.wasm = value;
        else if (key == "--proof") opt.proof = value;
        else if (key == "--reference") opt.reference = value;
        else if (key == "--stage1" && action == "prove") opt.stage1 = value;
        else if (key == "--stage2" && action == "prove") opt.stage2 = value;
        else if (key == "--witness-cache" && action == "prove") opt.cache = value;
        else if (key == "--inputs" && action == "prove") opt.inputs = value;
        else if (key == "--packing") opt.k = std::string_view(value) == "auto" ? 0 : number(value);
        else if (key == "--instances") opt.count = number(value);
        else if (key == "--workers") opt.workers = number(value);
        else throw std::invalid_argument("Unexpected option " + std::string(key));
    }

    if (opt.stage2.empty()) opt.stage2 = opt.cache.empty() ? "cpu" : "webgpu";
    if (!opt.cache.empty() && opt.stage2 != "webgpu")
        throw std::invalid_argument("--witness-cache requires --stage2 webgpu");
    if (opt.cache.empty() && opt.stage2 == "webgpu") opt.cache = "regenerate";
    if (!opt.cache.empty() && opt.cache != "device" && opt.cache != "regenerate")
        throw std::invalid_argument("Expected --witness-cache regenerate or device");
    if (opt.stage1.empty()) opt.stage1 = opt.stage2;
    if (opt.stage2 != "cpu" && opt.stage2 != "webgpu")
        throw std::invalid_argument("Expected --stage2 cpu or webgpu");
    if (opt.stage1 != "cpu" && opt.stage1 != "webgpu")
        throw std::invalid_argument("Expected --stage1 cpu or webgpu");
    if (opt.stage2 == "webgpu" && opt.stage1 != "webgpu")
        throw std::invalid_argument("WebGPU Stage 2 requires WebGPU Stage 1");

    if (opt.cache == "regenerate") opt.workers = std::min<size_t>(opt.workers, 8);
    const EditProgram program(opt.wasm);
    const Batch batch(program, opt.reference, opt.k, opt.count, opt.workers);
    opt.k = batch.statement().k;
    const size_t rows = batch.statement().witness_rows;
    std::cout << std::fixed << std::setprecision(6)
              << "Edit distance < 5, " << opt.count << " instances, " << opt.reference.size()
              << " bytes, " << std::min(opt.workers, opt.count) << " workers\n"
              << "K=" << opt.k << " L=" << opt.k - samples << " N=" << 4 * opt.k
              << " samples=" << samples << std::endl;
    if (action == "prove") {
        std::unique_ptr<Accelerator> accelerate;
        double setup = 0;
        if (opt.stage1 == "webgpu") {
#ifdef LIGERO_BATCH_WEBGPU
            Timings init;
            const auto cache = opt.stage2 == "cpu" ? Cache::Host :
                               opt.cache == "device" ? Cache::Device : Cache::Regenerate;
            auto gpu = std::make_unique<WebGPUBatch>(batch.encoding(), cache, rows);
            setup = init.lap();
            std::cout << "WebGPU: " << gpu->adapter() << "\n"
                      << (cache == Cache::Regenerate ? "Witness cache: regenerate" :
                          cache == Cache::Device ? "Encoded rows on GPU" : "Encoded rows on CPU")
                      << "\nWebGPU setup                      " << setup << " s" << std::endl;
            accelerate = std::move(gpu);
#else
            throw std::runtime_error("Rebuild with -DLIGERO_BATCH_WEBGPU=ON to use WebGPU");
#endif
        }
        Timings t;
        auto proof = batch.prove(private_inputs(opt), t, accelerate.get());
        std::cout << "Per instance: " << t.linear_count << " linear, " << t.quadratic_count
                  << " quadratic slots, " << rows << " witness rows\n"
                  << "Batch: " << opt.count * rows << " witness rows + 3 masks\n"
                  << "Stage 1 (witness, encode, commit)  " << t.stage1 << " s\n"
                  << "Stage 2 (shared template, tests)   " << t.stage2 << " s\n"
                  << "Stage 3 (sample, open columns)     " << t.stage3 << " s\n"
                  << "Prover stages                     " << t.stage1 + t.stage2 + t.stage3
                  << " s\n"
                  << "Stages plus backend setup          " << setup + t.stage1 + t.stage2 + t.stage3
                  << " s" << std::endl;
        // Do not publish a proof if even one input failed the assertion.
        batch.verify(proof);
        write_proof(opt.proof, batch.statement(), proof);
        std::cout << "Self-check passed. Wrote " << opt.proof << " ("
                  << std::filesystem::file_size(opt.proof) << " bytes)\n";
    } else {
        const auto proof = read_proof(opt.proof, batch.statement());
        Timings t;
        batch.verify(proof);
        std::cout << "Batch verified in " << t.lap() << " s\n";
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Batch failed: " << e.what() << '\n';
    return 1;
}
