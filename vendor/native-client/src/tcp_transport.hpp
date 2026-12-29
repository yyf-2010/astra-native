#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
namespace mc {
// Numeric IPv4/IPv6 only: no DNS resolver or implicit address/port.
struct TcpEndpoint { std::string address; uint16_t port; };
bool valid_numeric_endpoint(const TcpEndpoint& endpoint);
struct IoClock { virtual ~IoClock()=default; virtual uint64_t now_ms() const=0; };
struct SystemResult { int64_t value; int error; };
enum class WaitCode { ready, timeout, interrupted, error };
struct WaitResult { WaitCode code; int error=0; };
struct TcpSystem {
    virtual ~TcpSystem()=default;
    virtual SystemResult open(bool ipv6)=0;
    virtual SystemResult connect(int fd,const TcpEndpoint&)=0;
    virtual WaitResult wait(int fd,bool writing,int timeout_ms)=0;
    virtual int connect_error(int fd)=0;
    virtual SystemResult receive(int fd,uint8_t*,size_t)=0;
    virtual SystemResult send(int fd,const uint8_t*,size_t)=0;
    virtual int close(int fd) noexcept=0;
};
class PosixTcpSystem final:public TcpSystem {
    [[maybe_unused]] int priority_;
public:
    explicit PosixTcpSystem(int priority=0):priority_(priority) {}
    SystemResult open(bool) override;
    SystemResult connect(int,const TcpEndpoint&) override;
    WaitResult wait(int,bool,int) override;
    int connect_error(int) override;
    SystemResult receive(int,uint8_t*,size_t) override;
    SystemResult send(int,const uint8_t*,size_t) override;
    int close(int) noexcept override;
};
class SteadyIoClock final:public IoClock { public: uint64_t now_ms() const override; };
enum class IoCode { progress, eof, timeout, error, clock_error, invalid_input, reused, would_block };
struct IoResult { IoCode code; size_t count=0; int native_error=0; };
class TcpClientTransport {
    TcpSystem& system_; const IoClock& clock_;
    int fd_=-1, close_error_=0; bool attempted_=false, seen_time_=false;
    uint64_t last_time_=0, rx_=0, tx_=0;
    IoResult wait_ready(bool writing,uint64_t deadline);
public:
    TcpClientTransport(TcpSystem& system,const IoClock& clock):system_(system),clock_(clock) {}
    ~TcpClientTransport() { close(); }
    TcpClientTransport(const TcpClientTransport&)=delete;
    TcpClientTransport& operator=(const TcpClientTransport&)=delete;
    bool time(uint64_t& value);
    IoResult connect(const TcpEndpoint&,uint64_t absolute_deadline);
    IoResult read_some(uint8_t*,size_t,uint64_t absolute_deadline);
    // Exactly one nonblocking attempt. The caller retains the unsent suffix.
    IoResult write_some(const uint8_t*,size_t);
    IoResult write_all(const uint8_t*,size_t,uint64_t absolute_deadline);
    void close() noexcept;
    int close_error() const { return close_error_; }
    uint64_t received() const { return rx_; }
    uint64_t sent() const { return tx_; }
};
}
