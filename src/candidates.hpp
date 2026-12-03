#pragma once
#include "files.hpp"
#include <array>
#include <limits>
#include <optional>
namespace wifi {
struct Mask {
    std::vector<Bytes> positions;
    std::uint64_t size=1;
    Bytes at(std::uint64_t index) const;
};
Mask compile_mask(const std::string& text,const std::array<std::string,4>& custom);
struct CandidateConfig {
    struct MaskSource { bool file; std::string value; };
    std::vector<std::string> wordlists;
    std::vector<MaskSource> sources;
    std::array<std::string,4> custom{};
    bool hexadecimal=false;
    bool increment=false;
    std::optional<std::size_t> increment_min,increment_max;
    std::string hybrid="append";
};
struct MaskRange { std::size_t minimum=0,maximum=0; };
class Candidates {
public:
    // Bytes hashed and counted across all wordlists, excluding masks, hash
    // records and subsequent resume seeking. Called at start/end and at most
    // once a second between them; elapsed time is monotonic scan time.
    using Scan = std::function<void(std::uint64_t,std::uint64_t,double)>;
    explicit Candidates(const CandidateConfig& config,const Scan& scan={});
    ~Candidates();
    bool next(Bytes& password);
    void seek(std::uint64_t index);
    std::uint64_t position() const;
    std::string identity() const;
    std::uint64_t keyspace() const;
    std::uint64_t valid_total() const;
    std::uint64_t valid_position() const;
    std::vector<MaskRange> mask_ranges() const;
    std::vector<std::filesystem::path> input_paths() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
