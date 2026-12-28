// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <zkp/rv/field.hpp>
#include <zkp/rv/machine.hpp>
#include <algorithm>
#include <functional>
#include <limits>
#include <utility>
#include <boost/container/small_vector.hpp>

namespace ligero::vm::zkp::rv {

// Wire zero denotes the constant zero. Other wire IDs encode the kind in
// their low two bits. No witness-dependent addresses enter the equations.
struct V {
    uint32_t id{};
    uint64_t value{}; // native hint only, never used by the verifier
};
struct Term { uint32_t id; int64_t scale; };
struct E {
    boost::container::small_vector<Term, 4> terms;
    int64_t c{};
    E(int64_t x = 0) : c(x) {}
    E(V v) { if (v.id) terms.push_back({v.id,1}); }
    E& operator+=(const E& b) {
        terms.insert(terms.end(),b.terms.begin(),b.terms.end());
        c += b.c;
        return *this;
    }
};
inline E operator+(E a, const E& b) { a += b; return a; }
inline E operator*(E a, int64_t m) {
    for (auto& t:a.terms) t.scale *= m;
    a.c *= m;
    return a;
}
inline E operator*(int64_t m,E a) { return a*m; }
inline E operator-(E a) { return a*(-1); }
inline E operator-(E a, E b) { a += -std::move(b); return a; }
inline F integer(int64_t n) { return n < 0 ? -F(0-uint64_t(n)) : F(n); }
inline F scale(F v,int64_t n) {
    if (!n) return {};
    if (n==1) return v;
    if (n==-1) return -v;
    return v*integer(n);
}

struct Query {
    uint32_t tag, start, end, enabled;
    int sign;
};
struct Shape {
    std::vector<Term> terms;
    std::vector<uint32_t> ends;
    std::vector<int64_t> constants;
    std::vector<uint32_t> bindings;
    std::vector<Query> queries;
    std::vector<uint32_t> fields;
    size_t wires{}, products{};
};
struct Tables;
struct Frame {
    std::vector<F> values{F{}}, triples;
    std::vector<uint32_t> hits;
    const F& get(uint32_t id) const {
        return (id&3) ? triples[3*(id>>2)+(id&3)-1] : values[id>>2];
    }
    F eval(const E& expr) const {
        F a=integer(expr.c);
        for (const auto& t:expr.terms) a+=scale(get(t.id),t.scale);
        return a;
    }
    void check_hits(const Shape&,const Tables&) const;
    void check(const Shape&,std::span<const uint64_t> pub={}) const;
};
struct Tables {
    std::vector<uint32_t> tags, ends;
    std::vector<uint64_t> fields;
    std::array<uint32_t,64> offsets{};
    uint32_t append(uint32_t tag,std::span<const uint64_t> tuple);
    uint32_t range(unsigned bits);
    uint32_t logic(Op op,unsigned bits);
    size_t size() const { return tags.size(); }
};

class Circuit {
    Shape* shape_;
    Tables& tables_;
    Frame& f_;
    bool count_;
    unsigned limb_, range_limb_;
public:
    Circuit(Shape* s, Tables& t, Frame& f, bool count=false, unsigned limb=8,
            unsigned range_limb=8)
        : shape_(s),tables_(t),f_(f),count_(count),limb_(limb),range_limb_(range_limb) {
        if(range_limb!=8 && range_limb!=13)
            throw std::invalid_argument("range limb must be 8 or 13");
    }
    V wire(uint64_t x) {
        auto id=uint32_t(f_.values.size()<<2);
        f_.values.emplace_back(x);
        return {id,x};
    }
    V bind(uint64_t value) {
        V v=wire(value);
        if(shape_) shape_->bindings.push_back(v.id);
        return v;
    }
    void eq(const E& a,const E& b=0);
    V mul(const E& a,const E& b);
    V inverse_or_zero(const E&);
    V bit(bool x);
    void range(V x,unsigned bits=32);
    void logic(Op op,V a,V b,V z);
    static constexpr V always{UINT32_MAX,1};
    void event(uint32_t tag,std::span<const V> tuple,int sign,V enabled=always);
    void event(uint32_t tag,std::initializer_list<V> fields,int sign,V enabled=always) {
        event(tag,std::span(fields),sign,enabled);
    }
    void lookup(uint32_t tag,std::span<const V> tuple,uint32_t index,V enabled=always) {
        event(tag,tuple,1,enabled);
        if(count_ && enabled.value) f_.hits.push_back(index);
    }
    void lookup(uint32_t tag,std::initializer_list<V> tuple,uint32_t index,V enabled=always) {
        lookup(tag,std::span(tuple),index,enabled);
    }
    void finish() {
        if(shape_) {
            shape_->wires=f_.values.size()-1;
            shape_->products=f_.triples.size()/3;
        }
    }
};
} // namespace ligero::vm::zkp::rv
