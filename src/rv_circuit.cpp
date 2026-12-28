// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/circuit.hpp>

namespace ligero::vm::zkp::rv {
void Circuit::eq(const E& a,const E& b) {
    if(!shape_) return;
    for (const auto& t:a.terms) shape_->terms.push_back(t);
    for (const auto& t:b.terms) shape_->terms.push_back({t.id,-t.scale});
    shape_->ends.push_back(shape_->terms.size());
    shape_->constants.push_back(a.c-b.c);
}
V Circuit::mul(const E& a,const E& b) {
    uint32_t first=uint32_t(4*(f_.triples.size()/3))+1;
    F x=f_.eval(a), y=f_.eval(b), z=x*y;
    f_.triples.insert(f_.triples.end(),{x,y,z});
    if(shape_) {
        eq(V{first},a);
        eq(V{first+1},b);
    }
    return {first+2,z.limb[0]};
}
V Circuit::inverse_or_zero(const E& a) {
    F x=f_.eval(a);
    V v=wire(0);
    if(!x.zero()) f_.values.back()=x.inv();
    v.value=f_.values.back().limb[0];
    return v;
}
V Circuit::bit(bool x) {
    uint32_t first=uint32_t(4*(f_.triples.size()/3))+1;
    f_.triples.insert(f_.triples.end(),3,F(x));
    if(shape_) {
        eq(V{first},V{first+1});
        eq(V{first},V{first+2});
    }
    return {first,x};
}
void Circuit::event(uint32_t tag,std::span<const V> tuple,int sign,V enabled) {
    if(!shape_) return;
    uint32_t start=shape_->fields.size();
    for(V v:tuple) shape_->fields.push_back(v.id);
    shape_->queries.push_back({tag,start,uint32_t(shape_->fields.size()),enabled.id,sign});
}
uint32_t Tables::append(uint32_t tag,std::span<const uint64_t> tuple) {
    tags.push_back(tag);
    fields.insert(fields.end(),tuple.begin(),tuple.end());
    ends.push_back(fields.size());
    return tags.size()-1;
}
uint32_t Tables::range(unsigned bits) {
    if(bits<1 || bits>13) throw std::invalid_argument("range width");
    if(!offsets[bits]) {
        offsets[bits]=size()+1;
        for (uint64_t i=0;i<(1u<<bits);++i) append(bits,std::array{i});
    }
    return offsets[bits]-1;
}
static unsigned logic_tag(Op op) {
    if(op==Op::XOR) return 40;
    if(op==Op::AND) return 41;
    if(op==Op::OR) return 42;
    throw std::invalid_argument("unsupported logic operation");
}
uint32_t Tables::logic(Op op,unsigned bits) {
    if(bits!=4 && bits!=8) throw std::invalid_argument("logic width");
    auto tag=logic_tag(op);
    if(!offsets[tag]) {
        offsets[tag]=size()+1;
        for (uint64_t a=0;a<(1u<<bits);++a)
            for (uint64_t b=0;b<(1u<<bits);++b) {
                auto z=op==Op::XOR?(a^b):op==Op::AND?(a&b):(a|b);
                append(tag,std::array{a,b,z});
            }
    }
    return offsets[tag]-1;
}
void Circuit::range(V x,unsigned bits) {
    if(!bits || bits>32) throw std::invalid_argument("range bits");
    E sum;
    for(unsigned i=0;i<bits;i+=range_limb_) {
        // The top limb uses its own narrower table to enforce the exact bound.
        unsigned width=std::min(range_limb_,bits-i);
        auto v=bits<=range_limb_ ? x : wire((x.value>>i)&((1u<<width)-1));
        if(shape_ || count_) {
            auto offset=tables_.range(width);
            lookup(width,{v},offset+v.value);
        }
        if(shape_) sum+=v*(int64_t(1)<<i);
    }
    if(shape_ && bits>range_limb_) eq(sum,x);
}
void Circuit::logic(Op op,V a,V b,V z) {
    uint32_t begin=(shape_||count_) ? tables_.logic(op,limb_) : 0;
    V words[]={a,b,z};
    E sums[3];
    for(unsigned i=0;i<32;i+=limb_) {
        V d[3];
        for(int j=0;j<3;++j) {
            d[j]=wire((words[j].value>>i)&((1u<<limb_)-1));
            if(shape_) sums[j]+=d[j]*(int64_t(1)<<i);
        }
        if(shape_ || count_)
            lookup(logic_tag(op),d,begin+(d[0].value<<limb_)+d[1].value);
    }
    if(shape_) for(int j=0;j<3;++j) eq(sums[j],words[j]);
}
void Frame::check(const Shape& s,std::span<const uint64_t> pub) const {
    if(values.size()!=s.wires+1 || triples.size()!=3*s.products ||
       pub.size()!=s.bindings.size()) throw std::runtime_error("wrong frame dimensions");
    for(size_t i=0;i<pub.size();++i)
        if(get(s.bindings[i])!=F(pub[i])) throw std::runtime_error("public input mismatch");
    for(size_t j=0;j<triples.size();j+=3)
        if(triples[j]*triples[j+1]!=triples[j+2]) throw std::runtime_error("product mismatch");
    size_t start=0;
    for(size_t i=0;i<s.ends.size();++i) {
        F v=integer(s.constants[i]);
        for(;start<s.ends[i];++start) {
            auto t=s.terms[start];
            v+=scale(get(t.id),t.scale);
        }
        if(!v.zero()) throw std::runtime_error("equation mismatch "+std::to_string(i));
    }
}
void Frame::check_hits(const Shape& s,const Tables& t) const {
    size_t i=0;
    for(const auto& q:s.queries) {
        if(q.tag>=101 || (q.enabled!=UINT32_MAX && get(q.enabled).zero())) continue;
        size_t h=hits.at(i++), start=h?t.ends.at(h-1):0;
        if(t.tags.at(h)!=q.tag || t.ends[h]-start!=q.end-q.start)
            throw std::runtime_error("table mismatch");
        for(auto j=q.start;j<q.end;++j)
            if(get(s.fields[j])!=F(t.fields[start++])) throw std::runtime_error("tuple mismatch");
    }
    if(i!=hits.size()) throw std::runtime_error("extra hits");
}
} // namespace ligero::vm::zkp::rv
