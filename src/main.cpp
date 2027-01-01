#include <termios.h>
#include <unistd.h>

#include <csignal>
#include <iostream>
#include <string>

#include "auth.hpp"
#include "http_common.hpp"
#include "logger.hpp"
#include "proxy_server.hpp"

extern char** environ;

namespace {

proxy::ProxyServer* g_server = nullptr;
void on_stop(int) { if (g_server) g_server->request_stop(); }
void on_hup(int) { if (g_server) g_server->request_reload(); }

constexpr const char* kUsage =
    "Usage: http_proxy [options]\n"
    "  --config FILE         TOML configuration (see config/proxy.example.toml)\n"
    "  --hash-password       read a password from stdin, print a hash for [[users]]\n"
    "  --check-config        validate the configuration and exit\n"
    "Overrides (applied after the file and PROXY_<SECTION>_<KEY> variables):\n"
    "  --bind ADDR  --port N  --io epoll|threads  --mode forward|reverse\n"
    "  --reactors N          epoll event loops (default: one per CPU)\n"
    "  --workers N  --queue N   thread-pool mode\n"
    "  --max-connections N   --cache-mb N (0 disables)\n"
    "  --connect-port N      also allow CONNECT to this port (repeatable)\n"
    "  --http-port N         also allow plain-HTTP requests to this port (repeatable)\n"
    "  --allow-private       allow loopback/private destinations (testing only)\n"
    "  --admin-port N        admin listener (0 = ephemeral, -1 = off)\n"
    "  --access-log          one log line per request\n"
    "  --quiet               errors only\n"
    "Signals: SIGTERM/SIGINT drain then exit (again: exit now); SIGHUP reloads the file.\n";

unsigned long long number(const std::string& flag, const std::string& text, unsigned long long max) {
    const auto v = proxy::http::parse_number(text);
    if (!v || *v > max) throw std::runtime_error("invalid value for " + flag + ": " + text);
    return *v;
}

std::string read_password() {
    std::string pw;
    termios old{};
    const bool tty = ::isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0;
    if (tty) {
        std::cerr << "Password: ";
        termios quiet = old;
        quiet.c_lflag &= static_cast<tcflag_t>(~ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
    }
    std::getline(std::cin, pw);
    if (tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &old);
        std::cerr << "\n";
    }
    return pw;
}

}  // namespace

int main(int argc, char** argv) {
    using namespace proxy;
    try {
        std::string config_path;
        bool hash = false, check = false, quiet = false, access = false;
        std::vector<std::pair<std::string, std::string>> overrides;
        for (int i = 1; i < argc; ++i) {
            const std::string flag = argv[i];
            const auto next = [&]() -> std::string {
                if (++i >= argc) throw std::runtime_error("missing value for " + flag);
                return argv[i];
            };
            if (flag == "--help" || flag == "-h") { std::cout << kUsage; return 0; }
            else if (flag == "--config") config_path = next();
            else if (flag == "--hash-password") hash = true;
            else if (flag == "--check-config") check = true;
            else if (flag == "--quiet") quiet = true;
            else if (flag == "--access-log") access = true;
            else if (flag == "--allow-private" || flag == "--bind" || flag == "--port" || flag == "--io" ||
                     flag == "--mode" || flag == "--reactors" || flag == "--workers" || flag == "--queue" ||
                     flag == "--max-connections" || flag == "--cache-mb" || flag == "--connect-port" || flag == "--http-port" ||
                     flag == "--admin-port")
                overrides.emplace_back(flag, flag == "--allow-private" ? "" : next());
            else throw std::runtime_error("unknown option " + flag + " (try --help)");
        }
        if (hash) {
            const auto pw = read_password();
            if (pw.empty()) throw std::runtime_error("empty password");
            std::cout << Authenticator::hash_password(pw) << "\n";
            return 0;
        }

        Config config = config_path.empty() ? parse_config("", environ) : load_config_file(config_path, environ);
        for (const auto& [flag, value] : overrides) {
            if (flag == "--allow-private") config.security.allow_private = true;
            else if (flag == "--bind") config.server.bind = value;
            else if (flag == "--port") config.server.port = static_cast<std::uint16_t>(number(flag, value, 65535));
            else if (flag == "--io") config.server.io = value == "threads" ? IoMode::Threads : IoMode::Epoll;
            else if (flag == "--mode") config.server.mode = value == "reverse" ? ProxyMode::Reverse : ProxyMode::Forward;
            else if (flag == "--reactors") config.server.reactors = number(flag, value, 256);
            else if (flag == "--workers") config.server.workers = number(flag, value, 4096);
            else if (flag == "--queue") config.server.queue = number(flag, value, 1000000);
            else if (flag == "--max-connections") config.server.max_connections = number(flag, value, 1000000);
            else if (flag == "--cache-mb") { config.cache.size_mb = number(flag, value, 65536); config.cache.enabled = config.cache.size_mb > 0; }
            else if (flag == "--connect-port") config.security.connect_ports.insert(static_cast<std::uint16_t>(number(flag, value, 65535)));
            else if (flag == "--http-port") config.security.http_ports.insert(static_cast<std::uint16_t>(number(flag, value, 65535)));
            else if (flag == "--admin-port") {
                if (value == "-1") config.admin.enabled = false;
                else config.admin.port = static_cast<std::uint16_t>(number(flag, value, 65535));
            }
        }
        if (access) config.logging.access = true;
        validate(config);
        if (check) { std::cout << "configuration ok\n"; return 0; }

        log::configure(config.logging.json ? log::Format::Json : log::Format::Text,
                       quiet ? log::Level::Error : log::parse_level(config.logging.level), config.logging.access && !quiet);

        log::info("HTTP Proxy Server starting...");
        ProxyServer server(std::move(config));
        g_server = &server;
        if (!config_path.empty()) {
            server.reload_source = [path = config_path, overrides]() {
                Config c = load_config_file(path, environ);
                for (const auto& [f, v] : overrides) (void)f, (void)v;  // structural overrides are not reloadable
                return c;
            };
        }
        struct sigaction sa{};
        sa.sa_handler = on_stop;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
        sa.sa_handler = on_hup;
        sigaction(SIGHUP, &sa, nullptr);
        signal(SIGPIPE, SIG_IGN);

        log::info("listening", {{"port", std::to_string(server.port())}, {"admin_port", std::to_string(server.admin_port())}});
        server.run();
        g_server = nullptr;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}
