#pragma once
#include "candidates.hpp"
#include <set>

namespace wifi {
inline const char* backend_id(Backend backend) {
    return backend==Backend::Hip?"hip":backend==Backend::Vulkan?"vulkan":"opencl";
}
struct Config {
    std::string command,mode,hashes,output,session,kernel;
    Backend backend=default_backend();
    CandidateConfig candidates;
    bool cpu=false,overwrite=false,resume=false,allow_software=false,progress_json=false;
    bool batch_explicit=false;
    std::size_t device=0,batch=1024,group=64,preview_count=10;
    unsigned chunk=256,status_every=1,threads=0;
    std::optional<unsigned> corrections;
    std::uint64_t skip=0,limit=0,runtime=0;
};
Config parse_recovery(int argc,char** argv);
std::uint64_t duration_seconds(const std::string& value);
std::string execution_json(const Config& config);
}
