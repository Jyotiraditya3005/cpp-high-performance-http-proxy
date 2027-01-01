#include <gtest/gtest.h>

#include "config.hpp"
#include "toml.hpp"

using namespace proxy;

TEST(Toml, ParsesScalarsTablesAndArrays) {
    const auto root = toml::parse(R"(
        # comment
        top = "x"
        [server]
        port = 8080
        ratio = 0.5
        on = true
        names = ["a", "b",
                 "c"]
        [[route]]
        name = "one"
        [[route]]
        name = "two"
        [nested.child]
        k = "v"
    )");
    EXPECT_EQ(root.get("top")->str, "x");
    EXPECT_EQ(root.get("server")->get("port")->integer, 8080);
    EXPECT_DOUBLE_EQ(root.get("server")->get("ratio")->real, 0.5);
    EXPECT_TRUE(root.get("server")->get("on")->boolean);
    EXPECT_EQ(root.get("server")->get("names")->array.size(), 3u);
    EXPECT_EQ(root.get("route")->array.size(), 2u);
    EXPECT_EQ(root.get("route")->array[1].get("name")->str, "two");
    EXPECT_EQ(root.get("nested")->get("child")->get("k")->str, "v");
}

TEST(Toml, ReportsLineNumbersOnErrors) {
    for (const char* bad : {"a = ", "a = \"unterminated", "[x", "a = 1\na = 2", "a == 1", "a = [1, 2", "= 1", "a = nope"}) {
        try {
            toml::parse(bad);
            FAIL() << "accepted: " << bad;
        } catch (const toml::ParseError& e) {
            EXPECT_NE(std::string(e.what()).find("line "), std::string::npos);
        }
    }
}

TEST(Toml, StringEscapes) {
    const auto root = toml::parse("s = \"a\\tb\\n\\\"q\\\"\"\nl = 'lit\\n'");
    EXPECT_EQ(root.get("s")->str, "a\tb\n\"q\"");
    EXPECT_EQ(root.get("l")->str, "lit\\n");
}

TEST(Config, DefaultsAreSafe) {
    const auto c = parse_config("");
    EXPECT_EQ(c.server.bind, "127.0.0.1");
    EXPECT_EQ(c.server.port, 8080);
    EXPECT_EQ(c.server.mode, ProxyMode::Forward);
    EXPECT_FALSE(c.security.allow_private);
    EXPECT_EQ(c.security.connect_ports, (std::set<std::uint16_t>{443}));
    EXPECT_EQ(c.admin.bind, "127.0.0.1");
}

TEST(Config, ParsesFullDocument) {
    const auto c = parse_config(R"(
        version = 1
        [server]
        io = "threads"
        port = 9000
        max_connections = 99
        [timeouts]
        connect_ms = 1500
        drain_ms = 2500
        [cache]
        size_mb = 8
        [security]
        require_auth = true
        allow_domains = ["*.example.com"]
        deny_cidrs = ["10.0.0.0/8"]
        [[role]]
        name = "dev"
        allow_hosts = ["*.example.com"]
        [[user]]
        name = "alice"
        role = "dev"
        password_hash = "pbkdf2-sha256$1000$c2FsdA==$aGFzaA=="
    )");
    EXPECT_EQ(c.server.io, IoMode::Threads);
    EXPECT_EQ(c.server.port, 9000);
    EXPECT_EQ(c.timeouts.connect, Ms(1500));
    EXPECT_EQ(c.timeouts.drain, Ms(2500));
    EXPECT_EQ(c.cache.size_mb, 8u);
    EXPECT_TRUE(c.security.require_auth);
    ASSERT_EQ(c.users.size(), 1u);
    EXPECT_EQ(c.users[0].role, "dev");
}

TEST(Config, RejectsUnknownKeysAndSections) {
    EXPECT_THROW(parse_config("[server]\nprot = 1\n"), ConfigError);
    EXPECT_THROW(parse_config("[nonsense]\na = 1\n"), ConfigError);
    EXPECT_THROW(parse_config("mystery = 1\n"), ConfigError);
}

TEST(Config, RejectsWrongTypesAndRanges) {
    EXPECT_THROW(parse_config("[server]\nport = \"80\"\n"), ConfigError);
    EXPECT_THROW(parse_config("[server]\nport = 70000\n"), ConfigError);
    EXPECT_THROW(parse_config("[server]\nio = \"quantum\"\n"), ConfigError);
    EXPECT_THROW(parse_config("[cache]\nsize_mb = -1\n"), ConfigError);
    EXPECT_THROW(parse_config("version = 2\n"), ConfigError);
    EXPECT_THROW(parse_config("[security]\nallow_cidrs = [\"not-a-cidr\"]\n"), ConfigError);
}

TEST(Config, RefusesOpenForwardProxyOnPublicBind) {
    EXPECT_THROW(parse_config("[server]\nbind = \"0.0.0.0\"\n"), ConfigError);
    EXPECT_NO_THROW(parse_config("[server]\nbind = \"0.0.0.0\"\n[security]\nrequire_auth = true\n"
                                 "[[role]]\nname=\"r\"\n[[user]]\nname=\"u\"\nrole=\"r\"\npassword_hash=\"pbkdf2-sha256$1$YQ==$Yg==\"\n"));
    EXPECT_NO_THROW(parse_config("[server]\nbind = \"0.0.0.0\"\n[security]\nallow_unauthenticated_bind = true\n"));
}

TEST(Config, ReverseModeNeedsRoutes) {
    EXPECT_THROW(parse_config("[server]\nmode = \"reverse\"\n"), ConfigError);
    const auto c = parse_config(R"(
        [server]
        mode = "reverse"
        [[route]]
        name = "api"
        host = "api.test"
        path_prefix = "/v1"
        balance = "weighted_round_robin"
        backends = ["10.0.0.1:8080@3", "10.0.0.2:8080"]
    )");
    ASSERT_EQ(c.routes.size(), 1u);
    ASSERT_EQ(c.routes[0].backends.size(), 2u);
    EXPECT_EQ(c.routes[0].backends[0].weight, 3);
    EXPECT_EQ(c.routes[0].backends[1].weight, 1);
    EXPECT_EQ(c.routes[0].backends[1].port, 8080);
    EXPECT_THROW(parse_config("[server]\nmode=\"reverse\"\n[[route]]\nname=\"x\"\nbackends=[\"nohostport\"]\n"), ConfigError);
    EXPECT_THROW(parse_config("[server]\nmode=\"reverse\"\n[[route]]\nname=\"x\"\nbalance=\"random\"\nbackends=[\"a:1\"]\n"), ConfigError);
}

TEST(Config, UsersMustReferenceRolesAndBeUnique) {
    EXPECT_THROW(parse_config("[[user]]\nname=\"u\"\nrole=\"ghost\"\npassword_hash=\"pbkdf2-sha256$1$YQ==$Yg==\"\n"), ConfigError);
    EXPECT_THROW(parse_config("[[role]]\nname=\"r\"\n[[user]]\nname=\"u\"\nrole=\"r\"\npassword_hash=\"plaintext\"\n"), ConfigError);
}

TEST(Config, EnvironmentOverrides) {
    char a[] = "PROXY_SERVER_PORT=9191";
    char b[] = "PROXY_CACHE_SIZE_MB=3";
    char c[] = "PROXY_SECURITY_CONNECT_PORTS=443,8443";
    char d[] = "PROXY_LOGGING_FORMAT=json";
    char e[] = "UNRELATED=1";
    char* env[] = {a, b, c, d, e, nullptr};
    const auto cfg = parse_config("[server]\nport = 1\n", env);
    EXPECT_EQ(cfg.server.port, 9191);
    EXPECT_EQ(cfg.cache.size_mb, 3u);
    EXPECT_EQ(cfg.security.connect_ports, (std::set<std::uint16_t>{443, 8443}));
    EXPECT_TRUE(cfg.logging.json);
}

TEST(Config, BadEnvironmentOverridesAreErrors) {
    char a[] = "PROXY_NOSUCH_KEY=1";
    char* env1[] = {a, nullptr};
    EXPECT_THROW(parse_config("", env1), ConfigError);
    char b[] = "PROXY_SERVER_PORT=abc";
    char* env2[] = {b, nullptr};
    EXPECT_THROW(parse_config("", env2), ConfigError);
    char c[] = "PROXY_SERVER_NOPE=1";
    char* env3[] = {c, nullptr};
    EXPECT_THROW(parse_config("", env3), ConfigError);
}

TEST(Config, FileLoadingReportsMissingFile) {
    EXPECT_THROW(load_config_file("/nonexistent/proxy.toml"), ConfigError);
}
