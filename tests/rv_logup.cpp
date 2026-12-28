// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/protocol.hpp>
#include <chrono>
#include <fstream>
#include <iostream>

using namespace ligero::vm::zkp::rv;

static Frame frame(Shape* s,Tables& t,size_t i,bool count) {
    Frame f;
    Circuit c(s,t,f,count);
    for(unsigned j=0;j<32;++j) {
        uint32_t row=(i+j)%8;
        V x=c.wire(row%4),y=c.wire((row%4)*(row%4));
        V enabled=c.bit(j%7!=6 && (i!=4 || j<21));
        c.lookup(50+j%2,{x,y},4*(j%2)+row%4,enabled);
    }
    c.finish();
    return f;
}
static void init(Job& job,bool capture) {
    job.statement={1,5,32};
    for(unsigned t=50;t<52;++t)
        for(uint64_t i=0;i<4;++i) job.tables.append(t,std::array{i,i*i});
    auto& f=job.families.emplace_back();
    f.count=5;
    frame(&f.shape,job.tables,0,false);
    if(capture) f.capture=[&](size_t i,bool count) {
        return frame(nullptr,job.tables,i,count);
    };
}
static void reject(auto fn) {
    try { fn(); } catch(const std::exception&) { return; }
    throw std::runtime_error("invalid lookup accepted");
}
int main(int argc,char** argv) try {
    if(argc!=3) return 1;
    std::string action=argv[1],file=argv[2];
    Job job;
    init(job,action!="verify");
    Options options{256,4};
    if(action=="verify") verify(job,options,file);
    else if(action=="prove") {
        auto m=prove(job,options,file);
        double total=m.commit+m.reciprocal+m.tests+m.open;
        std::cout<<"queries="<<m.queries<<" fields="<<m.fields<<" triples="<<m.triples
                 <<" base_rows="<<m.base_rows<<" aux_rows="<<m.aux_rows
                 <<" bytes="<<m.bytes<<" seconds="<<total<<" us/slot="<<total*1e6/m.queries<<"\n";
    } else if(action=="reject") {
        auto& f=job.families[0];
        auto good=f.capture;
        for(int fault=0;fault<6;++fault) {
            f.capture=[&](size_t i,bool hist) {
                auto block=good(i,hist);
                if(i==0 && fault==0) block.values[1]=99; // unknown tuple
                if(i==1 && fault==1 && hist) block.hits.pop_back();
                return block;
            };
            testing::Hooks hooks{1};
            if(fault>=2) hooks.change_aux=[&](size_t,size_t b,std::span<F> aux) {
                // Corrupt either lookup trial on a live or disabled query.
                if(!b) aux[256+(fault<4?0:6*lookup_repetitions)+(fault%2)]+=1;
            };
            testing::prove(job,options,file,hooks);
            reject([&]{ verify(job,options,file); });
        }
        f.capture=good;
        prove(job,options,file);
        verify(job,options,file);
        std::ifstream in(file,std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)),{});
        auto invalid=[&](std::vector<char> data) {
            std::ofstream(file,std::ios::binary).write(data.data(),data.size());
            reject([&]{verify(job,options,file);});
        };
        constexpr size_t row_bytes=4*256*sizeof(F);
        static_assert(test_rows==6 && sizeof(F)==8);
        for(size_t row=0;row<test_rows;++row) {
            auto bad=bytes;
            bad.at(80+row*row_bytes)^=1;
            invalid(bad);
        }
        for(size_t pos:std::array<size_t,7>{0,8,16,48,80+test_rows*row_bytes,
                                            bytes.size()-1,bytes.size()-test_rows*192*sizeof(F)-1}) {
            auto bad=bytes; bad.at(pos)^=1; invalid(bad);
        }
        auto bad=bytes;
        std::fill_n(bad.begin()+80,sizeof(F),char(255)); invalid(bad);
        bytes.push_back(0); invalid(bytes);
        bytes.resize(bytes.size()-2); invalid(bytes);
    } else return 1;
    return 0;
} catch(const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
