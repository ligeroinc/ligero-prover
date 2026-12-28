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
enum Command { Init, Commit, CommitDone, Hash, Invert, Reset, Test, Finish, Gather, Write, Close, NextFamily };

EM_JS(int, dispatch, (int op, const void* a, size_t alen, const void* b, size_t blen,
                      const void* c, size_t clen), {
    return globalThis.sendRV(HEAPU8,op,a,alen,b,blen,c,clen);
});

using Bytes=std::span<const uint8_t>;
template<class T> Bytes bytes(const T& v) {
    return {reinterpret_cast<const uint8_t*>(v.data()),v.size()*sizeof(v[0])};
}
void send(Command op,Bytes a={},Bytes b={},Bytes c={}) {
    if(dispatch(op,a.data(),a.size(),b.data(),b.size(),c.data(),c.size()))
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
    size_t n;
    std::string name="Browser WebGPU";
};
GPU::GPU(const Codec& codec) : impl_(std::make_unique<Impl>()) {
    impl_->n=4*codec.packing();
    auto twiddles=codec.gpu_factors();
    send(Init,bytes(twiddles));
}
GPU::~GPU() = default;
const std::string& GPU::adapter() const { return impl_->name; }
void GPU::push(std::span<const F> tile,bool encoded) {
    send(encoded?Hash:Commit,bytes(tile));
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
               std::span<const F> code,std::span<const F> linear,std::span<const F> quad) {
    std::vector<F> weights;
    weights.reserve(2*(code.size()+quad.size()));
    for(auto w:code) weights.push_back(w.scaled());
    for(auto w:linear) weights.push_back(w.scaled().scaled());
    for(auto w:quad) {
        auto q=w.scaled();
        weights.push_back(q.scaled());
        weights.push_back(q);
    }
    send(Test,bytes(raw),bytes(coeff),bytes(weights));
}
std::vector<F> GPU::finish_tests() {
    std::vector<F> out(3*impl_->n);
    send(Finish,bytes(out));
    return out;
}
std::vector<F> GPU::gather(std::span<const F> raw,std::span<const size_t> indices) {
    static_assert(sizeof(size_t)==4);
    std::vector<F> out(raw.size()/(impl_->n/4)*indices.size());
    send(Gather,bytes(raw),bytes(indices),bytes(out));
    return out;
}
extern "C" EMSCRIPTEN_KEEPALIVE void rv_invert(F* stripe,size_t count) {
    batch_inverse({stripe,count});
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
    std::printf(R"({"retired":%llu,"queries":%llu,"fields":%llu,"triples":%llu,"base_rows":%llu,"aux_rows":%llu,"bytes":%llu,"window":%llu,"preprocess":%.6f,"emulate":%.6f,"commit":%.6f,"reciprocal":%.6f,"tests":%.6f,"open":%.6f,"prove":%.6f})" "\n",
        (unsigned long long)trace.retired,(unsigned long long)m.queries,(unsigned long long)m.fields,
        (unsigned long long)m.triples,(unsigned long long)m.base_rows,(unsigned long long)m.aux_rows,
        (unsigned long long)m.bytes,(unsigned long long)m.window,(layout-start)/1000.,(ready-layout)/1000.,
        m.commit,m.reciprocal,m.tests,m.open,(done-start)/1000.);
    return 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
} // namespace ligero::vm::zkp::rv
