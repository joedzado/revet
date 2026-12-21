#pragma once
#include <cstdint>
#include <string>
// Every field here must reach the generated code, in this order.
struct [[revet::model]] Fields {
    std::string id; // trailing comment; with a semicolon
    std::string name; /* block { comment } */
    // struct [[revet::model]] Commented { int gone; };
    int count{0};
    std::string label = "a;b}{\"//";
    [[maybe_unused]] bool on = true;
    static constexpr int k_limit = 3;
    auto total() const -> int { return count; }
    bool operator==(const Fields&) const = default;
    int64_t last;
};
