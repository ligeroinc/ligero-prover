// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/protocol.hpp>
#include <zkp/rv/gpu.hpp>
#include <zkp/rv/team.hpp>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif
#include <atomic>
#include <condition_variable>
#include <deque>
#include <optional>
#include <thread>

namespace ligero::vm::zkp::rv {
namespace {
using batch::Digest;
using batch::Tree;
using batch::Digests;
using batch::samples;
using Vec=std::vector<F>;
using View=std::span<const F>;
using Span=std::span<F>;
using Clock=std::chrono::steady_clock;
constexpr size_t MiB=1<<20, tile_bytes=64*MiB;
constexpr uint64_t version=0x01314d4932335652;
template<class T> byte_view bytes(const T& a) {
    return {reinterpret_cast<const uint8_t*>(a.data()),a.size()*sizeof(a[0])};
}
void require(bool ok,const char* why) {
    if(!ok) throw std::runtime_error(why);
}
struct Random {
    aes256ctr_engine<uint64_t> rng;
    explicit Random(const Digest& key):rng(key.data,params::iv) {}
    F operator()() {
        F x;
        do {
            for(auto& w:x.limb) w=rng();
            x.limb[3]&=(uint64_t(1)<<62)-1;
        } while(!x.valid());
        return x;
    }
};

struct Layout {
    size_t k,l,n;
    explicit Layout(size_t size): k(size),l(k-samples),n(4*k) {
        require(std::has_single_bit(k) && k>=256 && k<=131072,"unsupported packing");
    }
    size_t rows(size_t count) const { return (count+l-1)/l; }
    size_t base(const Shape& s) const { return rows(s.wires)+3*rows(s.products); }
    size_t aux(const Shape& s) const { return 3*rows(s.queries.size()); }
    size_t normal(size_t i) const { return (i/l)*k+i%l; }
    size_t triple(size_t i) const { return 3*(i/l)*k+i%l; }
    size_t pos(const Shape& s,uint32_t id) const {
        return (id&3) ? (rows(s.wires)+(id&3)-1)*k+triple(id>>2) :
                        normal((id>>2)-1);
    }
    template<class Callback>
    void tiles(size_t linear,size_t triples,Callback callback) const {
        size_t max_rows=tile_bytes/(n*sizeof(F)),offset=0;
        while(linear || triples) {
            size_t a=std::min(max_rows,linear);
            size_t t=std::min((max_rows-a)/3,triples);
            callback(offset,a+3*t,t);
            offset+=a+3*t;
            linear-=a;
            triples-=t;
        }
    }
};

// The shape and all counts come from the caller's public statement. Nothing
// parsed from the proof sizes an allocation or selects the relation.
Digest bind_job(const Job& job,const Layout& p) {
    params::hasher h;
    auto absorb=[&](const auto& v){ h<<uint64_t(v.size()); h<<bytes(v); };
    h<<"Ligero/RV/v1/statement"<<version<<uint64_t(p.k)<<uint64_t(samples);
    absorb(job.statement);
    absorb(job.tables.tags);
    absorb(job.tables.ends);
    absorb(job.tables.fields);
    h<<uint64_t(job.families.size());
    for(auto& family:job.families) {
        auto& s=family.shape;
        h<<uint64_t(family.count)<<uint64_t(s.wires)<<uint64_t(s.products);
        absorb(s.ends); absorb(s.constants); absorb(s.bindings); absorb(s.fields);
        for(auto t:s.terms) h<<t.id<<t.scale;
        h<<uint64_t(s.queries.size());
        for(auto q:s.queries) h<<q.tag<<q.start<<q.end<<q.enabled<<int32_t(q.sign);
        if(!s.bindings.empty()) for(size_t b=0;b<family.count;++b) {
            auto values=family.bindings(b);
            require(values.size()==s.bindings.size(),"missing public value");
            absorb(values);
        }
    }
    return h.flush_digest();
}

struct Lookup {
    Digest seed;
    Vec powers;
    F beta;
    Lookup(const Job& job,const Digest& statement,const Digest& root) {
        seed=hash<params::hasher>("Ligero/RV/v1/lookup",statement,root);
        Random random(seed);
        F alpha=random();
        beta=random();
        size_t arity=0,start=0;
        for(size_t end:job.tables.ends) {
            arity=std::max(arity,end-start);
            start=end;
        }
        for(auto& f:job.families)
            for(auto q:f.shape.queries) arity=std::max(arity,size_t(q.end-q.start));
        F a=alpha;
        for(size_t j=0;j<arity;++j,a*=alpha) powers.push_back(a.scaled());
    }
    Vec denominators(const Shape& s,const Frame& f) const {
        Vec result;
        result.reserve(s.queries.size());
        for(auto q:s.queries) {
            F d=beta+q.tag;
            for(size_t j=q.start;j<q.end;++j) {
                auto& v=f.get(s.fields[j]);
                if(!v.zero()) d+=F::mont(v,powers[j-q.start]);
            }
            require(!d.zero(),"zero lookup denominator");
            result.push_back(d);
        }
        return result;
    }
    Vec table(const Tables& tables) const {
        Vec result;
        size_t start=0;
        for(size_t i=0;i<tables.size();++i) {
            F d=beta+tables.tags[i];
            for(size_t j=start;j<tables.ends[i];++j)
                d+=F::mont(F(tables.fields[j]),powers[j-start]);
            result.push_back(d);
            start=tables.ends[i];
        }
        batch_inverse(result);
        return result;
    }
};

struct Template {
    Vec base,aux,bindings;
    F constant{};
    Template(const Layout& p,const Shape& s,const Lookup& lookup,Random& r,F balance)
        :base(p.base(s)*p.k),aux(p.aux(s)*p.k) {
        auto add=[&](uint32_t id,F value) { if(id) base[p.pos(s,id)]+=value; };
        size_t pos=0;
        for(size_t i=0;i<s.ends.size();++i) {
            F w=r();
            constant+=scale(w,s.constants[i]);
            for(;pos<s.ends[i];++pos) {
                auto t=s.terms[pos];
                add(t.id,scale(w,t.scale));
            }
        }
        for(auto id:s.bindings) {
            F w=r();
            add(id,w); bindings.push_back(-w);
        }
        for(size_t i=0;i<s.queries.size();++i) {
            const auto& q=s.queries[i];
            size_t off=p.triple(i);
            F x=r(),z=r();
            aux[off]=x;
            aux[off+p.k]=balance;
            aux[off+2*p.k]=z;
            // X equals the compressed committed tuple plus beta. Z equals
            // the signed selector. X*Y=Z forces Y=0 on disabled events.
            constant-=x*(lookup.beta+q.tag);
            for(size_t j=q.start;j<q.end;++j)
                add(s.fields[j],-F::mont(x,lookup.powers[j-q.start]));
            F signed_weight=scale(-z,q.sign);
            if(q.enabled==UINT32_MAX) constant+=signed_weight;
            else add(q.enabled,signed_weight);
        }
    }
    F offset(const Family& f,size_t index) const {
        F result=constant;
        if(!bindings.empty()) {
            auto pub=f.bindings(index);
            for(size_t i=0;i<bindings.size();++i) result+=bindings[i]*pub[i];
        }
        return result;
    }
};

// A bounded queue is maintained by the ordered consumer. No worker waits
// for its descendants, even when proving with a single worker.
class Pool {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> queue;
    std::vector<std::thread> threads;
    bool stop{};
public:
    explicit Pool(size_t count) {
        require(count && count<=8,"expected 1..8 workers");
        for(size_t i=0;i<count;++i) threads.emplace_back([&] {
            for(;;) {
                std::unique_lock lock(mutex);
                ready.wait(lock,[&]{return stop || !queue.empty();});
                if(queue.empty()) return;
                auto task=std::move(queue.front()); queue.pop_front();
                lock.unlock();
                task();
            }
        });
    }
    size_t size() const { return threads.size(); }
    ~Pool() {
        { std::lock_guard lock(mutex); stop=true; }
        ready.notify_all();
        for(auto& thread:threads) thread.join();
    }
    template<class Fn>
    auto submit(Fn fn) {
        using Task=std::packaged_task<std::invoke_result_t<Fn>()>;
        auto task=std::make_shared<Task>(std::move(fn));
        auto result=task->get_future();
        { std::lock_guard lock(mutex); queue.emplace_back([task]{(*task)();}); }
        ready.notify_one();
        return result;
    }
    template<class Fn>
    void parallel(size_t n,Fn fn) {
        size_t size=std::min(threads.size(),n);
        std::vector<std::future<void>> futures;
        for(size_t i=0;i<size;++i) futures.push_back(submit([&,i] {
            fn(i*n/size,(i+1)*n/size);
        }));
        for(auto& v:futures) v.wait();
        for(auto& v:futures) v.get();
    }
};
template<class T,class Join>
struct Frontier {
    Join join;
    std::vector<std::optional<T>> levels;
    void push(T node) {
        size_t i=0;
        while(i<levels.size() && levels[i]) {
            node=join(std::move(*levels[i]),std::move(node));
            levels[i++].reset();
        }
        if(i==levels.size()) levels.emplace_back();
        levels[i].emplace(std::move(node));
    }
    T finish() {
        std::optional<T> right;
        for(auto& level:levels) if(level) {
            if(right) *right=join(std::move(*level),std::move(*right));
            else right.emplace(std::move(*level));
        }
        require(right.has_value(),"empty reduction");
        levels.clear();
        return std::move(*right);
    }
};

struct Weights {
    Vec code,linear,quad;
    Weights(Random& r,size_t rows,size_t t,bool aux,F power)
        :code(rows),linear(rows,power),quad(t) {
        for(F& x:code) x=r();
        for(F& x:quad) x=r();
        if(aux) for(size_t i=1;i<rows;i+=3) linear[i]=1;
    }
};

void dot(Span sums,View data,View coeff,const Weights& w,size_t begin,size_t end) {
    size_t n=sums.size()/3;
    for(size_t row=0;row<w.code.size();++row) {
        F a=w.code[row].scaled(), b=w.linear[row].scaled();
        for(size_t j=begin;j<end;++j) {
            size_t pos=row*n+j;
            sums[j]+=F::mont(a,data[pos]);
            sums[j+n]+=F::mont(b,data[pos]*coeff[pos]);
        }
    }
    size_t off=(w.code.size()-3*w.quad.size())*n;
    for(F x:w.quad) {
        x=x.scaled();
        for(size_t j=begin;j<end;++j) {
            size_t pos=off+j;
            sums[j+2*n]+=F::mont(x,data[pos]*data[pos+n]-data[pos+2*n]);
        }
        off+=3*n;
    }
}
Vec gather(View data,size_t n,const std::vector<size_t>& cols) {
    Vec out;
    out.reserve(data.size()/n*cols.size());
    for(size_t i=0;i<data.size();i+=n)
        for(size_t j:cols) out.push_back(data[i+j]);
    return out;
}

// Mac hardware SHA-256 without a provider lookup per column. The independent
// verifier uses the original OpenSSL implementation on every platform.
class LeafHash {
#ifdef __APPLE__
    CC_SHA256_CTX ctx;
public:
    LeafHash() { CC_SHA256_Init(&ctx); }
    void update(byte_view v) { CC_SHA256_Update(&ctx,v.data(),CC_LONG(v.size())); }
    Digest finish() {
        Digest result;
        CC_SHA256_Final(result.data,&ctx);
        CC_SHA256_Init(&ctx);
        return result;
    }
#else
    params::hasher h;
public:
    void update(byte_view v) { h<<v; }
    Digest finish() { return h.flush_digest(); }
#endif
};

struct Engine : Layout {
    Pool pool;
    Codec codec;
#ifdef LIGERO_BATCH_WEBGPU
    std::unique_ptr<GPU> gpu;
#endif
    explicit Engine(Options opt):Layout(opt.k),pool(opt.workers),codec(k) {
#ifdef LIGERO_BATCH_WEBGPU
#ifdef __EMSCRIPTEN__
        if(opt.gpu) gpu=std::make_unique<GPU>(codec);
#else
        if(opt.gpu) gpu=std::make_unique<GPU>(k,opt.ntt);
#endif
#else
        require(!opt.gpu,"native WebGPU unavailable in CPU build");
#endif
    }
    Vec encode(View raw) {
        Vec out(raw.size()*4);
        if(k>=65536 && raw.size()/k<pool.size()) {
            team_encode(codec,raw,out,[&](auto run){
                pool.parallel(pool.size(),[&](size_t id,size_t){run(id);});
            },pool.size());
            return out;
        }
        pool.parallel(raw.size()/k,[&](size_t start,size_t end) {
            for(size_t i=start;i<end;++i)
                codec.encode(raw.subspan(i*k,k),Span(out).subspan(i*n,n));
        });
        return out;
    }
    Digests columns(View data,size_t width) {
        Digests d(width);
        pool.parallel(width,[&](size_t start,size_t end) {
            LeafHash h;
            for(size_t j=start;j<end;++j) {
                for(size_t i=j;i<data.size();i+=width) h.update(bytes(data.subspan(i,1)));
                d[j]=h.finish();
            }
        });
        return d;
    }
    Digests commit(View raw) {
#ifdef LIGERO_BATCH_WEBGPU
        if(gpu) return gpu->commit(raw);
#endif
        return columns(encode(raw),n);
    }
    Vec open(View raw,const std::vector<size_t>& cols) {
#ifdef LIGERO_BATCH_WEBGPU
        if(gpu) return gpu->gather(raw,cols);
#endif
        Vec out(raw.size()/k*cols.size());
        pool.parallel(raw.size()/k,[&](size_t start,size_t end) {
            for(size_t i=start;i<end;++i)
                codec.gather(raw.subspan(i*k,k),cols,Span(out).subspan(i*cols.size(),cols.size()));
        });
        return out;
    }
    void test(Span sums,View raw,View coeff,const Weights& w) {
#ifdef LIGERO_BATCH_WEBGPU
        if(gpu) return gpu->test(raw,coeff,w.code,w.linear,w.quad);
#endif
        Vec data=encode(raw);
        pool.parallel(n,[&](size_t start,size_t end){dot(sums,data,coeff,w,start,end);});
    }
    Vec masks(const Digest& secret) {
        Random r(hash<params::hasher>("mask",secret));
        Vec result(3*n);
        for(size_t j=0;j<3;++j) {
            Vec raw(j?2*k:k);
            F sum;
            for(size_t i=0;i<raw.size();++i) {
                if(j==2 && i<2*l && i%2==0) continue;
                if(j==1 && i==2*(l-1)) raw[i]=-sum;
                else raw[i]=r();
                if(j==1 && i<2*l && i%2==0) sum+=raw[i];
            }
            codec.encode(raw,Span(result).subspan(j*n,n));
        }
        return result;
    }
};

struct Block {
    Frame frame;
    Vec denominators;
};

// Consume in statement order even if later blocks are ready first. Drain
// outstanding jobs on all exits before releasing the statement or challenges.
template<class Fn>
void replay(Pool& pool,const Family& family,size_t window,const Lookup* lookup,
            bool histogram,Fn visit) {
    std::deque<std::future<Block>> pending;
    size_t submitted=0;
    try {
        for(size_t i=0;i<family.count;++i) {
            while(submitted<family.count && pending.size()<window) {
                pending.push_back(pool.submit([&,b=submitted++] {
                    Block result{family.capture(b,histogram)};
                    auto& f=result.frame;
                    auto& s=family.shape;
                    require(f.values.size()==s.wires+1 && f.triples.size()==3*s.products,
                            "replay changed circuit dimensions");
                    if(lookup) result.denominators=lookup->denominators(s,f);
                    return result;
                }));
            }
            auto next=std::move(pending.front());
            pending.pop_front();
            visit(i,next.get());
        }
    } catch(...) {
        for(auto& task:pending) task.wait();
        throw;
    }
}
void pad(Span data,const Layout& p,Digest secret,size_t family,size_t b,size_t type) {
    Random r(hash<params::hasher>("padding",secret,uint64_t(family),uint64_t(b),uint64_t(type)));
    for(size_t i=p.l;i<data.size();i+=p.k)
        for(auto& x:data.subspan(i,samples)) x=r();
}
Vec base_rows(const Layout& p,const Shape& s,const Frame& f) {
    Vec out(p.base(s)*p.k);
    for(size_t i=0;i<s.wires;++i) out[p.normal(i)]=f.values[i+1];
    size_t offset=p.rows(s.wires)*p.k;
    for(size_t i=0;i<s.products;++i)
        for(size_t j=0;j<3;++j) out[offset+p.triple(i)+j*p.k]=f.triples[3*i+j];
    return out;
}
Vec aux_rows(Engine& p,const Shape& s,const Block& block) {
    Vec out(p.aux(s)*p.k);
    Vec reciprocals=block.denominators;
#ifdef LIGERO_BATCH_WEBGPU
    if(p.gpu) p.gpu->invert(reciprocals);
    else
#endif
    batch_inverse(reciprocals);
    for(size_t i=0;i<s.queries.size();++i) {
        auto q=s.queries[i];
        F enabled=q.enabled==UINT32_MAX ? F(1) : block.frame.get(q.enabled);
        F z=scale(enabled,q.sign);
        size_t offset=p.triple(i);
        out[offset]=block.denominators[i];
        // All valid selectors are Boolean. No full field multiplication is
        // needed for a disabled event or a signed copy of a reciprocal.
        out[offset+p.k]=enabled.zero() ? F{} : enabled==F(1)
            ? scale(reciprocals[i],q.sign) : z*reciprocals[i];
        out[offset+2*p.k]=z;
    }
    return out;
}
using Counts=std::vector<uint64_t>;
Counts plus_counts(Counts a,const Counts& b) {
    for(size_t i=0;i<a.size();++i) a[i]+=b[i];
    return a;
}
using HashTree=Frontier<Digests,decltype(&batch::hash_pair)>;

struct Private {
    Digest secret;
    Vec masks,counts;
    const testing::Hooks* hooks{};
    size_t window{};
    Vec rows(Engine& p,const Shape& shape,const Block& block,size_t family,size_t b,bool aux) {
        Vec raw=aux ? aux_rows(p,shape,block) : base_rows(p,shape,block.frame);
        pad(raw,p,secret,family,b,aux);
        if(aux && hooks && hooks->change_aux) hooks->change_aux(family,b,raw);
        return raw;
    }
    void commit(Engine& p,const Job& job,const Lookup* lookup,Tree& tree) {
        bool aux=lookup!=nullptr;
        auto merge=[&](Digests left,const Digests& right) {
            p.pool.parallel(left.size(),[&](size_t start,size_t end) {
                LeafHash h;
                constexpr char tag[]="Ligero/EditBatch/v1/pair";
                for(size_t i=start;i<end;++i) {
                    h.update({reinterpret_cast<const uint8_t*>(tag),sizeof(tag)});
                    h.update(left[i].data);
                    h.update(right[i].data);
                    left[i]=h.finish();
                }
            });
            return left;
        };
        Frontier<Digests,decltype(merge)> hashes{merge};
        Frontier<Counts,decltype(&plus_counts)> histogram{plus_counts};
#ifdef LIGERO_BATCH_WEBGPU
        // Complete subtrees have the same height. The last one may be
        // shorter and is always the rightmost child, just as in Frontier.
        size_t pending_tiles=0;
        auto device_push=[&](View tile,bool encoded) {
            p.gpu->push(tile,encoded);
            if(++pending_tiles==GPU::commitment_chunk) {
                hashes.push(p.gpu->finish_commit());
                pending_tiles=0;
            }
        };
#endif
        auto push=[&](View raw,size_t linear,size_t triples) {
            p.tiles(linear,triples,[&](size_t offset,size_t count,size_t){
                auto tile=raw.subspan(offset*p.k,count*p.k);
#ifdef LIGERO_BATCH_WEBGPU
                if(p.gpu) { device_push(tile,false); return; }
#endif
                hashes.push(p.commit(tile));
            });
        };
        for(size_t j=0;j<job.families.size();++j) {
            auto& family=job.families[j];
            auto& s=family.shape;
            replay(p.pool,family,window,lookup,!aux,[&](size_t b,Block block){
                if(!aux) {
                    Counts hits(job.tables.size());
                    for(auto h:block.frame.hits) ++hits.at(h);
                    histogram.push(std::move(hits));
                }
                auto raw=rows(p,s,block,j,b,aux);
                push(raw,aux?0:p.rows(s.wires),p.rows(aux?s.queries.size():s.products));
            });
        }
        if(!aux) {
            auto totals=histogram.finish();
            counts.resize(p.rows(totals.size())*p.k);
            for(size_t i=0;i<totals.size();++i) counts[p.normal(i)]=totals[i];
            pad(counts,p,secret,job.families.size(),0,0);
            push(counts,p.rows(totals.size()),0);
            masks=p.masks(secret);
#ifdef LIGERO_BATCH_WEBGPU
            if(p.gpu) device_push(masks,true);
            else
#endif
            hashes.push(p.columns(masks,p.n));
        }
#ifdef LIGERO_BATCH_WEBGPU
        if(pending_tiles) hashes.push(p.gpu->finish_commit());
#endif
        tree=hashes.finish();
    }
};

template<class T> void write(std::ostream& out,const T& obj) {
    static_assert(std::is_trivially_copyable_v<T>);
    out.write(reinterpret_cast<const char*>(&obj),sizeof(T));
}
void write_vec(std::ostream& out,View v) {
    out.write(reinterpret_cast<const char*>(v.data()),v.size_bytes());
}
template<class T> void read(std::istream& in,T& obj) {
    static_assert(std::is_trivially_copyable_v<T>);
    in.read(reinterpret_cast<char*>(&obj),sizeof(T));
}
Vec read_vec(std::istream& in,size_t count) {
    Vec result(count);
    in.read(reinterpret_cast<char*>(result.data()),count*sizeof(F));
    for(auto& x:result) require(x.valid(),"noncanonical proof field");
    return result;
}
struct Transcript {
    std::array<Digest,2> roots;
    Digest challenge;
    Vec tests;
    std::vector<size_t> cols;

    void select(size_t n) {
        auto key=hash<params::hasher>("Ligero/RV/v1/open",challenge,bytes(tests));
        aes256ctr_engine<uint32_t> rng(key.data,params::iv);
        std::vector<size_t> population(n);
        std::iota(population.begin(),population.end(),0);
        portable_sample(population.begin(),population.end(),std::back_inserter(cols),samples,rng);
        std::sort(cols.begin(),cols.end());
    }
    void header(std::ostream& out,Engine& p,Tree* trees) const {
        write(out,version);
        write(out,uint64_t(p.k));
        write(out,roots);
        write_vec(out,tests);
        auto siblings=compute_sibling_positions(cols,2*p.n-1);
        for(size_t i=0;i<2;++i) {
            auto nodes=trees[i].decommit(cols);
            for(auto pos:siblings) write(out,nodes[pos]);
        }
    }
};

// Both paths derive the same sparse matrix exactly once per family. The
// verifier retains 192 columns of it and has no private replay callback.
Vec plus_rows(Vec a,const Vec& b) {
    for(size_t i=0;i<a.size();++i) a[i]+=b[i];
    return a;
}
struct Reader {
    std::ifstream& in;
    HashTree base{batch::hash_pair},aux{batch::hash_pair};
    Vec tile(bool second,size_t rows) {
        auto data=read_vec(in,rows*samples);
        auto words=batch::View(reinterpret_cast<const uint32_t*>(data.data()),
                               data.size()*batch::limbs);
        (second?aux:base).push(batch::hash_columns(words,samples));
        return data;
    }
};

F evaluate(Engine& p,const Job& job,const Lookup& lookup,Transcript& t,
           Private* prover,Reader* reader) {
    const size_t width=prover?p.n:samples;
#if defined(__EMSCRIPTEN__) && defined(LIGERO_BATCH_WEBGPU)
    // Transfer each coefficient tile once as a K-element message. The
    // browser extends and caches it on the GPU throughout its family.
    const bool device_coeff=bool(p.gpu);
#else
    constexpr bool device_coeff=false;
#endif
    const size_t coeff_width=device_coeff?p.k:width;
    Random linear(hash<params::hasher>("linear",t.challenge));
    Random weights(hash<params::hasher>("rows",t.challenge));
    F balance=linear(),rho=linear(),power=1,constant;
    Frontier<Vec,decltype(&plus_rows)> results{plus_rows};
    auto encode=[&](Vec raw) {
        if(device_coeff) return raw;
        auto encoded=p.encode(raw);
        if(!prover) return gather(encoded,p.n,t.cols);
        return encoded;
    };
    for(size_t j=0;j<=job.families.size();++j) {
        Vec sums;
#ifdef LIGERO_BATCH_WEBGPU
        if(p.gpu) {
#ifdef __EMSCRIPTEN__
            if(j) p.gpu->next_family();
            else
#endif
            p.gpu->reset_tests();
        } else
#endif
        sums.resize(3*width);
        auto process=[&](bool aux,size_t rows,size_t triples,View raw,View coeff,F factor) {
            p.tiles(rows,triples,[&](size_t offset,size_t count,size_t tcount){
                Weights w(weights,count,tcount,aux,factor);
                auto c=coeff.subspan(offset*coeff_width,count*coeff_width);
                if(prover) p.test(sums,raw.subspan(offset*p.k,count*p.k),c,w);
                else dot(sums,reader->tile(aux,count),c,w,0,samples);
            });
        };
        Vec base,aux;
        if(j<job.families.size()) {
            const auto& family=job.families[j];
            const auto& s=family.shape;
            Template matrix(p,s,lookup,linear,balance);
            base=encode(std::move(matrix.base));
            aux=encode(std::move(matrix.aux));
            auto visit=[&](size_t b,const Block& block) {
                constant+=matrix.offset(family,b)*power;
                Vec data;
                if(prover) data=prover->rows(p,s,block,j,b,false);
                process(false,p.rows(s.wires),p.rows(s.products),data,base,power);
                if(prover) data=prover->rows(p,s,block,j,b,true);
                process(true,0,p.rows(s.queries.size()),data,aux,power);
                power*=rho;
            };
            if(prover) replay(p.pool,family,prover->window,&lookup,false,visit);
            else {
                Block dummy;
                for(size_t i=0;i<family.count;++i) visit(i,dummy);
            }
        } else {
            auto inv=lookup.table(job.tables);
            Vec coeff(p.rows(inv.size())*p.k);
            for(size_t i=0;i<inv.size();++i) coeff[p.normal(i)]=-balance*inv[i];
            base=encode(std::move(coeff));
            process(false,p.rows(inv.size()),0,prover?View(prover->counts):View{},base,1);
        }
#ifdef LIGERO_BATCH_WEBGPU
        if(p.gpu) {
            if(device_coeff && j<job.families.size()) continue;
            sums=p.gpu->finish_tests();
        }
#endif
        results.push(std::move(sums));
    }
    auto checks=results.finish();
    if(prover) checks=plus_rows(std::move(checks),prover->masks);
    else checks=plus_rows(std::move(checks),reader->tile(false,3));
    if(prover) t.tests=std::move(checks);
    else require(checks==gather(t.tests,p.n,t.cols),"opened tests disagree");
    return constant;
}

void open(Engine& p,const Job& job,const Lookup& lookup,const Transcript& t,
          Private& prover,std::ostream& out) {
    auto pull=[&](View data,size_t linear,size_t triples) {
        p.tiles(linear,triples,[&](size_t offset,size_t count,size_t) {
            write_vec(out,p.open(data.subspan(offset*p.k,count*p.k),t.cols));
        });
    };
    for(size_t j=0;j<job.families.size();++j) {
        auto& family=job.families[j];
        auto& s=family.shape;
        replay(p.pool,family,prover.window,&lookup,false,[&](size_t b,Block block){
            pull(prover.rows(p,s,block,j,b,false),p.rows(s.wires),p.rows(s.products));
            pull(prover.rows(p,s,block,j,b,true),0,p.rows(s.queries.size()));
        });
    }
    pull(prover.counts,p.rows(job.tables.size()),0);
    write_vec(out,gather(prover.masks,p.n,t.cols));
}
void check_degree(Engine& p,const Transcript& t,F constant) {
    Vec decoded(p.k);
    for(size_t i=0;i<3;++i) {
        p.codec.decode(View(t.tests).subspan(i*p.n,p.n),decoded,i?2*p.k:p.k);
        if(i==1) {
            for(size_t j=0;j<p.l;++j) constant+=decoded[j];
            require(constant.zero(),"linear or lookup balance failed");
        }
        if(i==2) for(size_t j=0;j<p.l;++j)
            require(decoded[j].zero(),"quadratic test failed");
    }
}
} // namespace

Metrics describe(const Job& job,size_t k) {
    Layout p(k);
    Metrics m;
    m.base_rows=p.rows(job.tables.size())+3;
    m.fields=job.tables.size();
    m.window=8;
    for(auto& f:job.families) {
        auto& s=f.shape;
        require(f.count && f.count<=UINT32_MAX && s.wires && !s.queries.empty(),
                "invalid family");
        m.base_rows+=f.count*p.base(s);
        m.aux_rows+=f.count*p.aux(s);
        m.fields+=f.count*(s.wires+3*(s.products+s.queries.size()));
        m.queries+=f.count*s.queries.size();
        m.triples+=f.count*(s.products+s.queries.size());
        m.equations+=f.count*(s.ends.size()+s.bindings.size()+2*s.queries.size());
        m.template_bytes=std::max(m.template_bytes,uint64_t((p.base(s)+p.aux(s))*p.n*sizeof(F)));
        size_t frame_bytes=sizeof(F)*(1+s.wires+3*s.products+2*s.queries.size());
        m.window=std::min<uint64_t>(m.window,128*MiB/frame_bytes);
    }
    require(m.aux_rows && job.tables.size(),"missing lookups");
    // Excludes the two transcript-dependent sibling lists.
    m.bytes=80+sizeof(F)*(3*p.n+samples*(m.base_rows+m.aux_rows));
    return m;
}

static Metrics run(const Job& job,Options options,const std::filesystem::path& file,
                   const testing::Hooks* hooks,std::ostream* stream=nullptr) {
    auto start=Clock::now();
    auto elapsed=[&] {
        auto now=Clock::now();
        double seconds=std::chrono::duration<double>(now-start).count();
        start=now; return seconds;
    };
    auto m=describe(job,options.k);
    require(m.window && m.template_bytes<=256*MiB,"shape too large, use smaller blocks");
    m.window=std::min<uint64_t>(options.workers,m.window);
#ifdef __EMSCRIPTEN__
    // Chrome has a separate GPU process, renderer and shared staging pages.
    m.window=std::min<uint64_t>(3,m.window);
#endif
    Engine p(options);
#ifdef LIGERO_BATCH_WEBGPU
    if(p.gpu) {
        m.adapter=p.gpu->adapter();
#ifndef __EMSCRIPTEN__
        m.ntt_dispatches=p.gpu->ntt_dispatches();
        m.opening_prefix=p.gpu->opening_prefix();
#endif
    }
#endif
    Private prover;
    prover.hooks=hooks;
    prover.window=m.window;
    prover.secret=hooks?hash<params::hasher>("fixed test seed",hooks->seed):batch::fresh_seed();
    auto statement=bind_job(job,p);
    Tree trees[2];
    Transcript t;
    prover.commit(p,job,nullptr,trees[0]);
    t.roots[0]=trees[0].root();
    m.commit=elapsed();
    Lookup lookup(job,statement,t.roots[0]);
    prover.commit(p,job,&lookup,trees[1]);
    t.roots[1]=trees[1].root();
    m.reciprocal=elapsed();
    t.challenge=hash<params::hasher>("Ligero/RV/v1/tests",lookup.seed,t.roots[1]);
    evaluate(p,job,lookup,t,&prover,nullptr);
    m.tests=elapsed();
    t.select(p.n);
    std::ofstream disk;
    if(!stream) disk.open(file,std::ios::binary);
    std::ostream& out=stream ? *stream : disk;
    out.exceptions(std::ios::badbit|std::ios::failbit);
    t.header(out,p,trees);
    open(p,job,lookup,t,prover,out);
    m.bytes=out.tellp();
    if(stream) out.flush();
    else disk.close();
    m.open=elapsed();
    return m;
}
Metrics prove(const Job& job,Options opt,const std::filesystem::path& path) {
    return run(job,opt,path,nullptr);
}
Metrics prove_to_stream(const Job& job,Options opt,std::ostream& stream) {
    return run(job,opt,{},nullptr,&stream);
}
Metrics testing::prove(const Job& job,Options opt,const std::filesystem::path& path,
                       const testing::Hooks& hooks) {
    return run(job,opt,path,&hooks);
}

void verify(const Job& job,Options options,const std::filesystem::path& file) {
    auto m=describe(job,options.k);
    require(m.template_bytes<=256*MiB,"shape too large");
    auto length=std::filesystem::file_size(file);
    require(length>=m.bytes && length<=m.bytes+2*samples*19*sizeof(Digest),"proof length");
    Engine p({options.k,options.workers,false});
    std::ifstream in(file,std::ios::binary);
    in.exceptions(std::ios::badbit|std::ios::failbit);
    uint64_t magic,k;
    read(in,magic); read(in,k);
    require(magic==version && k==p.k,"wrong proof type or dimensions");
    Transcript t;
    read(in,t.roots);
    Lookup lookup(job,bind_job(job,p),t.roots[0]);
    t.challenge=hash<params::hasher>("Ligero/RV/v1/tests",lookup.seed,t.roots[1]);
    t.tests=read_vec(in,3*p.n);
    t.select(p.n);
    auto siblings=compute_sibling_positions(t.cols,2*p.n-1);
    require(length==m.bytes+2*siblings.size()*sizeof(Digest),"bad opening dimensions");
    Tree::decommitment nodes[2];
    for(auto& tree:nodes) {
        tree=Tree::decommitment(2*p.n-1,t.cols);
        for(auto pos:siblings) {
            Digest digest;
            read(in,digest);
            tree.insert(pos,digest);
        }
    }
    Reader reader{in};
    F constant=evaluate(p,job,lookup,t,nullptr,&reader);
    require(uint64_t(in.tellg())==length && in.peek()==EOF,"extra bytes");
    auto base=reader.base.finish(),aux=reader.aux.finish();
    require(Tree::recommit(base,nodes[0])==t.roots[0],"base opening authentication");
    require(Tree::recommit(aux,nodes[1])==t.roots[1],"aux opening authentication");
    check_degree(p,t,constant);
}
} // namespace ligero::vm::zkp::rv
