#include "preview.hpp"
#include <algorithm>
#include <stdexcept>
namespace wifi {
std::string capabilities_json() {
    std::string backends="[\"cpu\",\"opencl\",\"vulkan\"";
#ifdef WIFI_GPU_ENABLE_HIP
    backends+=",\"hip\"";
#endif
    return "{\"schema\":2,\"version\":"+json_string(WIFI_GPU_VERSION)+
        ",\"backends\":"+backends+"],\"default_backend\":"+json_string(backend_id(default_backend()))+
        ",\"modes\":[\"wordlist\",\"mask\",\"append\",\"prepend\"],\"checkpoint_schema\":2,"
        "\"mask_file_format\":\"plain\",\"mask_repetition\":true,\"custom_charsets\":4,\"minimum_password_bytes\":8,"
        "\"maximum_password_bytes\":63,\"maximum_wordlists\":32,\"maximum_mask_files\":32,"
        "\"cpu_threads_max\":64,\"cpu_batch_max\":4096,\"gpu_batch_max\":262144,"
        "\"workgroup_max\":256,\"pbkdf2_chunk_max\":1024,\"hip_pbkdf2_chunk_max\":256}";
}
std::string inspection_json(const std::vector<Record>& records,std::size_t duplicates) {
    std::string out="{\"schema\":2,\"record_count\":"+std::to_string(records.size())+
        ",\"duplicates\":"+std::to_string(duplicates)+",\"records\":[";
    bool first=true;
    for(const auto& r:records) {
        if(!first) out+=',';
        first=false;
        out+="{\"id\":"+json_string(r.id)+",\"line\":"+std::to_string(r.line)+
            ",\"type\":"+std::to_string(r.type)+",\"key_version\":"+std::to_string(r.key_version)+
            ",\"ssid_hex\":"+json_string(hex_bytes(r.ssid))+",\"bssid\":"+json_string(hex_bytes(r.ap))+
            ",\"nonce_variants\":"+std::to_string(r.contexts.size())+"}";
    }
    return out+"]}";
}
std::string preview_json(const Config& c,const Candidates::Scan& scan) {
    Candidates candidates(c.candidates,scan);
    candidates.seek(c.skip);
    const auto raw=candidates.keyspace(),valid=candidates.valid_total();
    std::string out="{\"schema\":2,\"mode\":"+json_string(c.mode)+
        ",\"raw_candidates\":"+json_string(std::to_string(raw))+
        ",\"valid_candidates\":"+json_string(std::to_string(valid))+
        ",\"candidate_offset\":"+json_string(std::to_string(c.skip))+
        ",\"search_candidates\":"+json_string(std::to_string(valid-candidates.valid_position()))+
        ",\"execution\":"+execution_json(c)+",\"mask_ranges\":[";
    bool first=true;
    for(const auto& range:candidates.mask_ranges()) {
        if(!first) out+=',';
        first=false;
        out+="{\"minimum\":"+std::to_string(range.minimum)+",\"maximum\":"+std::to_string(range.maximum)+"}";
    }
    out+="],\"samples\":[";
    Bytes password;
    std::size_t samples=0;
    // Sample generation is bounded by raw work as well as requested sample count.
    auto remaining=std::min<std::uint64_t>(raw-c.skip,c.limit?c.limit:10000);
    remaining=std::min<std::uint64_t>(remaining,10000);
    while(samples<c.preview_count && remaining-- && candidates.next(password)) {
        if(password.size()<8 || password.size()>63) continue;
        if(samples++) out+=',';
        out+="{\"position\":"+json_string(std::to_string(candidates.position()-1))+
            ",\"hex\":"+json_string(hex_bytes(password))+",\"text\":"+json_string(display(password))+"}";
    }
    return out+"]}";
}
}
