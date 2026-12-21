// Auto-generated — do not edit
#pragma once
#include <revet/json.hpp>
#include <charconv>
#include <string>
#include <string_view>
#include <vector>
#include <optional>
#include <cstdio>
#include <cstddef>
#include <stdexcept>
#include <utility>

#include "../../models/create_user.hpp"
#include "../../models/fields.hpp"
#include "../../models/nested.hpp"
#include "../../models/session.hpp"
#include "../../models/user.hpp"
#include "../../app/apis/usgs.hpp"

namespace revet::json {

namespace detail {
inline std::string quote(std::string_view s) { return ::revet::json::quote(s); }

// Readers for one column of a result row (db::sqlite::Columns or db::postgres::Columns). Each
// gives what the conversion in from_row gives for the same cell, and takes a stored number
// directly when that is the same value.
template<typename C> void need_columns(const C& c, std::size_t needed, const char* model) {
    if (c.size() < needed) {
        throw std::runtime_error("db: query returned " + std::to_string(c.size()) + " columns, " + model +
                                 " reads " + std::to_string(needed));
    }
}
// A stored number the field cannot hold is an error; a plain conversion would give another number.
template<typename T> T narrow(long long v) {
    if (!std::in_range<T>(v)) {
        throw std::out_of_range("db: " + std::to_string(v) + " does not fit the model's field");
    }
    return static_cast<T>(v);
}
template<typename C> long long col_llong(const C& c, std::size_t i) {
    if (const auto v = c.integer(i)) return *v;
    return std::stoll(std::string(c.text(i)));
}
template<typename C> unsigned long long col_ullong(const C& c, std::size_t i) {
    if (const auto v = c.integer(i); v && *v >= 0) return static_cast<unsigned long long>(*v);
    return std::stoull(std::string(c.text(i)));
}
template<typename C> float col_float(const C& c, std::size_t i) {
    if (const auto v = c.real(i)) return static_cast<float>(*v);
    return std::stof(std::string(c.text(i)));
}
template<typename C> double col_double(const C& c, std::size_t i) {
    if (const auto v = c.real(i)) return *v;
    return std::stod(std::string(c.text(i)));
}
template<typename C> bool col_bool(const C& c, std::size_t i) {
    if (const auto v = c.integer(i)) return *v == 1;
    const auto t = c.text(i);
    return t == "1" || t == "true" || t == "t";
}

template<typename T>
inline void append_int(std::string& out, T v) {
    char buf[32]{};
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) {
        out.append(buf, static_cast<std::size_t>(ptr - buf));
    }
}
} // namespace detail

template<typename T> T from_json_value(Value& v);
template<typename T> T from_json(Document& doc);
template<typename T> std::string to_json(const T& val);
template<typename T> T from_row(const std::vector<std::string>& r);
// from_columns<T>{}(row) reads a T from a result row in place; db.query_map takes it as its function.
template<typename T> struct from_columns;

// CreateUser — from create_user.hpp
template<> inline CreateUser from_json_value<CreateUser>([[maybe_unused]] Value& v) {
    CreateUser out{};
    out.name = static_cast<std::string>(v.at("name"));
    out.email = static_cast<std::string>(v.at("email"));
    out.role = ([&]() -> std::optional<std::string> { revet::json::Value _f; return (v.try_at("role", _f) && !_f.is_null()) ? std::optional<std::string>(static_cast<std::string>(_f)) : std::nullopt; })();
    return out;
}

template<> inline CreateUser from_json<CreateUser>([[maybe_unused]] Document& doc) {
    auto root = doc.root();
    return from_json_value<CreateUser>(root);
}

template<> inline CreateUser from_row<CreateUser>([[maybe_unused]] const std::vector<std::string>& r) {
    CreateUser out{};
    out.name = r[0];
    out.email = r[1];
    out.role = (r[2].empty() ? std::optional<std::string>{} : std::optional<std::string>(r[2]));
    return out;
}

template<> struct from_columns<CreateUser> {
    template<typename C> CreateUser operator()([[maybe_unused]] const C& c) const {
        detail::need_columns(c, 3, "CreateUser");
        CreateUser out{};
        out.name = std::string(c.text(0));
        out.email = std::string(c.text(1));
        out.role = (c.empty(2) ? std::optional<std::string>{} : std::optional<std::string>(std::string(c.text(2))));
        return out;
    }
};

template<> inline std::string to_json<CreateUser>([[maybe_unused]] const CreateUser& val) {
    std::string out = "{";
    out += "\"name\":";
    revet::json::append_quoted(out, val.name);
    out += ",\"email\":";
    revet::json::append_quoted(out, val.email);
    out += ",\"role\":";
    if (val.role.has_value()) {
        revet::json::append_quoted(out, (*val.role));
    } else {
        out += "null";
    }
    out += "}";
    return out;
}

// Fields — from fields.hpp
template<> inline Fields from_json_value<Fields>([[maybe_unused]] Value& v) {
    Fields out{};
    out.id = static_cast<std::string>(v.at("id"));
    out.name = static_cast<std::string>(v.at("name"));
    out.count = static_cast<int>(v.at("count"));
    out.label = static_cast<std::string>(v.at("label"));
    out.on = static_cast<bool>(v.at("on"));
    out.last = static_cast<int64_t>(v.at("last"));
    return out;
}

template<> inline Fields from_json<Fields>([[maybe_unused]] Document& doc) {
    auto root = doc.root();
    return from_json_value<Fields>(root);
}

template<> inline Fields from_row<Fields>([[maybe_unused]] const std::vector<std::string>& r) {
    Fields out{};
    out.id = r[0];
    out.name = r[1];
    out.count = detail::narrow<int>(std::stoll(r[2]));
    out.label = r[3];
    out.on = (r[4] == "1" || r[4] == "true" || r[4] == "t");
    out.last = static_cast<int64_t>(std::stoll(r[5]));
    return out;
}

template<> struct from_columns<Fields> {
    template<typename C> Fields operator()([[maybe_unused]] const C& c) const {
        detail::need_columns(c, 6, "Fields");
        Fields out{};
        out.id = std::string(c.text(0));
        out.name = std::string(c.text(1));
        out.count = detail::narrow<int>(detail::col_llong(c, 2));
        out.label = std::string(c.text(3));
        out.on = detail::col_bool(c, 4);
        out.last = static_cast<int64_t>(detail::col_llong(c, 5));
        return out;
    }
};

template<> inline std::string to_json<Fields>([[maybe_unused]] const Fields& val) {
    std::string out = "{";
    out += "\"id\":";
    revet::json::append_quoted(out, val.id);
    out += ",\"name\":";
    revet::json::append_quoted(out, val.name);
    out += ",\"count\":";
    revet::json::detail::append_int(out, val.count);
    out += ",\"label\":";
    revet::json::append_quoted(out, val.label);
    out += ",\"on\":";
    out += (val.on) ? "true" : "false";
    out += ",\"last\":";
    revet::json::detail::append_int(out, val.last);
    out += "}";
    return out;
}

// shop::catalog::Item — from nested.hpp
template<> inline shop::catalog::Item from_json_value<shop::catalog::Item>([[maybe_unused]] Value& v) {
    shop::catalog::Item out{};
    out.id = static_cast<int64_t>(v.at("id"));
    out.title = static_cast<std::string>(v.at("title"));
    out.price = ([&]() -> std::optional<double> { revet::json::Value _f; return (v.try_at("price", _f) && !_f.is_null()) ? std::optional<double>(static_cast<double>(_f)) : std::nullopt; })();
    out.tags = (v.at("tags")).operator std::vector<std::string>();
    out.active = static_cast<bool>(v.at("active"));
    return out;
}

template<> inline shop::catalog::Item from_json<shop::catalog::Item>([[maybe_unused]] Document& doc) {
    auto root = doc.root();
    return from_json_value<shop::catalog::Item>(root);
}

template<> inline shop::catalog::Item from_row<shop::catalog::Item>([[maybe_unused]] const std::vector<std::string>& r) {
    shop::catalog::Item out{};
    out.id = static_cast<int64_t>(std::stoll(r[0]));
    out.title = r[1];
    out.price = (r[2].empty() ? std::optional<double>{} : std::optional<double>(std::stod(r[2])));
    out.tags = std::vector<std::string>{};
    out.active = (r[4] == "1" || r[4] == "true" || r[4] == "t");
    return out;
}

template<> struct from_columns<shop::catalog::Item> {
    template<typename C> shop::catalog::Item operator()([[maybe_unused]] const C& c) const {
        detail::need_columns(c, 5, "shop::catalog::Item");
        shop::catalog::Item out{};
        out.id = static_cast<int64_t>(detail::col_llong(c, 0));
        out.title = std::string(c.text(1));
        out.price = (c.empty(2) ? std::optional<double>{} : std::optional<double>(detail::col_double(c, 2)));
        out.tags = std::vector<std::string>{};
        out.active = detail::col_bool(c, 4);
        return out;
    }
};

template<> inline std::string to_json<shop::catalog::Item>([[maybe_unused]] const shop::catalog::Item& val) {
    std::string out = "{";
    out += "\"id\":";
    revet::json::detail::append_int(out, val.id);
    out += ",\"title\":";
    revet::json::append_quoted(out, val.title);
    out += ",\"price\":";
    if (val.price.has_value()) {
        revet::json::append_number(out, static_cast<double>((*val.price)));
    } else {
        out += "null";
    }
    out += ",\"tags\":";
    out += "[";
    {
        bool first = true;
        for (auto const& _elem : val.tags) {
            if (!first) out += ",";
            first = false;
        revet::json::append_quoted(out, _elem);
        }
    }
    out += "]";
    out += ",\"active\":";
    out += (val.active) ? "true" : "false";
    out += "}";
    return out;
}

// shop::catalog::inner::LineItem — from nested.hpp
template<> inline shop::catalog::inner::LineItem from_json_value<shop::catalog::inner::LineItem>([[maybe_unused]] Value& v) {
    shop::catalog::inner::LineItem out{};
    out.item = static_cast<Item>(v.at("item"));
    out.qty = static_cast<int>(v.at("qty"));
    return out;
}

template<> inline shop::catalog::inner::LineItem from_json<shop::catalog::inner::LineItem>([[maybe_unused]] Document& doc) {
    auto root = doc.root();
    return from_json_value<shop::catalog::inner::LineItem>(root);
}

template<> inline shop::catalog::inner::LineItem from_row<shop::catalog::inner::LineItem>([[maybe_unused]] const std::vector<std::string>& r) {
    shop::catalog::inner::LineItem out{};
    out.item = Item{};
    out.qty = detail::narrow<int>(std::stoll(r[1]));
    return out;
}

template<> struct from_columns<shop::catalog::inner::LineItem> {
    template<typename C> shop::catalog::inner::LineItem operator()([[maybe_unused]] const C& c) const {
        detail::need_columns(c, 2, "shop::catalog::inner::LineItem");
        shop::catalog::inner::LineItem out{};
        out.item = Item{};
        out.qty = detail::narrow<int>(detail::col_llong(c, 1));
        return out;
    }
};

template<> inline std::string to_json<shop::catalog::inner::LineItem>([[maybe_unused]] const shop::catalog::inner::LineItem& val) {
    std::string out = "{";
    out += "\"item\":";
    revet::json::detail::append_int(out, val.item);
    out += ",\"qty\":";
    revet::json::detail::append_int(out, val.qty);
    out += "}";
    return out;
}

// User — from user.hpp
template<> inline User from_json_value<User>([[maybe_unused]] Value& v) {
    User out{};
    out.id = static_cast<std::string>(v.at("id"));
    out.name = static_cast<std::string>(v.at("name"));
    out.email = static_cast<std::string>(v.at("email"));
    out.role = ([&]() -> std::optional<std::string> { revet::json::Value _f; return (v.try_at("role", _f) && !_f.is_null()) ? std::optional<std::string>(static_cast<std::string>(_f)) : std::nullopt; })();
    return out;
}

template<> inline User from_json<User>([[maybe_unused]] Document& doc) {
    auto root = doc.root();
    return from_json_value<User>(root);
}

template<> inline User from_row<User>([[maybe_unused]] const std::vector<std::string>& r) {
    User out{};
    out.id = r[0];
    out.name = r[1];
    out.email = r[2];
    out.role = (r[3].empty() ? std::optional<std::string>{} : std::optional<std::string>(r[3]));
    return out;
}

template<> struct from_columns<User> {
    template<typename C> User operator()([[maybe_unused]] const C& c) const {
        detail::need_columns(c, 4, "User");
        User out{};
        out.id = std::string(c.text(0));
        out.name = std::string(c.text(1));
        out.email = std::string(c.text(2));
        out.role = (c.empty(3) ? std::optional<std::string>{} : std::optional<std::string>(std::string(c.text(3))));
        return out;
    }
};

template<> inline std::string to_json<User>([[maybe_unused]] const User& val) {
    std::string out = "{";
    out += "\"id\":";
    revet::json::append_quoted(out, val.id);
    out += ",\"name\":";
    revet::json::append_quoted(out, val.name);
    out += ",\"email\":";
    revet::json::append_quoted(out, val.email);
    out += ",\"role\":";
    if (val.role.has_value()) {
        revet::json::append_quoted(out, (*val.role));
    } else {
        out += "null";
    }
    out += "}";
    return out;
}

// usgs_gov::CountResponse — from usgs.hpp
template<> inline usgs_gov::CountResponse from_json_value<usgs_gov::CountResponse>([[maybe_unused]] Value& v) {
    usgs_gov::CountResponse out{};
    out.count = static_cast<uint32_t>(v.at("count"));
    out.maxAllowed = static_cast<uint32_t>(v.at("maxAllowed"));
    return out;
}

template<> inline usgs_gov::CountResponse from_json<usgs_gov::CountResponse>([[maybe_unused]] Document& doc) {
    auto root = doc.root();
    return from_json_value<usgs_gov::CountResponse>(root);
}

template<> inline usgs_gov::CountResponse from_row<usgs_gov::CountResponse>([[maybe_unused]] const std::vector<std::string>& r) {
    usgs_gov::CountResponse out{};
    out.count = detail::narrow<uint32_t>(std::stoll(r[0]));
    out.maxAllowed = detail::narrow<uint32_t>(std::stoll(r[1]));
    return out;
}

template<> struct from_columns<usgs_gov::CountResponse> {
    template<typename C> usgs_gov::CountResponse operator()([[maybe_unused]] const C& c) const {
        detail::need_columns(c, 2, "usgs_gov::CountResponse");
        usgs_gov::CountResponse out{};
        out.count = detail::narrow<uint32_t>(detail::col_llong(c, 0));
        out.maxAllowed = detail::narrow<uint32_t>(detail::col_llong(c, 1));
        return out;
    }
};

template<> inline std::string to_json<usgs_gov::CountResponse>([[maybe_unused]] const usgs_gov::CountResponse& val) {
    std::string out = "{";
    out += "\"count\":";
    revet::json::detail::append_int(out, val.count);
    out += ",\"maxAllowed\":";
    revet::json::detail::append_int(out, val.maxAllowed);
    out += "}";
    return out;
}

} // namespace revet::json
