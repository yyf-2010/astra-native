#include "discovery.hpp"
#include "wire.hpp"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "esp_netif.h"
#include "esp_random.h"
#include "lwip/sockets.h"
#else
#include <cstdio>
#include <cstdlib>
#endif
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

namespace mc {
namespace {
using discovery_detail::DnsPlatform;
using Error=const char*; // nullptr means success. Never expose untrusted text in errors.
constexpr uint16_t default_port=25565;
constexpr uint16_t type_a=1, type_ns=2, type_cname=5, type_soa=6, type_ptr=12,
                   type_mx=15, type_aaaa=28, type_srv=33, type_opt=41;
constexpr size_t max_name=253, max_packet=8192, max_answers=128, max_services=32;
constexpr size_t max_servers=3;
constexpr uint64_t dns_ms=10000, udp_ms=1500, tcp_dns_ms=2500, status_ms=8000;
constexpr std::string_view prefix="_minecraft._tcp.";

uint16_t load16(const uint8_t* p) { return static_cast<uint16_t>((p[0]<<8)|p[1]); }
void store16(uint8_t* p, uint16_t n) {
    p[0]=static_cast<uint8_t>(n>>8);
    p[1]=static_cast<uint8_t>(n);
}
char lower(char c) { return c>='A' && c<='Z' ? static_cast<char>(c+('a'-'A')) : c; }
bool host_label(char c) {
    return (c>='a' && c<='z') || (c>='0' && c<='9') || c=='-';
}
bool valid_domain(std::string_view s) {
    if(s.empty() || s.size()>max_name) return false;
    size_t width=0;
    char last=0;
    for(char ch:s) {
        if(ch=='.') {
            if(!width || last=='-') return false;
            width=0;
        } else if(!host_label(lower(ch)) || (!width && ch=='-') || ++width>63) {
            return false;
        }
        last=ch;
    }
    return width && last!='-';
}

struct Name { char text[max_name+1]{}; };

// lwIP accepts more input than the desktop inet_pton, including abbreviated
// IPv4 and partial IPv6 strings. Keep the literal syntax identical on both.
bool ipv4_literal(const char* s) {
    in_addr ip{};
    char canonical[INET_ADDRSTRLEN];
    return inet_pton(AF_INET,s,&ip)==1 && inet_ntop(AF_INET,&ip,canonical,sizeof(canonical)) &&
           !std::strcmp(s,canonical);
}
bool ipv6_literal(std::string_view s) {
    if(s.size()>=INET6_ADDRSTRLEN || s.find_first_not_of("0123456789abcdef:.")!=s.npos ||
       (s.front()==':' && s.substr(0,2)!="::") ||
       (s.back()==':' && (s.size()<2 || s[s.size()-2]!=':'))) return false;
    const size_t gap=s.find("::");
    if(gap!=s.npos && s.find("::",gap+1)!=s.npos) return false;
    size_t groups=0;
    for(size_t i=0;i<s.size();) {
        const size_t end=std::min(s.find(':',i),s.size());
        if(end!=i) {
            if(s.substr(i,end-i).find('.')!=s.npos) {
                if(end!=s.size() || !ipv4_literal(s.data()+i)) return false;
                groups+=2;
            } else {
                if(end-i>4) return false;
                ++groups;
            }
        }
        i=end+1;
    }
    if(gap==s.npos ? groups!=8 : groups>=8) return false;
    in6_addr ip{};
    return inet_pton(AF_INET6,s.data(),&ip)==1;
}
bool parse_host(const char* host, Name& name, bool& numeric) {
    if(!host || !*host) return false;
    size_t n=strnlen(host,sizeof(name.text)+1);
    if(n>max_name+1) return false;
    if(host[n-1]=='.') --n;
    if(!n || n>max_name) return false;
    for(size_t i=0;i<n;++i) name.text[i]=lower(host[i]);
    name.text[n]=0;
    std::string_view s(name.text,n);
    numeric=false;
    if(s.find(':')!=s.npos) {
        numeric=host[n]==0 && ipv6_literal(s);
        return numeric;
    }
    if(!valid_domain(s)) return false;
    if(s.find_first_not_of("0123456789.")==s.npos) {
        numeric=ipv4_literal(name.text);
        return numeric;
    }
    return true;
}

class SystemDns final: public DnsPlatform {
public:
    uint32_t random32() override {
#ifdef ESP_PLATFORM
        return esp_random();
#else
        return arc4random();
#endif
    }
    SystemResult open_udp(bool ipv6) override {
        const int fd=::socket(ipv6?AF_INET6:AF_INET,SOCK_DGRAM,0);
        if(fd<0) return {-1,errno};
        const int flags=fcntl(fd,F_GETFL,0);
        if(flags<0 || fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0) {
            const int e=errno;
            ::close(fd);
            return {-1,e};
        }
        return {fd,0};
    }
    size_t nameservers(TcpEndpoint* out, size_t capacity) override {
        size_t count=0;
        auto add=[&](const char* ip) {
            if(!ip || count>=capacity) return;
            TcpEndpoint server{ip,53};
            if(!valid_numeric_endpoint(server)) return;
            for(size_t i=0;i<count;++i) if(out[i].address==ip) return;
            out[count++]=std::move(server);
        };
#ifdef ESP_PLATFORM
        auto* net=esp_netif_get_default_netif();
        if(!net) return 0;
        for(int i=0;i<ESP_NETIF_DNS_MAX && i<CONFIG_LWIP_DNS_MAX_SERVERS;++i) {
            esp_netif_dns_info_t dns{};
            if(esp_netif_get_dns_info(net,static_cast<esp_netif_dns_type_t>(i),&dns)!=ESP_OK)
                continue;
            char ip[INET6_ADDRSTRLEN];
            if(dns.ip.type==ESP_IPADDR_TYPE_V4 && dns.ip.u_addr.ip4.addr) {
                add(inet_ntop(AF_INET,&dns.ip.u_addr.ip4.addr,ip,sizeof(ip)));
            } else if(dns.ip.type==ESP_IPADDR_TYPE_V6) {
                const auto& v6=dns.ip.u_addr.ip6;
                if(!v6.zone && (v6.addr[0]|v6.addr[1]|v6.addr[2]|v6.addr[3]))
                    add(inet_ntop(AF_INET6,v6.addr,ip,sizeof(ip)));
            }
        }
#else
        FILE* file=std::fopen("/etc/resolv.conf","r");
        if(!file) return 0;
        char line[512];
        while(count<capacity && std::fgets(line,sizeof(line),file)) {
            char key[16],ip[INET6_ADDRSTRLEN];
            if(std::sscanf(line,"%15s %45[^ \t\r\n#;]",key,ip)==2 &&
               std::strcmp(key,"nameserver")==0) add(ip);
        }
        std::fclose(file);
#endif
        return count;
    }
};

Error io_error(IoResult r, Error failure) {
    switch(r.code) {
    case IoCode::progress: return nullptr;
    case IoCode::timeout: return "TCP deadline expired";
    case IoCode::clock_error: return "TCP clock regressed";
    case IoCode::eof: return "unexpected TCP EOF";
    default: return failure;
    }
}
Error read_exact(TcpClientTransport& tcp, uint8_t* dst, size_t n, uint64_t end) {
    while(n) {
        auto r=tcp.read_some(dst,n,end);
        if(auto error=io_error(r,"TCP receive failed")) return error;
        dst+=r.count;
        n-=r.count;
    }
    return nullptr;
}

struct Service {
    uint16_t priority, weight, port;
    Name target;
};
struct Services {
    Service entries[max_services];
    size_t count=0;

    // Rejection sampling avoids modulo bias. DNS query IDs use separate draws.
    static uint32_t uniform(DnsPlatform& platform, uint32_t n) {
        if(n<=1) return 0;
        const uint32_t limit=UINT32_MAX-UINT32_MAX%n;
        uint32_t draw;
        do { draw=platform.random32(); } while(draw>=limit);
        return draw%n;
    }
    // RFC 2782 uses an inclusive ticket [0,sum] and puts zero weights
    // first. Randomize the first position so all-zero sets are fair too.
    Service& take(DnsPlatform& platform) {
        uint16_t priority=UINT16_MAX;
        for(size_t i=0;i<count;++i) priority=std::min(priority,entries[i].priority);
        uint32_t sum=0, zeros=0, eligible=0;
        for(size_t i=0;i<count;++i) {
            const auto& s=entries[i];
            if(s.priority!=priority) continue;
            sum+=s.weight;
            ++eligible;
            if(!s.weight) ++zeros;
        }
        uint32_t ticket=uniform(platform,sum+1);
        uint32_t first=ticket ? 0 : uniform(platform,zeros?zeros:eligible);
        size_t choice=0;
        for(size_t i=0;i<count;++i) {
            const auto& s=entries[i];
            if(s.priority!=priority) continue;
            if(!ticket) {
                if(zeros && s.weight) continue;
                if(first) { --first; continue; }
            } else if(ticket>s.weight) {
                ticket-=s.weight;
                continue;
            }
            choice=i;
            break;
        }
        --count;
        if(choice!=count) std::swap(entries[choice],entries[count]);
        return entries[count];
    }
};

struct Question {
    uint8_t bytes[12+255+4]{};
    size_t size=12;
    Question(const char* host, uint16_t type) {
        bytes[2]=1; // recursion desired
        bytes[5]=1;
        std::string_view rest(host);
        while(!rest.empty()) {
            const size_t n=std::min(rest.find('.'),rest.size());
            bytes[size++]=static_cast<uint8_t>(n);
            std::memcpy(bytes+size,rest.data(),n);
            size+=n;
            rest.remove_prefix(n+(n<rest.size()));
        }
        bytes[size++]=0;
        store16(bytes+size,type);
        store16(bytes+size+2,1);
        size+=4;
    }
};

enum class Answer { found, absent, nxdomain, alias };
struct Record {
    uint16_t owner, type, start, end;
};

// All wire offsets are local to this message. Keep the large packet, label
// boundary bitmap, answer index and SRV candidates off the FreeRTOS task stack.
struct Packet {
    uint8_t bytes[max_packet+1]; // one extra byte detects oversized datagrams
    size_t size=0;
    uint8_t labels[(max_packet+7)/8];
    Record records[max_answers];
    size_t count=0;

    // Offset advances only over the original encoding, never over a pointer's
    // expansion. A pointer must refer to an earlier, known label boundary.
    bool name(size_t& offset, size_t end, Name* out) {
        size_t pos=offset, used=0, ceiling=offset;
        unsigned jumps=0;
        while(pos<end) {
            const uint8_t n=bytes[pos];
            if(!jumps) labels[pos/8]|=static_cast<uint8_t>(1u<<(pos%8));
            if((n&0xc0)==0xc0) {
                if(end-pos<2 || ++jumps>32) return false;
                const size_t dest=load16(bytes+pos)&0x3fff;
                if(dest>=ceiling || !(labels[dest/8]&(1u<<(dest%8)))) return false;
                if(jumps==1) offset=pos+2;
                end=ceiling;
                pos=ceiling=dest;
                continue;
            }
            ++pos;
            if(!n) {
                if(!jumps) offset=pos;
                if(out) out->text[used]=0;
                return true;
            }
            if(n>63 || n>end-pos || used+(used!=0)+n>max_name) return false;
            if(used) {
                if(out) out->text[used]='.';
                ++used;
            }
            if(out) {
                for(size_t i=0;i<n;++i) {
                    const char c=lower(static_cast<char>(bytes[pos+i]));
                    if(!host_label(c) && c!='_') return false;
                    out->text[used+i]=c;
                }
            }
            used+=n;
            pos+=n;
        }
        return false;
    }

    // Validate common name-bearing RDATA even in authority/additional sections.
    // Only answer-section data for the requested owner is eligible for use.
    bool valid_data(uint16_t type, size_t p, size_t end) {
        switch(type) {
        case type_a: return end-p==4;
        case type_aaaa: return end-p==16;
        case type_soa:
            return name(p,end,nullptr) && name(p,end,nullptr) && end-p==20;
        case type_mx: p+=2; break;
        case type_srv: p+=6; break;
        case type_ns:
        case type_cname:
        case type_ptr: break;
        default: return true;
        }
        return name(p,end,nullptr) && p==end;
    }

    Error index(const Question& q, uint16_t type, const Name& host) {
        if(size<12 || size>max_packet || load16(bytes)!=load16(q.bytes))
            return "invalid DNS size or transaction ID";
        const uint16_t flags=load16(bytes+2);
        if((flags&0xf840)!=0x8000 || load16(bytes+4)!=1)
            return "invalid DNS response header";
        if(flags&0x0200) return "truncated DNS response over TCP";
        const uint16_t rcode=flags&15;
        switch(rcode) {
        case 0:
        case 3: break;
        case 1: return "DNS format error";
        case 2: return "DNS server failure";
        case 4: return "DNS query not implemented";
        case 5: return "DNS query refused";
        default: return "DNS server returned an error";
        }
        std::memset(labels,0,sizeof(labels));
        size_t pos=12;
        Name question;
        if(!name(pos,size,&question) || size-pos<4 || std::strcmp(question.text,host.text) ||
           load16(bytes+pos)!=type || load16(bytes+pos+2)!=1) return "DNS question mismatch";
        pos+=4;
        count=0;
        bool ns=false, soa=false;
        const size_t answers=load16(bytes+6), authority=load16(bytes+8);
        const size_t total=answers+authority+load16(bytes+10);
        if(answers>max_answers || total>(size-pos)/11) return "invalid DNS record count";
        for(size_t i=0;i<total;++i) {
            const auto owner=static_cast<uint16_t>(pos);
            if(!name(pos,size,nullptr) || size-pos<10) return "invalid DNS owner or header";
            const uint16_t kind=load16(bytes+pos), klass=load16(bytes+pos+2);
            const size_t len=load16(bytes+pos+8);
            if(kind==type_opt && (i<answers+authority || bytes[pos+4]!=0))
                return "invalid DNS OPT or extended error";
            pos+=10;
            if(len>size-pos || !valid_data(kind,pos,pos+len)) return "invalid DNS record data";
            if(i<answers) {
                if(klass!=1) return "unexpected DNS answer class";
                records[count++]={owner,kind,static_cast<uint16_t>(pos),static_cast<uint16_t>(pos+len)};
            } else if(i<answers+authority && klass==1) {
                ns|=kind==type_ns;
                soa|=kind==type_soa;
            }
            pos+=len;
        }
        if(pos!=size) return "trailing DNS bytes";
        if(!rcode && !count && ns && !soa) return "DNS referral without an answer";
        return nullptr;
    }

    Error answer(Name& host, uint16_t type, unsigned& hops, Services& services,
                 char* address, Answer& result) {
        const bool nx=(bytes[3]&15)==3;
        const unsigned original_hops=hops;
        for(;;) {
            Name alias;
            bool found=false, disabled=false;
            for(size_t i=0;i<count;++i) {
                const Record& rr=records[i];
                if(rr.type!=type && rr.type!=type_cname) continue;
                Name owner;
                size_t p=rr.owner;
                if(!name(p,size,&owner)) return "invalid DNS answer name";
                if(std::strcmp(owner.text,host.text)) continue;
                p=rr.start;
                if(rr.type==type_cname) {
                    if(alias.text[0] || !name(p,rr.end,&alias) || !alias.text[0])
                        return "invalid DNS alias";
                    continue;
                }
                if(nx) return "conflicting DNS NXDOMAIN answer";
                if(type==type_srv) {
                    if(services.count==max_services) return "too many SRV targets";
                    Service& s=services.entries[services.count];
                    s.priority=load16(bytes+p);
                    s.weight=load16(bytes+p+2);
                    s.port=load16(bytes+p+4);
                    p+=6;
                    if(!name(p,rr.end,&s.target)) return "invalid SRV name";
                    if(!s.target.text[0]) { disabled=true; continue; }
                    if(!s.port || !valid_domain(s.target.text)) return "invalid SRV port or target";
                    ++services.count;
                } else if(!found) {
                    // Leave room for lwIP's aligned IPv6 representation including
                    // its optional zone field. DNS supplies only the address.
                    alignas(uint32_t) uint8_t raw[sizeof(in6_addr)+sizeof(uint32_t)]{};
                    std::memcpy(raw,bytes+p,rr.end-p);
                    if(!inet_ntop(type==type_a?AF_INET:AF_INET6,raw,address,INET6_ADDRSTRLEN))
                        return "cannot format DNS address";
                }
                found=true;
            }
            if(disabled) return "SRV target is root (service unavailable)";
            if(alias.text[0]) {
                if(found || ++hops>8 || !std::strcmp(alias.text,host.text))
                    return "conflicting or cyclic DNS alias";
                host=alias;
                continue;
            }
            if(found) result=Answer::found;
            else if(count && hops==original_hops) return "DNS answer does not match requested owner and type";
            else if(nx) result=Answer::nxdomain;
            else if(hops!=original_hops) result=Answer::alias;
            else result=Answer::absent;
            return nullptr;
        }
    }
};

struct Resolver {
    DnsPlatform& platform;
    TcpSystem& sockets;
    const IoClock& clock;
    const uint64_t deadline;
    TcpEndpoint servers[max_servers];
    size_t server_count=0;
    Packet packet;
    Services services;

    Resolver(DnsPlatform& p, TcpSystem& s, const IoClock& c)
        :platform(p), sockets(s), clock(c), deadline(c.now_ms()+dns_ms) {}

    Error udp(const TcpEndpoint& server, const Question& q) {
        const uint64_t end=std::min(deadline,clock.now_ms()+udp_ms);
        const auto opened=platform.open_udp(server.address.find(':')!=std::string::npos);
        if(opened.value<0) return "DNS UDP socket failed";
        const int fd=static_cast<int>(opened.value);
        struct Guard {
            TcpSystem& sockets;
            int fd;
            ~Guard() { sockets.close(fd); }
        } guard{sockets,fd};
        // Connected UDP filters packets by resolver address AND port. Check the
        // transaction ID here and the full echoed question before using data.
        if(sockets.connect(fd,server).value<0) return "DNS UDP connect failed";
        bool writing=true;
        for(;;) {
            const uint64_t now=clock.now_ms();
            if(now>=end) return "DNS UDP timeout";
            auto ready=sockets.wait(fd,writing,static_cast<int>(end-now));
            if(ready.code==WaitCode::interrupted) continue;
            if(ready.code==WaitCode::timeout || clock.now_ms()>=end) return "DNS UDP timeout";
            if(ready.code!=WaitCode::ready) return "DNS UDP wait failed";
            auto io=writing?sockets.send(fd,q.bytes,q.size)
                           :sockets.receive(fd,packet.bytes,sizeof(packet.bytes));
            if(io.value<0) {
                if(io.error==EINTR || io.error==EAGAIN || io.error==EWOULDBLOCK) continue;
                return writing?"DNS UDP send failed":"DNS UDP receive failed";
            }
            if(writing) {
                if(static_cast<size_t>(io.value)!=q.size) return "short DNS datagram write";
                writing=false;
                continue;
            }
            if(io.value<2 || load16(packet.bytes)!=load16(q.bytes)) continue;
            packet.size=static_cast<size_t>(io.value);
            return nullptr;
        }
    }

    Error tcp_dns(const TcpEndpoint& server, const Question& q) {
        const uint64_t end=std::min(deadline,clock.now_ms()+tcp_dns_ms);
        TcpClientTransport tcp(sockets,clock);
        if(auto e=io_error(tcp.connect(server,end),"DNS TCP connect failed")) return e;
        uint8_t wire[2+sizeof(q.bytes)];
        store16(wire,static_cast<uint16_t>(q.size));
        std::memcpy(wire+2,q.bytes,q.size);
        if(auto e=io_error(tcp.write_all(wire,2+q.size,end),"DNS TCP send failed")) return e;
        if(auto e=read_exact(tcp,wire,2,end)) return e;
        packet.size=load16(wire);
        if(packet.size<12 || packet.size>max_packet) return "invalid DNS TCP message size";
        return read_exact(tcp,packet.bytes,packet.size,end);
    }

    Error exchange(const Name& host, uint16_t type) {
        Question q(host.text,type);
        Error last=nullptr;
        // Try each configured resolver, or retry once on a lone resolver.
        for(size_t i=0;i<std::max<size_t>(2,server_count);++i) {
            if(clock.now_ms()>=deadline) return "DNS discovery timeout";
            const auto& server=servers[i%server_count];
            store16(q.bytes,static_cast<uint16_t>(platform.random32()));
            last=udp(server,q);
            if(last) continue;
            if(packet.size>max_packet || (packet.size>=4 && (packet.bytes[2]&2))) {
                last=tcp_dns(server,q);
                if(last) continue;
            }
            last=packet.index(q,type,host);
            if(!last) return nullptr;
        }
        return last;
    }

    Error lookup(Name host, uint16_t type, char* address, Answer& result) {
        unsigned hops=0;
        do {
            if(auto e=exchange(host,type)) return e;
            if(auto e=packet.answer(host,type,hops,services,address,result)) return e;
        } while(result==Answer::alias);
        return nullptr;
    }

    Error resolve(const Name& host, Discovery& out) {
        Name question;
        const size_t length=std::strlen(host.text);
        if(prefix.size()+length>max_name) return "SRV query name too long";
        server_count=platform.nameservers(servers,max_servers);
        if(!server_count || server_count>max_servers) return "no DNS resolver configured";
        std::memcpy(question.text,prefix.data(),prefix.size());
        std::memcpy(question.text+prefix.size(),host.text,length+1);
        Answer result;
        if(auto e=lookup(question,type_srv,nullptr,result)) return e;
        const bool via_srv=result==Answer::found;
        // Only NXDOMAIN or an empty NOERROR answer means no SRV. A timeout,
        // refusal, invalid message or explicit "." never selects port 25565.
        if(!via_srv) services.entries[services.count++]={0,0,default_port,host};
        Error last="no usable DNS address";
        while(services.count) {
            const Service& next=services.take(platform);
            char ip[INET6_ADDRSTRLEN];
            Error e=lookup(next.target,type_a,ip,result);
            if(!e && result==Answer::absent) e=lookup(next.target,type_aaaa,ip,result);
            if(e) { last=e; continue; }
            if(result!=Answer::found) { last="DNS target has no address"; continue; }
            out={{ip,next.port},next.target.text,via_srv};
            return nullptr;
        }
        return last;
    }
};

Error resolve_host(const char* host, Discovery& out, DnsPlatform& platform,
                   TcpSystem& sockets, const IoClock& clock) {
    Name name;
    bool numeric;
    if(!parse_host(host,name,numeric)) return "invalid discovery host";
    if(numeric) {
        out={{name.text,default_port},name.text,false};
        return nullptr;
    }
    std::unique_ptr<Resolver> resolver(new(std::nothrow) Resolver(platform,sockets,clock));
    if(!resolver) return "DNS workspace allocation failed";
    return resolver->resolve(name,out);
}

Error read_varint(TcpClientTransport& tcp, uint64_t end, size_t& remaining, int32_t& value) {
    VarInt decoder;
    while(remaining) {
        uint8_t b;
        if(auto e=read_exact(tcp,&b,1,end)) return e;
        --remaining;
        const auto state=decoder.push(b);
        if(state==Result::invalid) break;
        if(state==Result::ready) {
            value=decoder.value();
            return nullptr;
        }
    }
    return "invalid Status VarInt";
}

// Protocol strings are UTF-8 with a Java UTF-16 code unit limit. Reject raw
// NULs as well so a successful C string can't silently conceal a suffix.
bool status_text(const uint8_t* s, size_t len) {
    size_t units=0;
    for(size_t i=0;i<len;) {
        const uint8_t b=s[i++];
        if(!b) return false;
        if(b<0x80) { ++units; continue; }
        if(b<0xc2 || b>0xf4) return false;
        const size_t more=b<0xe0?1:b<0xf0?2:3;
        if(more>len-i) return false;
        if((b==0xe0 && s[i]<0xa0) || (b==0xed && s[i]>=0xa0) ||
           (b==0xf0 && s[i]<0x90) || (b==0xf4 && s[i]>=0x90)) return false;
        for(size_t j=0;j<more;++j) if((s[i++]&0xc0)!=0x80) return false;
        units+=more==3?2:1;
    }
    return units<=32767;
}

Error request_status(const char* host, const TcpEndpoint& endpoint, char* json, size_t capacity,
                     size_t& size, TcpSystem& sockets, const IoClock& clock) {
    if(!json || capacity<2) return "missing Status output buffer";
    Name name;
    bool numeric;
    if(!parse_host(host,name,numeric) || !valid_numeric_endpoint(endpoint))
        return "invalid Status host or endpoint";
    const size_t length=std::strlen(host);
    // Reserve two bytes for the frame prefix. Preserve the player's virtual
    // host exactly, independent of the DNS owner and the numeric TCP peer.
    uint8_t wire[2+1+2+2+max_name+1+2+1+2];
    size_t p=2;
    wire[p++]=0;
    p+=encode(774,wire+p);
    p+=encode(static_cast<int32_t>(length),wire+p);
    std::memcpy(wire+p,host,length);
    p+=length;
    store16(wire+p,endpoint.port);
    p+=2;
    wire[p++]=1; // Status intent
    const size_t start=p-2<128?1:0;
    encode(static_cast<int32_t>(p-2),wire+start);
    wire[p++]=1;
    wire[p++]=0; // one empty Status Request
    const uint64_t end=clock.now_ms()+status_ms;
    TcpClientTransport tcp(sockets,clock);
    if(auto e=io_error(tcp.connect(endpoint,end),"Status connect failed")) return e;
    if(auto e=io_error(tcp.write_all(wire+start,p-start,end),"Status send failed")) return e;

    int32_t frame=0, id=0, bytes=0;
    size_t remaining=3; // outer packet length is a VarInt21
    if(auto e=read_varint(tcp,end,remaining,frame)) return e;
    if(frame<3 || frame>static_cast<int32_t>(status_json_capacity-1+10))
        return "invalid Status frame length";
    remaining=static_cast<size_t>(frame);
    if(auto e=read_varint(tcp,end,remaining,id)) return e;
    if(id!=0) return "unexpected Status packet ID";
    if(auto e=read_varint(tcp,end,remaining,bytes)) return e;
    if(bytes<=0 || static_cast<size_t>(bytes)!=remaining || remaining>=status_json_capacity)
        return "invalid Status string length";
    if(remaining>=capacity) return "Status output buffer too small";
    auto* dst=reinterpret_cast<uint8_t*>(json);
    if(auto e=read_exact(tcp,dst,remaining,end)) return e;
    if(!status_text(dst,remaining)) return "invalid Status UTF-8 or string too long";
    json[remaining]=0;
    size=remaining;
    return nullptr;
}
} // namespace

bool discovery_detail::discover_with(const char* host, Discovery& out, const char** error,
                                     DnsPlatform& platform, TcpSystem& sockets, const IoClock& clock) {
    const Error e=resolve_host(host,out,platform,sockets,clock);
    if(e) out={};
    if(error) *error=e;
    return !e;
}

bool discovery_detail::status_with(const char* virtual_host, const Discovery& resolved, char* json,
                                   size_t capacity, size_t& json_size, const char** error,
                                   TcpSystem& sockets, const IoClock& clock) {
    json_size=0;
    const Error e=request_status(virtual_host,resolved.endpoint,json,capacity,json_size,sockets,clock);
    if(e && json && capacity) json[0]=0;
    if(error) *error=e;
    return !e;
}

bool discover(const char* host, Discovery& out) {
    return discover(host,out,nullptr);
}

bool discover(const char* host, Discovery& out, const char** error) {
    SystemDns platform;
    PosixTcpSystem sockets;
    SteadyIoClock clock;
    return discovery_detail::discover_with(host,out,error,platform,sockets,clock);
}

bool query_status(const char* virtual_host, const Discovery& resolved, char* json, size_t capacity,
                  size_t& json_size, const char** error) {
    PosixTcpSystem sockets;
    SteadyIoClock clock;
    return discovery_detail::status_with(virtual_host,resolved,json,capacity,json_size,error,sockets,clock);
}
}
