#include "pack_layers.hpp"
#include <cassert>
#include <cstdio>

int main() {
    using Layers=mc::live::PackLayers;
    using Status=Layers::Admission;
    constexpr auto url="http://packs.example.invalid:8080/synthetic";
    const std::string a(40,'a'),b(40,'b'),c(40,'c');
    const Layers::Id first{1},second{2},third{3};
    Layers layers;
    const mc::TcpEndpoint origin{"packs.example.invalid",8080};
    assert(layers.push(first,true,url,a,{})==Status::unsupported);
    assert(layers.push(first,true,url,a,origin)==Status::accepted && layers.next());
    const auto* running=layers.current().transfer.get();
    assert(layers.push(second,false,url,b,origin)==Status::accepted);
    assert(!layers.next() && running==layers.current().transfer.get() && layers.current().required);
    assert(layers.finish(true) && layers.digests()==a);
    assert(layers.next() && !layers.current().required && layers.finish(true));
    assert(layers.digests()==a+" "+b && layers.top_is(b));
    assert(layers.push(second,false,url,c,origin)==Status::accepted && layers.next());
    assert(!layers.finish(false) && layers.digests()==a+" "+b);
    assert(layers.pop(&second) && layers.top_is(a) && layers.digests()==a);
    // Replaced and popped downloads must never publish stale results.
    assert(layers.push(second,false,url,b,origin)==Status::accepted && layers.next());
    assert(layers.push(second,false,url,c,origin)==Status::accepted && layers.discarded());
    assert(!layers.finish(true) && layers.next() && layers.finish(true));
    assert(layers.digests()==a+" "+c);
    assert(layers.push(first,false,url,b,origin)==Status::accepted && layers.next());
    assert(layers.push(third,false,url,b,origin)==Status::accepted && layers.pop(&first));
    assert(!layers.finish(true) && layers.digests()==c);
    assert(layers.next() && layers.finish(true) && layers.digests()==c+" "+b);
    assert(layers.push(second,false,url,a,origin)==Status::accepted && layers.next());
    assert(layers.finish(true) && layers.digests()==b+" "+a);
    assert(layers.push(first,true,url,b,origin)==Status::accepted && layers.next());
    assert(layers.push(second,false,url,b,origin)==Status::accepted);
    assert(layers.pop(nullptr) && !layers.finish(true) && !layers.next() && layers.digests().empty());
    assert(layers.push(first,true,"http://localhost/invalid",a,origin)==Status::unsupported);
    assert(layers.push(first,true,url,"",origin)==Status::unsupported);
    for (size_t i=0;i<Layers::limit;++i)
        assert(layers.push({uint8_t(i)},false,url,a,origin)==Status::accepted);
    assert(layers.push({99},true,url,b,origin)==Status::full);
    assert(layers.push(first,false,url,b,origin)==Status::accepted);
    size_t n=0;
    while (layers.next()) { assert(layers.finish(true)); ++n; }
    assert(n==Layers::limit && layers.top_is(b));
    assert(layers.pop(&first) && layers.top_is(a));
    assert(layers.pop(nullptr) && layers.digests().empty());
    std::puts("Ordered pack offers, independent UUIDs, replacement, cancellation and capacity OK");
}
