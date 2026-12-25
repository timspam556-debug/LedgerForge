#include "paired_runner.hpp"
#include <charconv>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace {
void usage() {
    std::cerr<<"usage: ledgerbench --backend paired|ledgerforge|sqlite --seed N --accounts N --funding N "
                "--warmup N --timed N --hotspot N --group-size 1|8|32|64 --output NEWDIR --revision 40hex\n";
}
template<class Char>
std::optional<std::string> ascii(std::basic_string_view<Char> value) {
    std::string result;
    for(Char c:value) {
        if(static_cast<unsigned long long>(c)>127) return std::nullopt;
        result.push_back(static_cast<char>(c));
    }
    return result;
}
std::optional<std::uint64_t> number(std::string_view text) {
    if(text.empty() || (text.size()>1&&text.front()=='0')) return std::nullopt;
    std::uint64_t result=0;
    const auto parsed=std::from_chars(text.data(),text.data()+text.size(),result);
    if(parsed.ec!=std::errc{} || parsed.ptr!=text.data()+text.size()) return std::nullopt;
    return result;
}
template<class Char>
int parse(int argc,Char** argv) {
    using namespace ledgerforge::bench::runner;
    if(argc!=21) { usage();return 2; }
    RunConfig c;
    std::map<std::string,std::string> values;
    bool output_seen=false;
    for(int i=1;i<argc;i+=2) {
        const auto key=ascii(std::basic_string_view<Char>(argv[i]));
        if(!key) { usage();return 2; }
        if(*key=="--output") {
            if(output_seen) {usage();return 2;}
            output_seen=true;c.output=std::filesystem::path(argv[i+1]);
        } else {
            const auto v=ascii(std::basic_string_view<Char>(argv[i+1]));
            if(!v || !values.emplace(*key,*v).second) {usage();return 2;}
        }
    }
    if(!output_seen || values.size()!=9) {usage();return 2;}
    const auto get=[&](const char* k){const auto it=values.find(k);return it==values.end()?std::string{}:it->second;};
    const auto b=get("--backend");
    if(b=="ledgerforge") c.backend=Backend::ledgerforge;
    else if(b=="sqlite") c.backend=Backend::sqlite;
    else if(b=="paired") c.backend=Backend::paired;
    else {usage();return 2;}
    c.revision=get("--revision");
    const auto seed=number(get("--seed")),accounts=number(get("--accounts")),funding=number(get("--funding")),
        warmup=number(get("--warmup")),timed=number(get("--timed")),hotspot=number(get("--hotspot")),
        group=number(get("--group-size"));
    if(!seed||!accounts||!funding||!warmup||!timed||!hotspot||!group||
       *accounts>512||*warmup>5000||*timed>20000||*hotspot>100||*group>64) {usage();return 2;}
    c.workload={*seed,static_cast<std::size_t>(*accounts),*funding,
        static_cast<std::size_t>(*warmup),static_cast<std::size_t>(*timed),static_cast<unsigned>(*hotspot)};
    c.group_size=static_cast<std::size_t>(*group);
    return run(c);
}
}
#ifdef _WIN32
int wmain(int argc,wchar_t** argv) {try{return parse(argc,argv);}catch(...){return 1;}}
#else
int main(int argc,char** argv) {try{return parse(argc,argv);}catch(...){return 1;}}
#endif
