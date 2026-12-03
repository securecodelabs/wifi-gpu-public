#include "recovery_config.hpp"
#include "hc22000.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <thread>

namespace wifi {
std::uint64_t duration_seconds(const std::string& value) {
    if(value.empty()) throw std::invalid_argument("Empty duration");
    auto digits=value;
    std::uint64_t scale=1;
    const auto suffix=value.back();
    if(suffix=='s' || suffix=='m' || suffix=='h') {
        digits.pop_back(); scale=suffix=='h'?3600:(suffix=='m'?60:1);
    }
    auto n=unsigned_number(digits);
    // steady_clock uses signed nanoseconds on supported targets. Leave ample room for now + duration.
    constexpr std::uint64_t max_seconds=100ULL*366*24*3600;
    if(n>max_seconds/scale) throw std::invalid_argument("Duration exceeds supported 100-year limit");
    return n*scale;
}
namespace {
using Used=std::set<std::string,std::less<>>;
std::uint64_t number(const std::string& value,std::uint64_t minimum,std::uint64_t maximum) {
    auto n=unsigned_number(value);
    if(n<minimum || n>maximum) throw std::invalid_argument("Numeric option outside supported range");
    return n;
}
bool flag(Config& c,const std::string& key) {
    if(key=="--allow-software-vulkan") c.allow_software=true;
    else if(key=="--progress-json") c.progress_json=true;
    else if(key=="--overwrite") c.overwrite=true;
    else if(key=="--increment") c.candidates.increment=true;
    else if(key=="--json" && c.command!="recover") { /* Preview and inspect always emit JSON. */ }
    else return false;
    return true;
}
bool source(Config& c,const std::string& key,const std::string& value) {
    if(key=="--hashes") c.hashes=value;
    else if(key=="--mode") c.mode=value;
    else if(key=="--wordlist") c.candidates.wordlists.push_back(value);
    else if(key=="--mask") {
        c.candidates.sources.push_back({false,value});
    } else if(key=="--mask-file") {
        c.candidates.sources.push_back({true,value});
    } else if(key=="--wordlist-format") {
        if(value!="text" && value!="hex") throw std::invalid_argument("Wordlist format must be text or hex");
        c.candidates.hexadecimal=value=="hex";
    } else if(key=="--increment-min") c.candidates.increment_min=number(value,0,63);
    else if(key=="--increment-max") c.candidates.increment_max=number(value,0,63);
    else if(key.size()==10 && key.rfind("--charset",0)==0 && key.back()>='1' && key.back()<='4')
        c.candidates.custom[static_cast<unsigned>(key.back()-'1')]=value;
    else return false;
    return true;
}
bool files(Config& c,const std::string& key,const std::string& value) {
    if(key=="--results-file") c.output=value;
    else if(key=="--checkpoint-file") c.session=value;
    else if(key=="--resume-from") { c.session=value; c.resume=true; }
    else if(key=="--kernel-file") c.kernel=value;
    else if(key=="--candidate-offset") c.skip=unsigned_number(value);
    else if(key=="--candidate-limit") c.limit=unsigned_number(value);
    else if(key=="--time-limit") c.runtime=duration_seconds(value);
    else if(key=="--preview-count") c.preview_count=number(value,0,100);
    else return false;
    return true;
}
void execution(Config& c,const std::string& key,const std::string& value) {
    if(key=="--backend") {
        c.cpu=value=="cpu"; if(!c.cpu) c.backend=parse_backend(value);
    } else if(key=="--device-index") c.device=number(value,0,std::numeric_limits<std::size_t>::max());
    else if(key=="--cpu-threads") c.threads=static_cast<unsigned>(number(value,1,64));
    else if(key=="--batch-size") c.batch=number(value,1,gpu_batch_limit(Backend::OpenCl));
    else if(key=="--workgroup-size") c.group=number(value,1,256);
    else if(key=="--pbkdf2-chunk-size") c.chunk=static_cast<unsigned>(number(value,1,1024)); // CLI flag, not a credential. gitleaks:allow
    else if(key=="--nonce-error-corrections") c.corrections=static_cast<unsigned>(number(value,0,1024));
    else if(key=="--progress-interval") c.status_every=static_cast<unsigned>(number(std::to_string(duration_seconds(value)),1,3600));
    else throw std::invalid_argument("Unknown option: "+key);
}
void validate_inspect(const Used& used) {
    for(const auto& key:used)
        if(key!="--hashes" && key!="--nonce-error-corrections" && key!="--json")
            throw std::invalid_argument("Unsupported inspect option: "+key);
}
void validate_mode(Config& c,const Used& used) {
    if(c.command=="inspect") { validate_inspect(used); return; }
    const bool words=!c.candidates.wordlists.empty(),masks=!c.candidates.sources.empty();
    if(c.mode=="mask") { if(words || !masks) throw std::invalid_argument("mask mode requires masks only"); }
    else if(c.mode=="wordlist") { if(!words || masks) throw std::invalid_argument("wordlist mode requires wordlists only"); }
    else if(c.mode=="append" || c.mode=="prepend") {
        if(!words || !masks) throw std::invalid_argument("Hybrid mode requires wordlists and masks");
        c.candidates.hybrid=c.mode;
    } else throw std::invalid_argument("--mode must be wordlist, mask, append or prepend");
    if(used.count("--wordlist-format") && !words) throw std::invalid_argument("Wordlist format requires a wordlist");
    if(!masks) {
        for(const auto& value:c.candidates.custom)
            if(!value.empty()) throw std::invalid_argument("Custom charsets require a mask");
    }
}
void validate_execution(Config& c,const Used& used) {
    if(c.cpu) {
        for(const auto* key:{"--device-index","--kernel-file","--workgroup-size","--pbkdf2-chunk-size","--allow-software-vulkan"})
            if(used.count(key)) throw std::invalid_argument(std::string(key)+" is unavailable for CPU");
        if(!c.threads) c.threads=std::clamp(std::thread::hardware_concurrency(),1U,64U);
    } else if(used.count("--cpu-threads")) throw std::invalid_argument("--cpu-threads requires --backend cpu");
    if(c.allow_software && c.backend!=Backend::Vulkan) throw std::invalid_argument("Software Vulkan requires Vulkan backend");
    if(c.chunk>gpu_chunk_limit(c.backend)) throw std::invalid_argument("PBKDF2 chunk exceeds backend limit");
    c.batch_explicit=used.count("--batch-size")!=0;
    if(!c.batch_explicit && !c.cpu && c.backend==Backend::Hip) c.batch=262144;
    if(c.batch>(c.cpu?4096:gpu_batch_limit(c.backend))) throw std::invalid_argument("Batch size exceeds backend limit");
}
void validate_command(const Config& c,const Used& used) {
    if(c.command!="preview" && c.hashes.empty()) throw std::invalid_argument("--hashes FILE is required");
    if(c.command=="preview" && (!c.output.empty() || !c.session.empty() || c.overwrite || c.progress_json))
        throw std::invalid_argument("Preview cannot write recovery artifacts or progress events");
    if(c.command!="preview" && used.count("--preview-count")) throw std::invalid_argument("--preview-count is only for preview");
    if(used.count("--resume-from") && used.count("--checkpoint-file")) throw std::invalid_argument("Choose --resume-from or --checkpoint-file");
    if(c.resume && (used.count("--candidate-offset") || c.overwrite)) throw std::invalid_argument("Resume cannot change the initial offset or overwrite inputs");
}
}
Config parse_recovery(int argc,char** argv) {
    Config c; c.command=argv[1]; Used used;
    const Used multi={"--wordlist","--mask","--mask-file"};
    for(int i=2;i<argc;) {
        std::string key=argv[i++];
        const auto inserted=used.insert(key).second;
        if(!multi.count(key) && !inserted) throw std::invalid_argument("Duplicate option: "+key);
        if(flag(c,key)) continue;
        if(i>=argc) throw std::invalid_argument("Missing value for "+key);
        std::string value=argv[i++];
        if(value.empty()) throw std::invalid_argument("Empty value for "+key);
        if(!source(c,key,value) && !files(c,key,value)) execution(c,key,value);
    }
    validate_mode(c,used); validate_execution(c,used); validate_command(c,used);
    return c;
}
std::string execution_json(const Config& c) {
    return "{\"backend\":"+json_string(c.cpu?"cpu":backend_id(c.backend))+
        ",\"device_index\":"+(c.cpu?"null":std::to_string(c.device))+
        ",\"cpu_threads\":"+(c.cpu?std::to_string(c.threads):"null")+
        ",\"batch_size\":"+std::to_string(c.batch)+
        ",\"workgroup_size\":"+(c.cpu?"null":std::to_string(c.group))+
        ",\"pbkdf2_chunk_size\":"+(c.cpu?"null":std::to_string(c.chunk))+
        ",\"progress_interval_seconds\":"+std::to_string(c.status_every)+
        ",\"time_limit_seconds\":"+json_string(std::to_string(c.runtime))+
        ",\"candidate_limit\":"+json_string(std::to_string(c.limit))+
        ",\"allow_software_vulkan\":"+(c.allow_software?"true":"false")+"}";
}
}
