// [[revet::model]] structs -> models.hpp (from_json / from_row / to_json).
#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <ranges>

#include "common.hpp"

namespace revet::codegen {
namespace {

// `[[revet::model]] struct Name { ... };` or `struct [[revet::model]] Name { ... };`
// Capture 1 = name. The match ends at the opening brace; body_at() reads the rest.
constexpr auto find_models = ctre::search_all<
    R"RE((?:\[\[\s*revet::model(?:\s*\(\s*[^)]*\s*\))?\s*\]\]\s*struct|struct\s*\[\[\s*revet::model(?:\s*\(\s*[^)]*\s*\))?\s*\]\]))RE"
    R"RE(\s+(\w+)\s*\{)RE">;

struct Field {
    std::string type;
    std::string name;
};

struct Model {
    std::string src_file;
    std::string qualified;
    std::vector<Field> fields;
};

// The position just past the string or character literal that opens at `at`.
auto skip_literal(std::string_view text, size_t at) -> size_t {
    const char quote = text.at(at++);
    while (at < text.size() && text.at(at) != quote) {
        at += text.at(at) == '\\' ? 2 : 1;
    }
    return std::min(at + 1, text.size());
}

// Whether a quote at `at` opens a literal; in 1'000 it separates digits.
auto opens_literal(std::string_view text, size_t at) -> bool {
    return text.at(at) == '"' ||
           (text.at(at) == '\'' && (at == 0 || std::isalnum(static_cast<unsigned char>(text.at(at - 1))) == 0));
}

// The source with every comment replaced by a space.
auto strip_comments(std::string_view text) -> std::string {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const std::string_view rest = text.substr(i);
        if (rest.starts_with("//")) {
            i = std::min(text.find('\n', i), text.size());
            out += ' ';
        } else if (rest.starts_with("/*")) {
            const size_t close = text.find("*/", i + 2);
            i = close == std::string_view::npos ? text.size() : close + 2;
            out += ' ';
        } else {
            const size_t next = opens_literal(text, i) ? skip_literal(text, i) : i + 1;
            out += text.substr(i, next - i);
            i = next;
        }
    }
    return out;
}

// The text from `open` (just past a '{') to its matching '}'.
auto body_at(std::string_view text, size_t open, const std::string& model) -> std::string_view {
    int depth = 1;
    size_t i = open;
    while (i < text.size()) {
        const char c = text.at(i);
        if (opens_literal(text, i)) {
            i = skip_literal(text, i);
            continue;
        }
        depth += c == '{' ? 1 : 0;
        depth -= c == '}' ? 1 : 0;
        if (depth == 0) {
            return text.substr(open, i - open);
        }
        ++i;
    }
    throw GenError(cat("models: ", model, ": no closing brace"));
}

// One member declaration, up to its initializer or function body.
struct Member {
    std::string head;
    bool function = false; // a '(' comes before any initializer
};

// Splits a struct body into its member declarations. A function body needs no ';' after it.
auto members_of(std::string_view body) -> std::vector<Member> {
    std::vector<Member> members;
    Member current;
    int depth = 0;
    bool in_head = true;
    const auto finish = [&] -> void {
        current.head = collapse_ws(strip(current.head));
        if (!current.head.empty()) {
            members.push_back(std::move(current));
        }
        current = {};
        in_head = true;
    };
    size_t i = 0;
    while (i < body.size()) {
        const char c = body.at(i);
        const size_t next = opens_literal(body, i) ? skip_literal(body, i) : i + 1;
        if (depth == 0 && c == ';') {
            finish();
            i = next;
            continue;
        }
        if (depth == 0 && c == '(' && in_head) {
            current.function = true;
        }
        if (depth == 0 && (c == '=' || c == '{') && !current.function && !current.head.contains("operator")) {
            in_head = false;
        }
        if (in_head) {
            current.head += body.substr(i, next - i);
        }
        depth += c == '{' ? 1 : 0;
        depth -= c == '}' ? 1 : 0;
        if (depth == 0 && c == '}' && current.function) {
            finish();
        }
        i = next;
    }
    finish();
    return members;
}

// The fields, in order. A member that is neither a field nor something known to hold no data is an error:
// leaving it out would shift every column after it.
auto parse_fields(std::string_view body, const std::string& model) -> std::vector<Field> {
    std::vector<Field> fields;
    for (const Member& member : members_of(body)) {
        std::string head = member.head;
        while (head.starts_with("[[") && head.contains("]]")) {
            head = strip(head.substr(head.find("]]") + 2));
        }
        if (member.function ||
            ctre::search<R"RE(\b(?:static|using|typedef|friend|struct|class|enum|template)\b)RE">(head)) {
            continue;
        }
        const auto m = ctre::match<R"RE(([\w:<>,\s]+?)\s+(\w+))RE">(head);
        // A comma outside <...> declares two members at once.
        const std::string type = m ? strip(m.get<1>().to_view()) : std::string{};
        int angle = 0;
        const bool two = std::ranges::any_of(type, [&](char c) -> bool {
            angle += c == '<' ? 1 : 0;
            angle -= c == '>' ? 1 : 0;
            return c == ',' && angle == 0;
        });
        if (!m || two) {
            throw GenError(cat("models: ", model, ": cannot read field '", head, "'"));
        }
        fields.push_back({.type = type, .name = m.get<2>().to_string()});
    }
    return fields;
}

// Namespace that encloses `pos`: a brace-depth walk over the prefix.
auto ns_at(const std::string& content, size_t pos) -> std::string {
    struct Frame {
        std::string name;
        int depth;
    };
    std::vector<Frame> stack;
    int depth = 0;
    size_t i = 0;
    const auto is_word = [](char c) -> bool { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    while (i < pos) {
        if (content.compare(i, 9, "namespace") == 0 && (i == 0 || !is_word(content.at(i - 1)))) {
            if (const auto m =
                    ctre::starts_with<R"RE(namespace\s+([\w:]+)\s*\{)RE">(std::string_view(content).substr(i))) {
                ++depth;
                stack.push_back({.name = m.get<1>().to_string(), .depth = depth});
                i += m.get<0>().size();
                continue;
            }
        }
        const char ch = content.at(i);
        if (ch == '{') {
            ++depth;
        } else if (ch == '}') {
            --depth;
            while (!stack.empty() && stack.back().depth > depth) {
                stack.pop_back();
            }
        }
        ++i;
    }
    return join(stack | std::views::transform(&Frame::name) | std::ranges::to<Lines>(), "::");
}

auto is_optional(const std::string& t) -> bool {
    return starts_with(t, "std::optional<");
}
auto is_vector(const std::string& t) -> bool {
    return starts_with(t, "std::vector<");
}

auto inner_type(const std::string& t) -> std::string {
    const size_t lt = t.find('<');
    const size_t gt = t.rfind('>');
    return strip(t.substr(lt + 1, gt - lt - 1));
}

auto deser_expr(const std::string& ftype, const std::string& value_expr) -> std::string {
    if (is_optional(ftype)) {
        const std::string inner = inner_type(ftype);
        if (const auto km = ctre::search<R"RE(\.at\("([^"]+)"\)$)RE">(value_expr)) {
            const std::string key = km.get<1>().to_string();
            const std::string base = value_expr.substr(0, value_expr.rfind(".at("));
            return cat("([&]() -> std::optional<", inner, "> { revet::json::Value _f; return (", base, ".try_at(\"",
                       key, "\", _f) && !_f.is_null()) ? std::optional<", inner, ">(static_cast<", inner,
                       ">(_f)) : std::nullopt; })()");
        }
    }
    if (is_vector(ftype)) {
        return cat("(", value_expr, ").operator std::vector<", inner_type(ftype), ">()");
    }
    return cat("static_cast<", ftype, ">(", value_expr, ")");
}

auto row_expr(const std::string& ftype, const std::string& cell) -> std::string {
    if (ftype == "std::string" || ftype == "std::string_view") {
        return cell;
    }
    if (ftype == "bool") {
        return cat("(", cell, " == \"1\" || ", cell, " == \"true\" || ", cell, " == \"t\")");
    }
    if (ftype == "float") {
        return cat("std::stof(", cell, ")");
    }
    if (ftype == "double") {
        return cat("std::stod(", cell, ")");
    }
    if (ftype == "int" || ftype == "int32_t" || ftype == "uint32_t" || ftype == "short") {
        return cat("detail::narrow<", ftype, ">(std::stoll(", cell, "))");
    }
    if (ftype == "int64_t" || ftype == "long" || ftype == "long long") {
        return cat("static_cast<", ftype, ">(std::stoll(", cell, "))");
    }
    if (ftype == "uint64_t" || ftype == "size_t" || ftype == "std::size_t") {
        return cat("static_cast<", ftype, ">(std::stoull(", cell, "))");
    }
    if (is_optional(ftype)) {
        const std::string inner = inner_type(ftype);
        return cat("(", cell, ".empty() ? std::optional<", inner, ">{} : std::optional<", inner, ">(",
                   row_expr(inner, cell), "))");
    }
    return cat(ftype, "{}");
}

// As row_expr, reading column `idx` of the row `c` in place instead of its text copy.
auto column_expr(const std::string& ftype, const std::string& idx) -> std::string {
    std::string text = cat("c.text(", idx, ")");
    if (ftype == "std::string") {
        return cat("std::string(", text, ")");
    }
    if (ftype == "std::string_view") {
        return text;
    }
    if (ftype == "bool") {
        return cat("detail::col_bool(c, ", idx, ")");
    }
    if (ftype == "float") {
        return cat("detail::col_float(c, ", idx, ")");
    }
    if (ftype == "double") {
        return cat("detail::col_double(c, ", idx, ")");
    }
    if (ftype == "int" || ftype == "int32_t" || ftype == "uint32_t" || ftype == "short") {
        return cat("detail::narrow<", ftype, ">(detail::col_llong(c, ", idx, "))");
    }
    if (ftype == "int64_t" || ftype == "long" || ftype == "long long") {
        return cat("static_cast<", ftype, ">(detail::col_llong(c, ", idx, "))");
    }
    if (ftype == "uint64_t" || ftype == "size_t" || ftype == "std::size_t") {
        return cat("static_cast<", ftype, ">(detail::col_ullong(c, ", idx, "))");
    }
    if (is_optional(ftype)) {
        const std::string inner = inner_type(ftype);
        return cat("(c.empty(", idx, ") ? std::optional<", inner, ">{} : std::optional<", inner, ">(",
                   column_expr(inner, idx), "))");
    }
    return cat(ftype, "{}");
}

// Lines that append the JSON encoding of `expr` to `out_var` .
auto indented(const Lines& lines) -> Lines {
    return lines | std::views::transform([](const std::string& ln) -> std::string { return "    " + ln; }) |
           std::ranges::to<Lines>();
}

auto ser_lines(const std::string& ftype, const std::string& expr, const std::string& out_var) -> Lines {
    Lines lines;
    if (is_optional(ftype)) {
        const std::string inner = inner_type(ftype);
        lines.push_back(cat("    if (", expr, ".has_value()) {"));
        append(lines, indented(ser_lines(inner, cat("(*", expr, ")"), out_var)));
        lines.emplace_back("    } else {");
        lines.push_back(cat("        ", out_var, " += \"null\";"));
        lines.emplace_back("    }");
        return lines;
    }
    if (is_vector(ftype)) {
        const std::string inner = inner_type(ftype);
        lines.push_back(cat("    ", out_var, " += \"[\";"));
        lines.emplace_back("    {");
        lines.emplace_back("        bool first = true;");
        lines.push_back(cat("        for (auto const& _elem : ", expr, ") {"));
        lines.push_back(cat("            if (!first) ", out_var, " += \",\";"));
        lines.emplace_back("            first = false;");
        append(lines, indented(ser_lines(inner, "_elem", out_var)));
        lines.emplace_back("        }");
        lines.emplace_back("    }");
        lines.push_back(cat("    ", out_var, " += \"]\";"));
        return lines;
    }
    if (ftype == "std::string" || ftype == "std::string_view") {
        lines.push_back(cat("    revet::json::append_quoted(", out_var, ", ", expr, ");"));
        return lines;
    }
    if (ftype == "bool") {
        lines.push_back(cat("    ", out_var, " += (", expr, R"() ? "true" : "false";)"));
        return lines;
    }
    if (ftype == "float" || ftype == "double") {
        lines.push_back(cat("    revet::json::append_number(", out_var, ", static_cast<double>(", expr, "));"));
        return lines;
    }
    lines.push_back(cat("    revet::json::detail::append_int(", out_var, ", ", expr, ");"));
    return lines;
}

auto model_sources(const Ctx& ctx) -> std::vector<fs::path> {
    std::vector<fs::path> files = glob(ctx.proj / "models", ".hpp");
    std::ranges::copy(glob(ctx.proj / "app" / "apis", ".hpp"), std::back_inserter(files));
    return files;
}

} // namespace

auto gen_json_models(const Ctx& ctx) -> int {
    const fs::path out_path = setup(ctx, "models.hpp");
    std::vector<fs::path> sources = model_sources(ctx);

    std::vector<Model> models;
    for (const auto& f : sources) {
        const std::string content = strip_comments(read_text(f));
        std::ranges::transform(find_models(std::string_view(content)), std::back_inserter(models),
                               [&](const auto& m) -> Model {
                                   const std::string name = m.template get<1>().to_string();
                                   const std::string_view head = m.template get<0>().to_view();
                                   const size_t at = offset_in(content, head);
                                   const std::string ns = ns_at(content, at);
                                   return {.src_file = f.filename().string(),
                                           .qualified = ns.empty() ? name : cat(ns, "::", name),
                                           .fields = parse_fields(body_at(content, at + head.size(), name), name)};
                               });
    }

    Lines lines =
        file_header({"#include <revet/json.hpp>", "#include <charconv>", "#include <string>", "#include <string_view>",
                     "#include <vector>", "#include <optional>", "#include <cstdio>", "#include <cstddef>",
                     "#include <stdexcept>", "#include <utility>"});
    std::ranges::transform(sources, std::back_inserter(lines),
                           [&](const fs::path& hpp) -> std::string { return rel_include(hpp, ctx.proj); });

    // Preamble template: static_tmpl() strips trailing newlines; splitlines() keeps the leading blank line.
    const std::string preamble = tmpl(ctx, "json_models_preamble.tmpl");
    append(lines, splitlines(preamble));
    lines.emplace_back("");

    const std::string from_json_value_t = tmpl(ctx, "json_from_json_value.tmpl");
    const std::string from_json_t = tmpl(ctx, "json_from_json.tmpl");
    const std::string from_row_t = tmpl(ctx, "json_from_row.tmpl");
    const std::string from_columns_t = tmpl(ctx, "json_from_columns.tmpl");
    const std::string to_json_t = tmpl(ctx, "json_to_json.tmpl");

    for (const auto& model : models) {
        std::string name = model.qualified;

        const auto indexed_fields = std::views::zip(std::views::iota(0UZ), model.fields);
        std::string fv_body =
            join(model.fields | std::views::transform([](const Field& fd) -> std::string {
                     return cat("    out.", fd.name, " = ", deser_expr(fd.type, cat("v.at(\"", fd.name, "\")")), ";");
                 }) | std::ranges::to<Lines>(),
                 "\n");
        lines.push_back(subst(from_json_value_t, {{"name", name}, {"src_file", model.src_file}, {"body", fv_body}}));
        lines.emplace_back("");
        lines.push_back(subst(from_json_t, {{"name", name}}));
        lines.emplace_back("");

        std::string fr_body =
            join(indexed_fields | std::views::transform([](const auto& indexed) -> std::string {
                     const auto& [i, fd] = indexed;
                     return cat("    out.", fd.name, " = ", row_expr(fd.type, cat("r[", std::to_string(i), "]")), ";");
                 }) | std::ranges::to<Lines>(),
                 "\n");
        lines.push_back(subst(from_row_t, {{"name", name}, {"body", fr_body}}));
        lines.emplace_back("");

        std::string fc_body =
            join(indexed_fields | std::views::transform([](const auto& indexed) -> std::string {
                     const auto& [i, fd] = indexed;
                     return cat("        out.", fd.name, " = ", column_expr(fd.type, std::to_string(i)), ";");
                 }) | std::ranges::to<Lines>(),
                 "\n");
        // from_row reads only the cells of fields it can convert, so a row may be shorter than the
        // struct when the fields past its end are of other types. The same columns are required here.
        size_t needed = 0;
        for (const auto& [i, fd] : indexed_fields) {
            if (column_expr(fd.type, "0") != cat(fd.type, "{}")) {
                needed = i + 1;
            }
        }
        lines.push_back(subst(from_columns_t, {{"name", name}, {"count", std::to_string(needed)}, {"body", fc_body}}));
        lines.emplace_back("");

        // Per field: its key (comma-separated after the first), then its value.
        auto field_json = [](const auto& indexed) -> Lines {
            const auto& [i, fd] = indexed;
            Lines out = {cat("    out += \"", i > 0 ? "," : "", "\\\"", fd.name, R"(\":";)")};
            append(out, ser_lines(fd.type, cat("val.", fd.name), "out"));
            return out;
        };
        const auto tj_lines =
            indexed_fields | std::views::transform(field_json) | std::views::join | std::ranges::to<Lines>();
        lines.push_back(subst(to_json_t, {{"name", name}, {"body", join(tj_lines, "\n")}}));
        lines.emplace_back("");
    }

    lines.emplace_back("} // namespace revet::json");
    lines.emplace_back("");
    write_file(out_path, join(lines, "\n"));
    return 0;
}

} // namespace revet::codegen
