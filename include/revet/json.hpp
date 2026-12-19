#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "json_write.hpp"

namespace revet::json {

// Exception for JSON errors
class ParseError : public std::runtime_error {
public:
    explicit ParseError(const std::string& msg) : std::runtime_error(msg) {}
};

// Forward declarations - simdjson types not exposed in public API
namespace simdjson_types {
struct DocumentImpl;
} // namespace simdjson_types

// Lightweight value handle storing the 16-byte simdjson::dom::element inline (zero per-Value heap allocation).
class Value {
public:
    Value() = default;
    Value(const Value& other) = default;
    auto operator=(const Value& other) -> Value& = default;
    Value(Value&& other) noexcept = default;
    auto operator=(Value&& other) noexcept -> Value& = default;
    ~Value() = default;

    // Field access by key
    auto at(std::string_view key) -> Value;

    // Array access by index
    auto at(size_t index) -> Value;

    // Non-throwing single-pass field lookup (returns false if not an object or key absent).
    auto try_at(std::string_view key, Value& out) noexcept -> bool;

    // Non-throwing conversions for fast fallback paths.
    auto try_convert(std::string& out) -> bool;
    auto try_convert(std::string_view& out) noexcept -> bool;
    auto try_convert(int32_t& out) noexcept -> bool;
    auto try_convert(int64_t& out) noexcept -> bool;
    auto try_convert(uint32_t& out) noexcept -> bool;
    auto try_convert(uint64_t& out) noexcept -> bool;
    auto try_convert(float& out) noexcept -> bool;
    auto try_convert(double& out) noexcept -> bool;
    auto try_convert(bool& out) noexcept -> bool;

    // Type conversions
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, json values convert to the type they are read into
    operator std::string();
    operator std::string_view();
    // into
    operator int32_t();
    operator int64_t();
    operator uint32_t();
    operator uint64_t();
    operator float();
    operator double();
    operator bool();

    // Optional conversions
    template<typename T>
    operator std::optional<T>() {
        if (is_null()) {
            return std::nullopt;
        }
        if constexpr (requires(T& v) { this->try_convert(v); }) {
            T out{};
            if (try_convert(out)) {
                return std::optional<T>(std::move(out));
            }
            return std::nullopt;
        } else {
            try {
                return std::optional<T>(static_cast<T>(*this));
            } catch (...) {
                return std::nullopt;
            }
        }
    }

    // Array conversion
    template<typename T>
    operator std::vector<T>() {
        // NOLINTEND(*-explicit-constructor)
        std::vector<T> result;
        if constexpr (requires(std::vector<T>& out) { this->read_array_into(out); }) {
            read_array_into(result);
            return result;
        } else {
            auto elems = get_array_elements();
            result.reserve(elems.size());
            for (auto& e : elems) {
                result.push_back(static_cast<T>(e));
            }
            return result;
        }
    }

    // Check if field exists
    auto has(std::string_view key) -> bool;

    // The field converted to T, or `fallback` if it is missing, null, or the wrong type.
    // Performs a single DOM lookup and zero exception throws for primitive types.
    template<typename T>
    auto get(std::string_view key, T fallback = T{}) -> T {
        Value v;
        if (!try_at(key, v) || v.is_null()) {
            return fallback;
        }
        if constexpr (requires(T& out) { v.try_convert(out); }) {
            T out{};
            if (v.try_convert(out)) {
                return out;
            }
            return fallback;
        } else {
            try {
                return static_cast<T>(v);
            } catch (...) {
                return fallback;
            }
        }
    }
    auto get(std::string_view key, const char* fallback) -> std::string {
        Value v;
        if (!try_at(key, v) || v.is_null()) {
            return fallback != nullptr ? std::string(fallback) : std::string{};
        }
        std::string out;
        if (v.try_convert(out)) {
            return out;
        }
        return fallback != nullptr ? std::string(fallback) : std::string{};
    }

    // Check if null
    auto is_null() -> bool;

private:
    friend class Document;

    std::array<std::uint64_t, 2> elem_{};
    std::shared_ptr<simdjson_types::DocumentImpl> doc_;

    Value(std::array<std::uint64_t, 2> elem, std::shared_ptr<simdjson_types::DocumentImpl> doc) noexcept;

    auto get_array_elements() -> std::vector<Value>;
    void read_array_into(std::vector<std::string>& out);
    void read_array_into(std::vector<std::string_view>& out);
    void read_array_into(std::vector<int32_t>& out);
    void read_array_into(std::vector<int64_t>& out);
    void read_array_into(std::vector<uint32_t>& out);
    void read_array_into(std::vector<uint64_t>& out);
    void read_array_into(std::vector<float>& out);
    void read_array_into(std::vector<double>& out);
    void read_array_into(std::vector<bool>& out);
};

// Parse JSON string — move-only
class Document {
public:
    explicit Document(std::string_view json_str);
    ~Document();
    Document(Document&&) noexcept = default;
    auto operator=(Document&&) noexcept -> Document& = default;
    Document(const Document&) = delete;
    auto operator=(const Document&) -> Document& = delete;

    auto root() -> Value;

    auto at(std::string_view key) -> Value;
    auto operator[](std::string_view key) -> Value;

private:
    std::shared_ptr<simdjson_types::DocumentImpl> impl_;
};

} // namespace revet::json
