#include <array>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <revet/json.hpp>
#include <simdjson.h>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace revet::json {

namespace simdjson_types {

static_assert(sizeof(simdjson::dom::element) == sizeof(std::array<std::uint64_t, 2>),
              "simdjson::dom::element size mismatch");
static_assert(alignof(simdjson::dom::element) <= alignof(std::array<std::uint64_t, 2>),
              "simdjson::dom::element alignment mismatch");
static_assert(std::is_trivially_copyable_v<simdjson::dom::element>,
              "simdjson::dom::element must be trivially copyable");

namespace {

constexpr std::size_t kMaxThreadParsers = 4;

auto parser_pool() -> std::vector<std::unique_ptr<simdjson::dom::parser>>& {
    thread_local std::vector<std::unique_ptr<simdjson::dom::parser>> pool;
    return pool;
}

auto acquire_parser() -> std::unique_ptr<simdjson::dom::parser> {
    auto& pool = parser_pool();
    if (!pool.empty()) {
        auto p = std::move(pool.back());
        pool.pop_back();
        return p;
    }
    return std::make_unique<simdjson::dom::parser>();
}

void release_parser(std::unique_ptr<simdjson::dom::parser> p) noexcept {
    if (!p) {
        return;
    }
    try {
        auto& pool = parser_pool();
        if (pool.size() < kMaxThreadParsers) {
            pool.push_back(std::move(p));
        }
    } catch (...) { // NOLINT(bugprone-empty-catch): noexcept destructor path drops parser on OOM
    }
}

auto pack_elem(const simdjson::dom::element& e) noexcept -> std::array<std::uint64_t, 2> {
    std::array<std::uint64_t, 2> raw{};
    std::memcpy(raw.data(), &e, sizeof(e));
    return raw;
}

auto unpack_elem(const std::array<std::uint64_t, 2>& raw) noexcept -> simdjson::dom::element {
    simdjson::dom::element e{};
    std::memcpy(&e, raw.data(), sizeof(e));
    return e;
}

} // namespace

struct DocumentImpl {
    std::unique_ptr<simdjson::dom::parser> parser;
    simdjson::padded_string buf; // must outlive root — element holds pointers into this
    simdjson::dom::element root;

    explicit DocumentImpl(std::string_view json_str) : parser(acquire_parser()), buf(json_str.data(), json_str.size()) {
        auto parse_result = parser->parse(buf);
        if (parse_result.error() != simdjson::error_code::SUCCESS) {
            release_parser(std::move(parser));
            throw ParseError("JSON parse error");
        }
        root = parse_result.value();
    }

    ~DocumentImpl() {
        release_parser(std::move(parser));
    }

    DocumentImpl(const DocumentImpl&) = delete;
    auto operator=(const DocumentImpl&) -> DocumentImpl& = delete;
    DocumentImpl(DocumentImpl&&) = delete;
    auto operator=(DocumentImpl&&) -> DocumentImpl& = delete;
};

} // namespace simdjson_types

Value::Value(std::array<std::uint64_t, 2> elem, std::shared_ptr<simdjson_types::DocumentImpl> doc) noexcept
    : elem_(elem), doc_(std::move(doc)) {}

auto Value::at(std::string_view key) -> Value {
    if (!doc_) {
        throw ParseError(std::format("Field not found: {}", key));
    }
    const auto elem = simdjson_types::unpack_elem(elem_);
    auto field = elem.at_key(key);
    if (field.error() != 0U) {
        throw ParseError(std::format("Field not found: {}", key));
    }
    return {simdjson_types::pack_elem(field.value()), doc_};
}

auto Value::at(size_t index) -> Value {
    if (!doc_) {
        throw ParseError("Array index out of bounds");
    }
    const auto elem = simdjson_types::unpack_elem(elem_);
    auto item = elem.at(index);
    if (item.error() != 0U) {
        throw ParseError("Array index out of bounds");
    }
    return {simdjson_types::pack_elem(item.value()), doc_};
}

auto Value::try_at(std::string_view key, Value& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    const auto elem = simdjson_types::unpack_elem(elem_);
    simdjson::dom::element val;
    if (elem.at_key(key).get(val) != simdjson::SUCCESS) {
        return false;
    }
    out = Value(simdjson_types::pack_elem(val), doc_);
    return true;
}

auto Value::try_convert(std::string& out) -> bool {
    if (!doc_) {
        return false;
    }
    std::string_view sv;
    if (simdjson_types::unpack_elem(elem_).get_string().get(sv) != simdjson::SUCCESS) {
        return false;
    }
    out.assign(sv.data(), sv.size());
    return true;
}

auto Value::try_convert(std::string_view& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    return simdjson_types::unpack_elem(elem_).get_string().get(out) == simdjson::SUCCESS;
}

auto Value::try_convert(int32_t& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    int64_t val = 0;
    if (simdjson_types::unpack_elem(elem_).get_int64().get(val) != simdjson::SUCCESS) {
        return false;
    }
    if (val < std::numeric_limits<int32_t>::min() || val > std::numeric_limits<int32_t>::max()) {
        return false;
    }
    out = static_cast<int32_t>(val);
    return true;
}

auto Value::try_convert(int64_t& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    return simdjson_types::unpack_elem(elem_).get_int64().get(out) == simdjson::SUCCESS;
}

auto Value::try_convert(uint32_t& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    uint64_t val = 0;
    if (simdjson_types::unpack_elem(elem_).get_uint64().get(val) != simdjson::SUCCESS) {
        return false;
    }
    if (val > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    out = static_cast<uint32_t>(val);
    return true;
}

auto Value::try_convert(uint64_t& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    return simdjson_types::unpack_elem(elem_).get_uint64().get(out) == simdjson::SUCCESS;
}

auto Value::try_convert(float& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    double val = 0;
    if (simdjson_types::unpack_elem(elem_).get_double().get(val) != simdjson::SUCCESS) {
        return false;
    }
    out = static_cast<float>(val);
    return true;
}

auto Value::try_convert(double& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    return simdjson_types::unpack_elem(elem_).get_double().get(out) == simdjson::SUCCESS;
}

auto Value::try_convert(bool& out) noexcept -> bool {
    if (!doc_) {
        return false;
    }
    return simdjson_types::unpack_elem(elem_).get_bool().get(out) == simdjson::SUCCESS;
}

Value::operator std::string() {
    std::string out;
    if (!try_convert(out)) {
        throw ParseError("Expected string");
    }
    return out;
}

Value::operator std::string_view() {
    std::string_view out;
    if (!try_convert(out)) {
        throw ParseError("Expected string");
    }
    return out;
}

Value::operator int32_t() {
    int64_t val = 0;
    if (!doc_ || simdjson_types::unpack_elem(elem_).get_int64().get(val) != simdjson::SUCCESS) {
        throw ParseError("Expected integer");
    }
    if (val < std::numeric_limits<int32_t>::min() || val > std::numeric_limits<int32_t>::max()) {
        throw ParseError("Integer out of int32_t range");
    }
    return static_cast<int32_t>(val);
}

Value::operator int64_t() {
    int64_t out = 0;
    if (!try_convert(out)) {
        throw ParseError("Expected integer");
    }
    return out;
}

Value::operator uint32_t() {
    uint64_t val = 0;
    if (!doc_ || simdjson_types::unpack_elem(elem_).get_uint64().get(val) != simdjson::SUCCESS) {
        throw ParseError("Expected unsigned integer");
    }
    if (val > std::numeric_limits<uint32_t>::max()) {
        throw ParseError("Unsigned integer out of uint32_t range");
    }
    return static_cast<uint32_t>(val);
}

Value::operator uint64_t() {
    uint64_t out = 0;
    if (!try_convert(out)) {
        throw ParseError("Expected unsigned integer");
    }
    return out;
}

Value::operator float() {
    float out = 0;
    if (!try_convert(out)) {
        throw ParseError("Expected floating point");
    }
    return out;
}

Value::operator double() {
    double out = 0;
    if (!try_convert(out)) {
        throw ParseError("Expected floating point");
    }
    return out;
}

Value::operator bool() {
    bool out = false;
    if (!try_convert(out)) {
        throw ParseError("Expected boolean");
    }
    return out;
}

auto Value::has(std::string_view key) -> bool {
    if (!doc_) {
        return false;
    }
    const auto field = simdjson_types::unpack_elem(elem_).at_key(key);
    return field.error() == 0U;
}

auto Value::is_null() -> bool {
    return !doc_ || simdjson_types::unpack_elem(elem_).is_null();
}

auto Value::get_array_elements() -> std::vector<Value> {
    if (!doc_) {
        throw ParseError("Expected array");
    }
    auto arr = simdjson_types::unpack_elem(elem_).get_array();
    if (arr.error() != 0U) {
        throw ParseError("Expected array");
    }
    std::vector<Value> result;
    result.reserve(arr.value().size());
    for (const auto elem : arr.value()) {
        result.push_back(Value(simdjson_types::pack_elem(elem), doc_));
    }
    return result;
}

Document::Document(std::string_view json_str) : impl_(std::make_shared<simdjson_types::DocumentImpl>(json_str)) {}

Document::~Document() = default;

auto Document::root() -> Value {
    return {simdjson_types::pack_elem(impl_->root), impl_};
}

auto Document::at(std::string_view key) -> Value {
    return root().at(key);
}

auto Document::operator[](std::string_view key) -> Value {
    return at(key);
}

} // namespace revet::json

namespace web::ws::detail {

// Declared in websocket.hpp; defined here so simdjson.h stays out of headers.
auto utf8_valid(std::string_view s) noexcept -> bool {
    return simdjson::validate_utf8(s);
}

} // namespace web::ws::detail
