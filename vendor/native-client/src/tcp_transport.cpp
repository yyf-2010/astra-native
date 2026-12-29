#include "tcp_transport.hpp"
#include <arpa/inet.h>
#include <sys/socket.h>
#ifdef ESP_PLATFORM
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#else
#include <poll.h>
#include <netinet/tcp.h>
#endif
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <climits>
#include <algorithm>
namespace mc {
bool valid_numeric_endpoint(const TcpEndpoint& e) {
    if(!e.port || e.address.empty() || e.address.size()>45 || e.address.find('\0')!=std::string::npos) return false;
    in6_addr v6{}; in_addr v4{};
    return inet_pton(AF_INET,e.address.c_str(),&v4)==1 || inet_pton(AF_INET6,e.address.c_str(),&v6)==1;
}
SystemResult PosixTcpSystem::open(bool ipv6) {
    int fd=::socket(ipv6?AF_INET6:AF_INET,SOCK_STREAM,0);
    if(fd<0) return {-1,errno};
#if defined(__linux__)
    if(priority_>0 && setsockopt(fd,SOL_SOCKET,SO_PRIORITY,&priority_,sizeof(priority_))) {
        int e=errno; ::close(fd); return {-1,e};
    }
#endif
    int flags=fcntl(fd,F_GETFL,0);
    if(flags<0 || fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0) { int e=errno; ::close(fd); return {-1,e}; }
#ifdef SO_NOSIGPIPE
    int yes=1;
    if(setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes))) { int e=errno; ::close(fd); return {-1,e}; }
#endif
    // Short interaction packets and keepalives should not wait for delayed ACKs.
    int no_delay=1;
    (void)setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&no_delay,sizeof(no_delay));
    return {fd,0};
}
SystemResult PosixTcpSystem::connect(int fd,const TcpEndpoint& e) {
    int result;
    if(e.address.find(':')!=std::string::npos) {
        sockaddr_in6 a{}; a.sin6_family=AF_INET6; a.sin6_port=htons(e.port);
        if(inet_pton(AF_INET6,e.address.c_str(),&a.sin6_addr)!=1) return {-1,EINVAL};
        result=::connect(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a));
    } else {
        sockaddr_in a{}; a.sin_family=AF_INET; a.sin_port=htons(e.port);
        if(inet_pton(AF_INET,e.address.c_str(),&a.sin_addr)!=1) return {-1,EINVAL};
        result=::connect(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a));
    }
    return {result,result<0?errno:0};
}
WaitResult PosixTcpSystem::wait(int fd,bool writing,int timeout) {
    pollfd p{fd,static_cast<short>(writing?POLLOUT:POLLIN),0};
#ifdef ESP_PLATFORM
    // Avoid registering a blocking lwIP select semaphore on every idle read.
    // wait_ready rechecks the original monotonic deadline after each yield.
    int r=lwip_poll(&p,1,0);
    if(r==0 && timeout>0) {
        vTaskDelay(1);
        return {WaitCode::interrupted,EINTR};
    }
#else
    int r=::poll(&p,1,timeout);
#endif
    if(r<0) return {errno==EINTR?WaitCode::interrupted:WaitCode::error,errno};
    if(r==0) return {WaitCode::timeout};
    if(p.revents&POLLNVAL) return {WaitCode::error,EBADF};
    // HUP/ERR must reach recv/send or SO_ERROR, not be mislabeled as a timeout.
    if(p.revents&(p.events|POLLHUP|POLLERR)) return {WaitCode::ready};
    return {WaitCode::error,EIO};
}
int PosixTcpSystem::connect_error(int fd) {
    int error=0; socklen_t size=sizeof(error);
    return getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&size)<0?errno:error;
}
SystemResult PosixTcpSystem::receive(int fd,uint8_t* p,size_t n) {
    auto r=::recv(fd,p,n,0); return {r,r<0?errno:0};
}
SystemResult PosixTcpSystem::send(int fd,const uint8_t* p,size_t n) {
#ifdef MSG_NOSIGNAL
    auto r=::send(fd,p,n,MSG_NOSIGNAL);
#else
    auto r=::send(fd,p,n,0);
#endif
    return {r,r<0?errno:0};
}
int PosixTcpSystem::close(int fd) noexcept { return ::close(fd)<0?errno:0; }
uint64_t SteadyIoClock::now_ms() const {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool TcpClientTransport::time(uint64_t& value) {
    value=clock_.now_ms(); if(seen_time_ && value<last_time_) return false;
    seen_time_=true; last_time_=value; return true;
}
IoResult TcpClientTransport::wait_ready(bool writing,uint64_t deadline) {
    for(;;) {
        uint64_t now=0; if(!time(now)) return {IoCode::clock_error};
        if(now>=deadline) return {IoCode::timeout};
        auto wait=system_.wait(fd_,writing,static_cast<int>(std::min<uint64_t>(deadline-now,INT_MAX)));
        if(wait.code==WaitCode::interrupted) continue;
        if(wait.code==WaitCode::error) return {IoCode::error,0,wait.error};
        if(wait.code==WaitCode::timeout) return {IoCode::timeout};
        if(!time(now)) return {IoCode::clock_error};
        return {now>=deadline?IoCode::timeout:IoCode::progress};
    }
}
IoResult TcpClientTransport::connect(const TcpEndpoint& e,uint64_t deadline) {
    if(attempted_) return {IoCode::reused};
    attempted_=true;
    if(!valid_numeric_endpoint(e)) return {IoCode::invalid_input};
    uint64_t now=0;
    for(;;) {
        if(!time(now)) return {IoCode::clock_error};
        if(now>=deadline) return {IoCode::timeout};
        auto opened=system_.open(e.address.find(':')!=std::string::npos);
        if(opened.value<0) { if(opened.error==EINTR) continue; return {IoCode::error,0,opened.error}; }
        fd_=static_cast<int>(opened.value); break;
    }
    auto result=system_.connect(fd_,e);
    if(result.value==0) {
        if(!time(now)) { close(); return {IoCode::clock_error}; }
        if(now>=deadline) { close(); return {IoCode::timeout}; }
        return {IoCode::progress};
    }
    // EINTR completes the SAME nonblocking attempt through readiness + SO_ERROR.
    if(result.error!=EINPROGRESS && result.error!=EALREADY && result.error!=EINTR) { close(); return {IoCode::error,0,result.error}; }
    auto ready=wait_ready(true,deadline);
    if(ready.code!=IoCode::progress) { close(); return ready; }
    for(;;) {
        if(!time(now)) { close(); return {IoCode::clock_error}; }
        if(now>=deadline) { close(); return {IoCode::timeout}; }
        int error=system_.connect_error(fd_);
        if(error==EINTR) continue;
        if(error) { close(); return {IoCode::error,0,error}; }
        return {IoCode::progress};
    }
}
IoResult TcpClientTransport::read_some(uint8_t* p,size_t n,uint64_t deadline) {
    if(fd_<0 || !n) return {IoCode::invalid_input};
    for(;;) {
        auto ready=wait_ready(false,deadline); if(ready.code!=IoCode::progress) return ready;
        auto r=system_.receive(fd_,p,n);
        if(r.value<0) { if(r.error==EINTR || r.error==EAGAIN || r.error==EWOULDBLOCK) continue; return {IoCode::error,0,r.error}; }
        if(r.value==0) return {IoCode::eof};
        if(static_cast<uint64_t>(r.value)>n) return {IoCode::error,0,EIO};
        rx_+=static_cast<uint64_t>(r.value);
        uint64_t now=0;
        if(!time(now)) return {IoCode::clock_error,static_cast<size_t>(r.value)};
        return {now>=deadline?IoCode::timeout:IoCode::progress,static_cast<size_t>(r.value)};
    }
}
IoResult TcpClientTransport::write_some(const uint8_t* p,size_t n) {
    if(fd_<0 || !p || !n) return {IoCode::invalid_input};
    auto r=system_.send(fd_,p,n);
    if(r.value<0) {
        if(r.error==EAGAIN || r.error==EWOULDBLOCK || r.error==EINTR)
            return {IoCode::would_block,0,r.error};
        return {IoCode::error,0,r.error};
    }
    if(!r.value || static_cast<uint64_t>(r.value)>n) return {IoCode::error,0,!r.value?EPIPE:EIO};
    tx_+=static_cast<uint64_t>(r.value);
    return {IoCode::progress,static_cast<size_t>(r.value)};
}
IoResult TcpClientTransport::write_all(const uint8_t* p,size_t n,uint64_t deadline) {
    if(fd_<0 || !p || !n) return {IoCode::invalid_input};
    size_t sent=0;
    uint64_t now=0;
    if(!time(now)) return {IoCode::clock_error};
    if(now>=deadline) return {IoCode::timeout};
    // Sockets are nonblocking. Most control packets fit without waiting, and
    // a poll before every send adds another round trip through the IP stack.
    for(;;) {
        auto r=write_some(p+sent,n-sent);
        if(r.code==IoCode::would_block) {
            if(r.native_error!=EINTR) {
                auto ready=wait_ready(true,deadline);
                if(ready.code!=IoCode::progress) { ready.count=sent; return ready; }
                continue;
            }
        } else if(r.code==IoCode::progress) sent+=r.count;
        else return {r.code,sent,r.native_error};
        if(!time(now)) return {IoCode::clock_error,sent};
        if(now>=deadline) return {IoCode::timeout,sent};
        if(sent==n) return {IoCode::progress,sent};
    }
}
void TcpClientTransport::close() noexcept {
    if(fd_<0) return;
    int fd=fd_; fd_=-1; // close EINTR is never retried: avoids closing a reused descriptor.
    close_error_=system_.close(fd);
}
}
