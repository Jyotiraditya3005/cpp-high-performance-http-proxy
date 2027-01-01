#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// A small TOML subset: [tables], [[arrays of tables]], nested headers, strings, integers,
// floats, booleans and (multi-line) arrays. No inline tables, dotted keys or dates.
namespace proxy::toml {

struct ParseError : std::runtime_error {
    ParseError(int line, const std::string& message)
        : std::runtime_error("line " + std::to_string(line) + ": " + message) {}
};

struct Value {
    enum class Kind { String, Int, Float, Bool, Array, Table } kind = Kind::Table;
    std::string str;
    std::int64_t integer = 0;
    double real = 0;
    bool boolean = false;
    std::vector<Value> array;
    std::vector<std::pair<std::string, Value>> table;  // insertion order
    int line = 0;

    // std::pair<std::string, Value> is an incomplete type inside Value's own definition, which the
    // standard only tolerates for std::vector<Value> itself. Defining the special members in
    // toml.cpp (where Value is complete) keeps this portable; g++ accepted it, clang did not.
    Value();
    ~Value();
    Value(const Value&);
    Value(Value&&) noexcept;
    Value& operator=(const Value&);
    Value& operator=(Value&&) noexcept;

    Value* get(std::string_view key);
    const Value* get(std::string_view key) const;
};

Value parse(std::string_view text);  // returns the root table

}  // namespace proxy::toml
