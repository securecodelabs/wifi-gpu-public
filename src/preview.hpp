#pragma once
#include "recovery_config.hpp"
#include "hc22000.hpp"
namespace wifi {
std::string capabilities_json();
std::string inspection_json(const std::vector<Record>& records,std::size_t duplicates);
std::string preview_json(const Config& config,const Candidates::Scan& scan);
}
