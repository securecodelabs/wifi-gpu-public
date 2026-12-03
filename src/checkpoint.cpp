#include "checkpoint.hpp"
#include <algorithm>
#include <sstream>
#include <stdexcept>
namespace wifi {
std::string checkpoint_text(const std::string& identity,const Cursor& c,const Matches& matches) {
    std::string text="WIFI-GPU-CHECKPOINT\t2\njob\t"+identity+
        "\ninitial\t"+std::to_string(c.initial)+"\nnext\t"+std::to_string(c.next)+
        "\ntested\t"+std::to_string(c.tested)+"\n";
    for(const auto& m:matches) text+="match\t"+m.first+"\t"+hex_bytes(m.second)+"\n";
    return text+"sha256\t"+hex_bytes(digest(Algorithm::Sha256,bytes(text)))+"\n";
}
namespace {
std::string field(std::istream& in,const std::string& name) {
    std::string line;
    if(!std::getline(in,line) || line.rfind(name+"\t",0)!=0)
        throw std::invalid_argument("Checkpoint missing "+name);
    return line.substr(name.size()+1);
}
void read_match(const std::string& line,Matches& matches,const std::vector<Record>& records) {
    if(line.rfind("match\t",0)!=0 || line.size()<72 || line[70]!='\t')
        throw std::invalid_argument("Malformed checkpoint match");
    auto id=line.substr(6,64); auto password=unhex(line.substr(71));
    if(password.size()<8 || password.size()>63 || !matches.emplace(id,password).second)
        throw std::invalid_argument("Invalid/duplicate checkpoint match");
    auto record=std::find_if(records.begin(),records.end(),[&](const Record& r){return r.id==id;});
    if(record==records.end() || !record->verify(reference(password,record->ssid,4096)))
        throw std::invalid_argument("Checkpoint match failed independent password verification");
}
}
Cursor read_checkpoint(const std::string& value,const std::string& identity,Matches& matches,const std::vector<Record>& records) {
    const auto marker=value.rfind("sha256\t");
    if(marker==std::string::npos || value.substr(marker+7)!=hex_bytes(digest(Algorithm::Sha256,bytes(value.substr(0,marker))))+"\n")
        throw std::invalid_argument("Checkpoint checksum failed");
    std::istringstream in(value.substr(0,marker)); std::string line;
    if(!std::getline(in,line) || line!="WIFI-GPU-CHECKPOINT\t2") throw std::invalid_argument("Unsupported checkpoint format; v2 required");
    if(field(in,"job")!=identity) throw std::invalid_argument("Checkpoint inputs/settings differ");
    Cursor c;
    c.initial=unsigned_number(field(in,"initial")); c.next=unsigned_number(field(in,"next"));
    c.tested=unsigned_number(field(in,"tested"));
    if(c.next<c.initial || c.tested>c.next-c.initial) throw std::invalid_argument("Invalid checkpoint counters");
    while(std::getline(in,line)) read_match(line,matches,records);
    return c;
}
}
