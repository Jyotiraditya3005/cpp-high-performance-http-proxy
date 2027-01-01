#pragma once
#include <chrono>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "config.hpp"

namespace proxy {

struct AuthResult {
    bool ok = false;
    std::string user, role;
};

// HTTP Basic proxy authentication against PBKDF2-HMAC-SHA256 password hashes
// ("pbkdf2-sha256$iterations$salt$hash", base64). Successful checks are cached briefly so the
// deliberately slow hash is paid once per credential, not once per request.
class Authenticator {
public:
    void configure(const std::vector<UserConfig>& users, int cache_seconds);

    bool cached(std::string_view header_value, AuthResult& out);
    // Blocking and CPU heavy (a few tens of ms): call from a worker thread.
    AuthResult verify(std::string_view header_value);

    static std::string hash_password(std::string_view password, int iterations = 200000);

private:
    struct User {
        std::string role, salt, hash;
        int iterations = 0;
    };
    struct Cached {
        AuthResult result;
        std::chrono::steady_clock::time_point expires;
    };

    std::unordered_map<std::string, User> users_;
    int cache_seconds_ = 60;
    std::mutex mutex_;
    std::unordered_map<std::string, Cached> cache_;
};

}  // namespace proxy
