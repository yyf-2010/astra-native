// Synthetic uncompressed packet sizes include the VarInt length and packet ID.
// Ingest latency is measured with a real, uncontended publication mutex.
#include "world.hpp"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <vector>
#include <algorithm>
namespace {
using Clock=std::chrono::steady_clock;
using Bytes=std::vector<uint8_t>;
using ns=std::chrono::nanoseconds;
struct Job {
    mc::World world;
    std::mutex guard;
    std::unique_lock<std::mutex> lock;
    ns wait{};
    static void publish(void* arg) {
        auto& self=*static_cast<Job*>(arg);
        const auto at=Clock::now();
        self.lock=std::unique_lock(self.guard);
        self.wait=std::chrono::duration_cast<ns>(Clock::now()-at);
    }
    void measure(const char* name,Bytes& packet,unsigned index) {
        std::vector<double> work;
        ns total{};
        constexpr unsigned samples=240;
        for (unsigned i=0;i<samples;++i) {
            if (index) packet[index]=i%2 ? 0xaa : 0x55;
            const auto at=Clock::now();
            assert(world.ingest(packet.data(),packet.size(),publish,this,publish));
            const auto elapsed=std::chrono::duration_cast<ns>(Clock::now()-at);
            assert(lock.owns_lock() && wait<=elapsed);
            lock.unlock();
            total+=wait;
            work.push_back((elapsed-wait).count()/1000.);
            if (index) assert(world.light(0,0,0)==(i%2 ? 10 : 5));
        }
        std::sort(work.begin(),work.end());
        size_t wire=packet.size()+1;
        for (size_t n=packet.size();n>=128;n>>=7) ++wire;
        std::printf("%s packets=%u uncompressed_wire_bytes=%zu ingest_us_p50=%.3f p95=%.3f mean_lock_us=%.3f world_bytes=%zu\n",
            name,samples,wire*samples,work[samples/2],work[samples*95/100],
            total.count()/(1000.*samples),world.bytes());
    }
};
}
int main() {
    Job job;
    assert(job.world.init(0,16,1,true));
    Bytes column{0x2c,0,0,0,0,0,0,0,0,0,0x88,0x10,8,0,4,2,0,1};
    column.insert(column.end(),2048,0x10);
    column.insert(column.end(),9,0);
    job.measure("column",column,0);
    const auto generation=job.world.view(0,0,0).generation;
    Bytes light{0x2f,0,0,0,1,0,0,0,0,0,0,0,2,0,0,0,1,0x80,0x10};
    const auto index=light.size();
    light.insert(light.end(),2048,0);
    job.measure("light",light,index);
    assert(job.world.view(0,0,0).generation==generation);
    assert(job.world.block(1,0,0)==1);
}
