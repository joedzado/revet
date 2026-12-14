#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Models for tests/test_sqlite_models.cpp: the generator runs on this directory at build time.
struct [[revet::model]] Item {
    int64_t id;
    std::string title;
    std::optional<double> price;
    std::vector<std::string> tags;
};

struct [[revet::model]] Counts {
    uint32_t count;
    uint32_t max_allowed;
};

struct [[revet::model]] User {
    std::string id;
    std::string name;
    std::string email;
    std::optional<std::string> role;
};

struct [[revet::model]] Flags {
    bool on;
    float ratio;
    int n;
    double total;
    std::optional<int> maybe;
    std::optional<bool> ok;
};

struct [[revet::model]] Line {
    std::vector<std::string> notes;
    int qty;
};
