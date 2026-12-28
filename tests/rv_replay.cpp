// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/protocol.hpp>
#include <zkp/rv/trace.hpp>
#include <fstream>
#include <iostream>
using namespace ligero::vm::zkp::rv;

static void check(bool ok,const char* msg) {
    if(!ok) throw std::runtime_error(msg);
}
static std::vector<char> file(const std::string& path) {
    std::ifstream input(path,std::ios::binary);
    if(!input) throw std::runtime_error("missing proof");
    return {(std::istreambuf_iterator<char>(input)),{}};
}

int main(int argc,char** argv) try {
    if(argc!=3) throw std::runtime_error("expected action and file");
    std::string action=argv[1],path=argv[2];
    const auto program=parse_elf(loop_elf(35));
    std::vector<Run> runs;
    for(uint32_t input:{1u,0xfffffffdu,29u}) runs.push_back({input,loop_output(35,input)});
    Trace trace(program,runs,39,8,4);
    static_assert(Options{256,8,true}.ntt==NttVariant::base);
    static_assert(Options{512,8,true}.ntt==NttVariant::radix4);
    static_assert(Options{1024,8,true}.ntt==NttVariant::radix4);
    static_assert(Options{2048,8,true}.ntt==NttVariant{8,2048});
    static_assert(Options{131072,8,true}.ntt==NttVariant{8,2048});
    static_assert(parse_ntt("r2-t256")==NttVariant::base);
    static_assert(parse_ntt("r2-t512")==NttVariant::shared512);
    static_assert(parse_ntt("r4-t512")==NttVariant::radix4);
    static_assert(parse_ntt("r8-t512")==NttVariant::radix8);
    for(auto bad : {"r3-t512","r4-t128","r4-t512x","r32-t2048"}) {
        try {
            parse_ntt(bad);
            throw std::runtime_error("accepted invalid NTT mode");
        } catch(const std::invalid_argument&) {}
    }
    Options cpu{1024,8};
    if(action=="verify") {
        verify(trace.job,cpu,path);
        return 0;
    }
    testing::Hooks same{1729};
    trace.prepare(1);
    check(trace.retired==105 && trace.job.families[0].count==15,"bad trace");
    testing::prove(trace.job,{1024,1},path,same);
    auto reference=file(path);
    trace.prepare(8);
    auto stats=testing::prove(trace.job,cpu,path,same);
    check(stats.window<15 && file(path)==reference,"parallel replay mismatch");
    if(action=="webgpu") {
        for(auto mode : {NttVariant::base, NttVariant::shared512, NttVariant::radix4,
                         NttVariant::radix8, parse_ntt("r8-t256"), parse_ntt("r16-t1024")}) {
            auto device=testing::prove(trace.job,{1024,8,true,mode},path,same);
            std::cout<<device.adapter<<" dispatches="<<device.ntt_dispatches<<"\n";
            check(!device.adapter.empty() && file(path)==reference,"CPU/Metal proof mismatch");
        }
        const auto wide=path+".wide";
        testing::prove(trace.job,{8192,8},wide,same);
        auto wide_reference=file(wide);
        testing::prove(trace.job,{8192,8,true},wide,same);
        check(file(wide)==wide_reference,"default native NTT proof mismatch");
        testing::prove(trace.job,{8192,8,true,parse_ntt("r16-t2048")},wide,same);
        check(file(wide)==wide_reference,"wide CPU/Metal proof mismatch");
    } else check(action=="cpu","unexpected backend");
    verify(trace.job,cpu,path);
    std::cout<<"identical "<<stats.bytes<<" bytes, 15 blocks, window "<<stats.window<<"\n";
    prove(trace.job,cpu,path+".fresh");
    check(file(path+".fresh")!=reference,"repeated proof randomness");
    verify(trace.job,cpu,path+".fresh");
} catch(const std::exception& e) {
    std::cerr<<e.what()<<"\n";
    return 1;
}
