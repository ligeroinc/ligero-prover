// SPDX-License-Identifier: Apache-2.0
#include <zkp/rv/protocol.hpp>
#include <zkp/rv/trace.hpp>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>

using namespace ligero::vm::zkp::rv;
using Clock=std::chrono::steady_clock;
static double since(Clock::time_point t) {
    return std::chrono::duration<double>(Clock::now()-t).count();
}
static uint32_t number(std::string_view text) {
    uint32_t v{};
    auto [ptr,err]=std::from_chars(text.data(),text.data()+text.size(),v);
    if(err!=std::errc{} || ptr!=text.data()+text.size())
        throw std::invalid_argument("expected unsigned decimal");
    return v;
}
static std::vector<Run> read_runs(const std::string& path) {
    std::ifstream in(path);
    if(!in) throw std::runtime_error("cannot open public I/O file");
    std::vector<Run> result;
    std::string input,output;
    while(in>>input) {
        if(!(in>>output) || result.size()>=100000)
            throw std::invalid_argument("bad run list");
        result.push_back({number(input),number(output)});
    }
    if(!in.eof() || result.empty()) throw std::invalid_argument("missing public I/O");
    return result;
}

int main(int argc,char** argv) try {
    auto start=Clock::now();
    if(argc<2 || std::string_view(argv[1])=="--help") {
        std::cout<<"riscv_batch fixture|trace|describe|prove|verify --elf guest.elf --io runs.txt "
            "--steps N [--runs 1] [--block 256] [--packing 8192] [--limb 8] [--range-limb 8|13] "
            "[--workers 8] [--backend cpu|webgpu] [--ntt MODE] [--proof guest.rv]\n"
            "MODE is base, shared512, radix4, radix8 or r{2,4,8,16}-t{256,512,1024,2048}.\n"
            "Native WebGPU defaults to r8-t2048 at packing >= 2048, radix4 at 512 or 1024, and base at 256.\n";
        return argc<2;
    }
    std::string action=argv[1];
    std::map<std::string,std::string> args;
    for(int i=2;i<argc;i+=2)
        if(i+1>=argc || !args.emplace(argv[i],argv[i+1]).second)
            throw std::invalid_argument("missing value or duplicate argument");
    auto take=[&](std::string key,std::string fallback="") {
        auto item=args.extract(key);
        if(item) return item.mapped();
        if(fallback.empty()) throw std::invalid_argument("missing "+key);
        return fallback;
    };
    auto elf=take("--elf"),io=take("--io");
    auto steps=number(take("--steps"));
    if(elf==io || !steps || steps>UINT32_MAX/4) throw std::invalid_argument("invalid files or steps");
    if(action=="fixture") {
        auto count=number(take("--runs","1"));
        if(!args.empty() || !count || count>100000) throw std::invalid_argument("bad fixture options");
        auto program=loop_elf(steps);
        std::ofstream guest(elf,std::ios::binary),runs(io);
        guest.exceptions(std::ios::failbit|std::ios::badbit);
        runs.exceptions(std::ios::failbit|std::ios::badbit);
        guest.write(reinterpret_cast<const char*>(program.data()),program.size());
        for(uint32_t i=0;i<count;++i) {
            uint32_t input=17+0x85ebca6bu*i;
            runs<<input<<' '<<loop_output(steps,input)<<'\n';
        }
        guest.close(); runs.close();
        return 0;
    }
    auto block=number(take("--block","256")),limb=number(take("--limb","8"));
    auto range_limb=number(take("--range-limb","8"));
    auto backend=take("--backend","cpu");
    Options opt{number(take("--packing","8192")),number(take("--workers","8")),backend=="webgpu"};
    if(!opt.gpu && args.contains("--ntt"))
        throw std::invalid_argument("--ntt requires prove --backend webgpu");
    auto ntt=take("--ntt",default_ntt_name(opt.k));
    opt.ntt=parse_ntt(ntt);
    if(opt.gpu && opt.ntt.tile>opt.k)
        throw std::invalid_argument("NTT tile exceeds packing");
    auto path=take("--proof","guest.rv");
    if(!args.empty() || path==elf || path==io || (backend!="cpu" && !opt.gpu) ||
       (action!="prove" && opt.gpu) || !opt.workers || opt.workers>8)
        throw std::invalid_argument("invalid command options");
    auto program=load_elf(elf);
    auto runs=read_runs(io);
    Trace trace(program,runs,steps,block,limb,range_limb);
    auto& job=trace.job;
    auto m=describe(job,opt.k);
    auto pre=since(start);
    std::cout<<std::setprecision(9)<<"action="<<action<<" runs="<<runs.size()<<" steps="<<steps
             <<" slots="<<job.families[0].count*block<<" block="<<block<<" limb="<<limb;
    if(range_limb!=8) std::cout<<" range_limb="<<range_limb;
    std::cout<<" field=goldilocks test_repetitions="<<test_repetitions<<" lookup_repetitions="<<lookup_repetitions
             <<" packing="<<opt.k<<" workers="<<opt.workers<<" backend="<<backend
             <<" preprocess="<<pre<<" checkpoint_bytes="<<trace.checkpoint_bytes()
             <<" template_bytes="<<m.template_bytes<<" queries="<<m.queries
             <<" fields="<<m.fields<<" triples="<<m.triples<<" equations="<<m.equations
             <<" base_rows="<<m.base_rows<<" aux_rows="<<m.aux_rows
             <<" fixed_bytes="<<m.bytes<<std::flush;
    if(action=="describe") {
        std::cout<<" tables="<<job.tables.size();
        for(size_t i=0;i<2;++i) {
            const auto& s=job.families[i].shape;
            std::cout<<" wires"<<i<<"="<<s.wires<<" products"<<i<<"="<<s.products
                     <<" lookups"<<i<<"="<<s.queries.size();
        }
        std::cout<<'\n';
        return 0;
    }
    if(action=="prove" || action=="trace") {
        auto time=Clock::now();
        trace.prepare(opt.workers);
        std::cout<<" retired="<<trace.retired<<" emulate="<<since(time)<<std::flush;
        if(action=="trace") { std::cout<<'\n'; return 0; }
        m=prove(job,opt,path);
        std::cout<<" window="<<m.window<<" commit="<<m.commit<<" reciprocal="<<m.reciprocal
                 <<" tests="<<m.tests<<" open="<<m.open<<" bytes="<<m.bytes<<std::flush;
        if(opt.gpu) std::cout<<" ntt="<<ntt<<" ntt_dispatches="<<m.ntt_dispatches
                              <<" opening_prefix="<<m.opening_prefix<<std::flush;
        if(opt.gpu) std::cout<<" controller="<<m.controller_json();
        if(opt.gpu) std::cerr<<"WebGPU "<<m.adapter<<'\n';
    } else if(action!="verify") throw std::invalid_argument("unknown action");
    auto time=Clock::now();
    verify(job,opt,path);
    auto check=since(time),total=since(start);
    std::cout<<" verify="<<check<<" total="<<total;
    if(action=="prove") std::cout<<" ips="<<trace.retired/total;
    std::cout<<" verified=1\n";
} catch(const std::exception& e) {
    std::cerr<<"\nerror: "<<e.what()<<'\n';
    return 1;
}
