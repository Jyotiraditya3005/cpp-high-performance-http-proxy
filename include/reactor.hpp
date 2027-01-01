#pragma once
#include <functional>
#include <memory>

#include "shared.hpp"
#include "socket_manager.hpp"
#include "thread_pool.hpp"

namespace proxy {

// One epoll event loop. Several reactors run side by side, each with its own listening
// socket bound to the same port with SO_REUSEPORT, so the kernel spreads new connections
// across them and the loops share nothing on the hot path.
class Reactor {
public:
    Reactor(std::size_t index, Shared& shared, net::Socket listener, Workers& workers,
            bool pin_to_cpu);
    ~Reactor();

    void run();                              // thread body; returns after stop or drain
    void post(std::function<void()> task);   // any thread
    void begin_drain();                      // any thread: stop accepting, finish in-flight work
    std::size_t connections() const;         // approximate, any thread

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace proxy
