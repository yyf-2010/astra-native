#include "status_protocol.hpp"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using Clock=std::chrono::steady_clock;
struct Socket {
    int fd=-1;
    ~Socket(){if(fd>=0) close(fd);}
    Socket()=default; Socket(const Socket&)=delete; Socket& operator=(const Socket&)=delete;
};
static bool wait_fd(int fd,short events,Clock::time_point deadline) {
    for(;;) {
        auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        if(ms<=0) return false;
        pollfd p{fd,events,0}; int r=poll(&p,1,static_cast<int>(ms));
        if(r<0 && errno==EINTR) continue;
        return r>0 && (p.revents&events);
    }
}
static bool send_all(int fd,const std::vector<uint8_t>& data,Clock::time_point end) {
    size_t off=0;
    while(off<data.size()) {
        if(!wait_fd(fd,POLLOUT,end)) return false;
        auto n=send(fd,data.data()+off,data.size()-off,0);
        if(n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
        if(n<=0) return false;
        off+=static_cast<size_t>(n);
    }
    return true;
}
int main(int argc,char** argv) {
    if(argc!=3 || std::strcmp(argv[1],"--status-loopback")) { std::fprintf(stderr,"usage: status --status-loopback PORT (synthetic/local Status only; no login)\n"); return 2; }
    char* tail=nullptr; errno=0; long port=std::strtol(argv[2],&tail,10);
    if(errno || !*argv[2] || *tail || port<1 || port>65535) return 2;
    Socket s; s.fd=socket(AF_INET,SOCK_STREAM,0); if(s.fd<0) return 3;
    int flags=fcntl(s.fd,F_GETFL,0); if(flags<0 || fcntl(s.fd,F_SETFL,flags|O_NONBLOCK)<0) return 3;
#ifdef SO_NOSIGPIPE
    int yes=1; if(setsockopt(s.fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes))) return 3;
#endif
    auto end=Clock::now()+std::chrono::seconds(2);
    sockaddr_in addr{}; addr.sin_family=AF_INET; addr.sin_port=htons(static_cast<uint16_t>(port)); addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    int rc=connect(s.fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr));
    if(rc<0 && errno!=EINPROGRESS) return 3;
    if(rc<0) { int error=0; socklen_t size=sizeof(error); if(!wait_fd(s.fd,POLLOUT,end) || getsockopt(s.fd,SOL_SOCKET,SO_ERROR,&error,&size) || error) return 3; }
    if(!send_all(s.fd,mc::status_request(static_cast<uint16_t>(port)),end)) return 3;
    mc::StatusResponse response;
    while(!response.complete()) {
        if(!wait_fd(s.fd,POLLIN,end)) { std::fprintf(stderr,"Status deadline exceeded\n"); return 4; }
        uint8_t b[512]; auto n=recv(s.fd,b,sizeof(b),0);
        if(n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
        if(n<=0) { std::fprintf(stderr,"EOF before complete Status\n"); return 4; }
        if(!response.feed(b,static_cast<size_t>(n))) { std::fprintf(stderr,"invalid or oversized Status frame\n"); return 5; }
    }
    // Deliberately do not display untrusted JSON/terminal control bytes.
    std::printf("Status-only response: %zu opaque JSON bytes; protocol sent=774; no login; peak=%zu; rx=%llu\n",response.json_size(),response.peak(),static_cast<unsigned long long>(response.bytes()));
    return 0;
}
