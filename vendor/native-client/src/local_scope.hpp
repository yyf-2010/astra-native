#pragma once
#include "login_fixture.hpp"
#include <string_view>
namespace mc {
inline bool valid_local_scope(std::string_view host,uint32_t port,uint32_t seconds,std::string_view name,std::string_view uuid) {
    if(host!="127.0.0.1" || port<1024 || port>65535 || port==25565 || seconds<120 || seconds>180 || name.empty() || name.size()>16 || uuid.size()!=36)return false;
    for(char c:name)if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'))return false;
    for(size_t i=0;i<uuid.size();++i){if(i==8||i==13||i==18||i==23){if(uuid[i]!='-')return false;}else if(!((uuid[i]>='0'&&uuid[i]<='9')||(uuid[i]>='a'&&uuid[i]<='f')))return false;}
    return uuid[14]=='3' && (uuid[19]=='8'||uuid[19]=='9'||uuid[19]=='a'||uuid[19]=='b');
}
struct LocalOfflineAuth final:Authentication {
    std::string_view name,uuid;
    LocalOfflineAuth(std::string_view n,std::string_view u):name(n),uuid(u){}
    AuthMode mode() const override{return AuthMode::local_offline;}
    bool identity(FixtureIdentity& out) const override {
        if(!valid_local_scope("127.0.0.1",25941,130,name,uuid))return false;
        auto hex=[](char c){return c<='9'?c-'0':c-'a'+10;};size_t i=0;
        for(size_t j=0;j<uuid.size();){if(uuid[j]=='-'){++j;continue;}out.uuid[i++]=static_cast<uint8_t>((hex(uuid[j])<<4)|hex(uuid[j+1]));j+=2;}
        out.username=name;return i==16;
    }
};
}
