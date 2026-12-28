// SPDX-License-Identifier: Apache-2.0
// Only the controller worker calls JS. The remaining workers generate blocks.
#include <zkp/rv/gpu.hpp>
#include <zkp/rv/protocol.hpp>
#include <zkp/rv/trace.hpp>
#include <emscripten.h>
#include <cstdio>
#include <iostream>

namespace ligero::vm::zkp::rv {
namespace {
enum Command { Init, Commit, CommitDone, Hash, Invert, Reset, Test, Finish, Gather, Write, Close, NextFamily, TestGrouped };

EM_JS(int, dispatch, (int op, const void* a, size_t alen, const void* b, size_t blen,
                      const void* c, size_t clen, int auxiliary), {
    return globalThis.sendRV(HEAPU8,op,a,alen,b,blen,c,clen,auxiliary);
});

using Bytes=std::span<const uint8_t>;
template<class T> Bytes bytes(const T& v) {
    return {reinterpret_cast<const uint8_t*>(v.data()),v.size()*sizeof(v[0])};
}
void send(Command op,Bytes a={},Bytes b={},Bytes c={},bool auxiliary=false) {
    if(dispatch(op,a.data(),a.size(),b.data(),b.size(),c.data(),c.size(),auxiliary))
        throw std::runtime_error("Browser worker failed");
}

// Stream the proof in order without retaining a second copy in MEMFS.
class ProofBuffer : public std::streambuf {
    std::vector<char> block=std::vector<char>(2<<20);
    uint64_t used=0;
    int sync() override {
        if(pptr()!=pbase()) {
            size_t size=pptr()-pbase();
            send(Write,{reinterpret_cast<const uint8_t*>(pbase()),size});
            used+=size;
            setp(block.data(),block.data()+block.size());
        }
        return 0;
    }
    int_type overflow(int_type x) override {
        sync();
        return traits_type::eq_int_type(x,traits_type::eof()) ? traits_type::not_eof(x)
                                                            : sputc(traits_type::to_char_type(x));
    }
    pos_type seekoff(off_type delta,std::ios_base::seekdir dir,std::ios_base::openmode) override {
        return dir==std::ios_base::cur && !delta ? pos_type(used+(pptr()-pbase())) : pos_type(-1);
    }
public:
    ProofBuffer() { setp(block.data(),block.data()+block.size()); }
};
} // namespace

struct GPU::Impl {
    size_t n, deferred_cells{};
    std::string name="Browser WebGPU";
};
GPU::GPU(const Codec& codec) : impl_(std::make_unique<Impl>()) {
    impl_->n=4*codec.packing();
    auto twiddles=codec.gpu_factors();
    send(Init,bytes(twiddles));
}
GPU::~GPU() = default;
const std::string& GPU::adapter() const { return impl_->name; }
void GPU::push(std::span<const F> tile,bool encoded,bool auxiliary) {
    send(encoded?Hash:Commit,bytes(tile),{},{},auxiliary);
}
batch::Digests GPU::finish_commit() {
    batch::Digests out(impl_->n);
    send(CommitDone,bytes(out));
    return out;
}
batch::Digests GPU::commit(std::span<const F> raw) {
    push(raw,false);
    return finish_commit();
}
void GPU::next_family() { send(NextFamily); }
void GPU::invert(std::span<F> values) {
    for(auto& v:values) if(!v.valid() || v.zero())
        throw std::domain_error("Invalid denominator");
    send(Invert,bytes(values));
}
void GPU::reset_tests() { send(Reset); }
void GPU::test(std::span<const F> raw,std::span<const F> coeff,
               std::span<const F> code,std::span<const F> linear,std::span<const F> quad,
               bool auxiliary) {
    const auto count=raw.size()/(impl_->n/4);
    if(code.size()!=count*test_repetitions || linear.size()!=code.size() ||
       coeff.size()!=raw.size()*test_repetitions || quad.size()%test_repetitions ||
       quad.size()/test_repetitions>count/3)
        throw std::invalid_argument("Invalid browser test tile");
    // A base tile uses a common linear power. In an auxiliary tile,
    // every middle row of the X,Y,Z pattern uses the balance weight.
    bool grouped=count>2;
    for(size_t rep=0;rep<test_repetitions && grouped;++rep) {
        auto w=linear.subspan(rep*count,count);
        for(size_t i=2;i<count && grouped;++i)
            grouped=w[i]==w[i%3==1?1:0];
    }
    std::vector<F> weights;
    weights.reserve(code.size()+linear.size()+quad.size());
    for(auto part:{code,linear,quad})
        weights.insert(weights.end(),part.begin(),part.end());
    send(grouped?TestGrouped:Test,bytes(raw),bytes(coeff),bytes(weights),auxiliary);
}
std::vector<F> GPU::finish_tests() {
    std::vector<F> out(test_rows*impl_->n);
    send(Finish,bytes(out));
    return out;
}
std::vector<F> GPU::gather(std::span<const F> raw,std::span<const size_t> indices,
                           bool auxiliary,bool defer) {
    static_assert(sizeof(size_t)==4);
    const size_t total=impl_->deferred_cells+raw.size()/(impl_->n/4)*indices.size();
    // An empty destination requests a deferred copy. On flush, the worker
    // returns all sampled cells in proof order, including this tile.
    std::vector<F> out(defer?0:total);
    send(Gather,bytes(raw),bytes(indices),bytes(out),auxiliary);
    impl_->deferred_cells=defer?total:0;
    return out;
}
extern "C" EMSCRIPTEN_KEEPALIVE int rv_prove(const uint8_t* data,size_t length,
    uint32_t input,uint32_t output,unsigned steps,unsigned block,unsigned k,unsigned limb,
    unsigned workers,unsigned range_limb) try {
    const double start=emscripten_get_now();
    const auto program=parse_elf({data,length});
    Trace trace(program,std::array{Run{input,output}},steps,block,limb,range_limb);
    const double layout=emscripten_get_now();
    trace.prepare(workers);
    const double ready=emscripten_get_now();
    ProofBuffer storage;
    std::ostream stream(&storage);
    auto m=prove_to_stream(trace.job,{k,workers,true},stream);
    const double done=emscripten_get_now();
    send(Close);
    std::printf(R"({"retired":%llu,"queries":%llu,"fields":%llu,"triples":%llu,"base_rows":%llu,"aux_rows":%llu,"bytes":%llu,"window":%llu,"preprocess":%.6f,"emulate":%.6f,"commit":%.6f,"reciprocal":%.6f,"tests":%.6f,"open":%.6f,"prove":%.6f,"controller":%s})" "\n",
        (unsigned long long)trace.retired,(unsigned long long)m.queries,(unsigned long long)m.fields,
        (unsigned long long)m.triples,(unsigned long long)m.base_rows,(unsigned long long)m.aux_rows,
        (unsigned long long)m.bytes,(unsigned long long)m.window,(layout-start)/1000.,(ready-layout)/1000.,
        m.commit,m.reciprocal,m.tests,m.open,(done-start)/1000.,m.controller_json().c_str());
    return 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
} // namespace ligero::vm::zkp::rv
