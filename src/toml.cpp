#include "toml.hpp"

#include <cctype>
#include <charconv>

namespace proxy::toml {

Value::Value() = default;
Value::~Value() = default;
Value::Value(const Value&) = default;
Value::Value(Value&&) noexcept = default;
Value& Value::operator=(const Value&) = default;
Value& Value::operator=(Value&&) noexcept = default;


Value* Value::get(std::string_view key) {
    for (auto& [k, v] : table)
        if (k == key) return &v;
    return nullptr;
}
const Value* Value::get(std::string_view key) const {
    for (const auto& [k, v] : table)
        if (k == key) return &v;
    return nullptr;
}

namespace {

class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    Value run() {
        Value root;
        Value* current = &root;
        for (;;) {
            skip_blank();
            if (eof()) break;
            if (peek() == '[') {
                current = header(root);
            } else {
                const auto line = line_;
                auto key = parse_key();
                skip_space();
                expect('=');
                skip_space();
                Value v = parse_value();
                v.line = line;
                if (current->get(key)) fail("duplicate key '" + key + "'");
                current->table.emplace_back(std::move(key), std::move(v));
                end_of_line();
            }
        }
        return root;
    }

private:
    [[noreturn]] void fail(const std::string& m) const { throw ParseError(line_, m); }
    bool eof() const { return i_ >= s_.size(); }
    char peek() const { return eof() ? '\0' : s_[i_]; }
    char next() {
        const char c = s_[i_++];
        if (c == '\n') ++line_;
        return c;
    }
    void expect(char c) {
        if (peek() != c) fail(std::string("expected '") + c + "'");
        next();
    }
    void skip_space() {
        while (peek() == ' ' || peek() == '\t') next();
    }
    void skip_comment() {
        if (peek() == '#')
            while (!eof() && peek() != '\n') next();
    }
    void skip_blank() {
        for (;;) {
            skip_space();
            skip_comment();
            if (peek() == '\n' || peek() == '\r') next();
            else break;
        }
    }
    void end_of_line() {
        skip_space();
        skip_comment();
        if (!eof() && peek() != '\n' && peek() != '\r') fail("unexpected text after value");
    }

    std::string parse_key() {
        if (peek() == '"') return parse_string();
        std::string key;
        while (std::isalnum(static_cast<unsigned char>(peek())) || peek() == '_' || peek() == '-')
            key += next();
        if (key.empty()) fail("expected a key");
        return key;
    }

    std::string parse_string() {
        const char quote = next();
        std::string out;
        for (;;) {
            if (eof() || peek() == '\n') fail("unterminated string");
            char c = next();
            if (c == quote) return out;
            if (c == '\\' && quote == '"') {
                c = next();
                switch (c) {
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'r': out += '\r'; break;
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    default: fail("unsupported escape sequence");
                }
            } else {
                out += c;
            }
        }
    }

    Value parse_value() {
        Value v;
        const char c = peek();
        if (c == '"' || c == '\'') {
            v.kind = Value::Kind::String;
            v.str = parse_string();
        } else if (c == '[') {
            next();
            v.kind = Value::Kind::Array;
            for (;;) {
                skip_blank();
                if (peek() == ']') { next(); break; }
                v.array.push_back(parse_value());
                skip_blank();
                if (peek() == ',') next();
                else if (peek() != ']') fail("expected ',' or ']'");
            }
        } else if (c == '{') {
            fail("inline tables are not supported");
        } else {
            std::string word;
            while (!eof() && !std::isspace(static_cast<unsigned char>(peek())) && peek() != ',' &&
                   peek() != ']' && peek() != '#')
                word += next();
            if (word == "true" || word == "false") {
                v.kind = Value::Kind::Bool;
                v.boolean = word == "true";
            } else {
                std::string clean;
                for (char ch : word) if (ch != '_') clean += ch;
                std::int64_t i = 0;
                auto [p, ec] = std::from_chars(clean.data(), clean.data() + clean.size(), i);
                if (!clean.empty() && ec == std::errc{} && p == clean.data() + clean.size()) {
                    v.kind = Value::Kind::Int;
                    v.integer = i;
                } else {
                    double d = 0;
                    auto [p2, ec2] = std::from_chars(clean.data(), clean.data() + clean.size(), d);
                    if (clean.empty() || ec2 != std::errc{} || p2 != clean.data() + clean.size())
                        fail("invalid value '" + word + "'");
                    v.kind = Value::Kind::Float;
                    v.real = d;
                }
            }
        }
        return v;
    }

    Value* header(Value& root) {
        next();
        const bool array = peek() == '[';
        if (array) next();
        std::vector<std::string> path;
        for (;;) {
            skip_space();
            path.push_back(parse_key());
            skip_space();
            if (peek() == '.') { next(); continue; }
            break;
        }
        expect(']');
        if (array) expect(']');
        end_of_line();

        Value* node = &root;
        for (std::size_t n = 0; n < path.size(); ++n) {
            const bool last = n + 1 == path.size();
            Value* child = node->get(path[n]);
            if (last && array) {
                if (!child) {
                    node->table.emplace_back(path[n], Value{});
                    child = &node->table.back().second;
                    child->kind = Value::Kind::Array;
                }
                if (child->kind != Value::Kind::Array) fail("'" + path[n] + "' is not an array of tables");
                Value element;
                element.line = line_;
                child->array.push_back(std::move(element));
                return &child->array.back();
            }
            if (!child) {
                node->table.emplace_back(path[n], Value{});
                child = &node->table.back().second;
            } else if (last) {
                fail("table '" + path[n] + "' defined twice");
            }
            if (child->kind == Value::Kind::Array) {
                if (child->array.empty()) fail("empty array of tables");
                child = &child->array.back();  // [a.b] inside the latest [[a]]
            }
            if (child->kind != Value::Kind::Table) fail("'" + path[n] + "' is not a table");
            node = child;
        }
        return node;
    }

    std::string_view s_;
    std::size_t i_ = 0;
    int line_ = 1;
};

}  // namespace

Value parse(std::string_view text) { return Parser(text).run(); }

}  // namespace proxy::toml
