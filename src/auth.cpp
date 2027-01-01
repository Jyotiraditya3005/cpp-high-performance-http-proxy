#include "auth.hpp"

#include <openssl/evp.h>

#include "http_common.hpp"
#include "util.hpp"

namespace proxy {
namespace {

std::string pbkdf2(std::string_view password, std::string_view salt, int iterations) {
    std::string out(32, '\0');
    PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                      reinterpret_cast<const unsigned char*>(salt.data()), static_cast<int>(salt.size()),
                      iterations, EVP_sha256(), 32, reinterpret_cast<unsigned char*>(out.data()));
    return out;
}

}  // namespace

std::string Authenticator::hash_password(std::string_view password, int iterations) {
    const auto salt = util::random_bytes(16);
    return "pbkdf2-sha256$" + std::to_string(iterations) + "$" + util::base64_encode(salt) + "$" +
           util::base64_encode(pbkdf2(password, salt, iterations));
}

void Authenticator::configure(const std::vector<UserConfig>& users, int cache_seconds) {
    std::lock_guard lock(mutex_);
    users_.clear();
    cache_.clear();
    cache_seconds_ = cache_seconds;
    for (const auto& u : users) {
        // pbkdf2-sha256 $ iterations $ salt $ hash
        std::vector<std::string> parts;
        std::size_t start = 0;
        for (std::size_t i = 0; i <= u.password_hash.size(); ++i)
            if (i == u.password_hash.size() || u.password_hash[i] == '$') {
                parts.push_back(u.password_hash.substr(start, i - start));
                start = i + 1;
            }
        const auto iterations = parts.size() == 4 ? http::parse_number(parts[1]) : std::nullopt;
        const auto salt = parts.size() == 4 ? util::base64_decode(parts[2]) : std::nullopt;
        const auto hash = parts.size() == 4 ? util::base64_decode(parts[3]) : std::nullopt;
        if (!iterations || !salt || !hash || *iterations < 1000 || *iterations > 10000000)
            throw ConfigError("user " + u.name + ": malformed password_hash");
        users_[u.name] = {u.role, *salt, *hash, static_cast<int>(*iterations)};
    }
}

bool Authenticator::cached(std::string_view header_value, AuthResult& out) {
    const auto key = util::sha256(header_value);
    std::lock_guard lock(mutex_);
    const auto it = cache_.find(key);
    if (it == cache_.end()) return false;
    if (std::chrono::steady_clock::now() >= it->second.expires) {
        cache_.erase(it);
        return false;
    }
    out = it->second.result;
    return true;
}

AuthResult Authenticator::verify(std::string_view header_value) {
    AuthResult result;
    const auto space = header_value.find(' ');
    if (space == std::string_view::npos || !http::iequals(header_value.substr(0, space), "Basic"))
        return result;
    const auto decoded = util::base64_decode(http::trim(header_value.substr(space + 1)));
    if (!decoded) return result;
    const auto colon = decoded->find(':');
    if (colon == std::string::npos) return result;
    const std::string name = decoded->substr(0, colon);
    const std::string_view password = std::string_view(*decoded).substr(colon + 1);

    User user;
    bool known = false;
    {
        std::lock_guard lock(mutex_);
        if (const auto it = users_.find(name); it != users_.end()) {
            user = it->second;
            known = true;
        }
    }
    if (!known) {  // spend the same time so response timing does not reveal valid user names
        pbkdf2(password, "0123456789abcdef", 200000);
        return result;
    }
    if (!util::constant_time_equal(pbkdf2(password, user.salt, user.iterations), user.hash)) return result;

    result = {true, name, user.role};
    if (cache_seconds_ > 0) {
        std::lock_guard lock(mutex_);
        if (cache_.size() > 10000) cache_.clear();
        cache_[util::sha256(header_value)] = {result, std::chrono::steady_clock::now() +
                                                          std::chrono::seconds(cache_seconds_)};
    }
    return result;
}

}  // namespace proxy
