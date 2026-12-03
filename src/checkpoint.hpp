#pragma once
#include "hc22000.hpp"
#include <map>
namespace wifi {
using Matches=std::map<std::string,Bytes,std::less<>>;
struct Cursor { std::uint64_t initial=0,next=0,tested=0; };
std::string checkpoint_text(const std::string& identity,const Cursor& cursor,const Matches& matches);
Cursor read_checkpoint(const std::string& text,const std::string& identity,Matches& matches,const std::vector<Record>& records);
}
