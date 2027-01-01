#pragma once
#include <atomic>

#include "limiter.hpp"
#include "shared.hpp"
#include "socket_manager.hpp"

namespace proxy {

// Serves one client from accept to close on the calling thread. This is the reference
// thread-pool implementation: blocking-style code, one request per connection.
void handle_connection(net::Socket client, ConnLimiter::Permit permit, Shared& shared,
                       const std::atomic<bool>& stop);

}  // namespace proxy
