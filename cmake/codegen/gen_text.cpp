// CSS class/id constants and locale strings.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <map>
#include <set>
#include <utility>

#include "common.hpp"

namespace revet::codegen {
namespace {

// CSS name -> C++ identifier: dashes become underscores, and a C++ keyword or
// alternative token (`or`, `not`, `float`, `default`...) gets a trailing underscore.
auto replace_dashes(std::string s) -> std::string {
    static const std::set<std::string, std::less<>> keywords{
        "alignas",     "alignof",   "and",        "and_eq",    "asm",      "auto",         "bitand",
        "bitor",       "bool",      "break",      "case",      "catch",    "char",         "char8_t",
        "char16_t",    "char32_t",  "class",      "compl",     "concept",  "const",        "consteval",
        "constexpr",   "constinit", "const_cast", "continue",  "co_await", "co_return",    "co_yield",
        "decltype",    "default",   "delete",     "do",        "double",   "dynamic_cast", "else",
        "enum",        "explicit",  "export",     "extern",    "false",    "float",        "for",
        "friend",      "goto",      "if",         "inline",    "int",      "long",         "mutable",
        "namespace",   "new",       "noexcept",   "not",       "not_eq",   "nullptr",      "operator",
        "or",          "or_eq",     "private",    "protected", "public",   "register",     "reinterpret_cast",
        "requires",    "return",    "short",      "signed",    "sizeof",   "static",       "static_assert",
        "static_cast", "struct",    "switch",     "template",  "this",     "thread_local", "throw",
        "true",        "try",       "typedef",    "typeid",    "typename", "union",        "unsigned",
        "using",       "virtual",   "void",       "volatile",  "wchar_t",  "while",        "xor",
        "xor_eq"};
    std::replace(s.begin(), s.end(), '-', '_');
    if (keywords.contains(s)) {
        s += '_';
    }
    return s;
}

// ── CSV (RFC 4180 subset: quoted fields, doubled quotes, embedded newlines) ──

auto parse_csv(const std::string& text) -> std::vector<std::vector<std::string>> {
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string field;
    bool in_quotes = false;
    bool row_has_data = false;
    const auto end_field = [&] -> void {
        row.push_back(std::move(field));
        field.clear();
    };
    const auto end_row = [&] -> void {
        if (row_has_data) {
            rows.push_back(std::move(row));
        }
        row.clear();
        row_has_data = false;
    };
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text.at(i);
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < text.size() && text.at(i + 1) == '"') {
                    field += '"';
                    ++i;
                } else {
                    in_quotes = false;
                }
            } else {
                field += c;
            }
            continue;
        }
        if (c == '"') {
            in_quotes = true;
            row_has_data = true;
        } else if (c == ',') {
            end_field();
            row_has_data = true;
        } else if (c == '\n') {
            end_field();
            end_row();
        } else {
            field += c;
            row_has_data = true;
        }
    }
    if (row_has_data || !field.empty()) {
        end_field();
        end_row();
    }
    return rows;
}

auto iso_639_1() -> const std::set<std::string>& {
    static const std::set<std::string> codes = {
        "af", "sq", "am", "ar", "hy", "az", "eu", "be", "bn", "bs", "bg", "ca", "zh", "co", "hr", "cs", "da", "nl",
        "en", "eo", "et", "fi", "fr", "fy", "gl", "ka", "de", "el", "gu", "ht", "ha", "he", "hi", "hu", "is", "ig",
        "id", "ga", "it", "ja", "jv", "kn", "kk", "km", "ko", "ku", "ky", "lo", "la", "lv", "lt", "lb", "mk", "mg",
        "ms", "ml", "mt", "mi", "mr", "mn", "my", "ne", "no", "ny", "or", "ps", "fa", "pl", "pt", "pa", "ro", "ru",
        "sm", "gd", "sr", "st", "sn", "sd", "si", "sk", "sl", "so", "es", "su", "sw", "sv", "tl", "tg", "ta", "tt",
        "te", "th", "tr", "tk", "uk", "ur", "ug", "uz", "vi", "cy", "xh", "yi", "yo", "zu",
    };
    return codes;
}

// Strips /* ... */ CSS comments while preserving newlines so #line numbers remain accurate.
auto strip_css_comments(std::string_view src) -> std::string {
    std::string out;
    out.reserve(src.size());
    char quote = '\0';
    for (std::size_t i = 0; i < src.size(); ++i) {
        const char c = src.at(i);
        if (quote != '\0') {
            out.push_back(c);
            if (c == '\\' && i + 1 < src.size()) {
                out.push_back(src.at(++i));
            } else if (c == quote) {
                quote = '\0';
            }
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            out.push_back(c);
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src.at(i + 1) == '*') {
            i += 2;
            while (i + 1 < src.size() && (src.at(i) != '*' || src.at(i + 1) != '/')) {
                if (src.at(i) == '\n') {
                    out.push_back('\n');
                }
                ++i;
            }
            ++i;
            continue;
        }
        out.push_back(c);
    }
    return out;
}

// Strips innermost `{ ... }` declaration bodies on a single CSS line while keeping outer selectors
// (including selectors nested inside single-line `@media (...) { sel { props } }`).
auto selectors_on_line(std::string_view line) -> std::string {
    std::string out(line);
    std::vector<std::size_t> opens;
    char quote = '\0';
    for (std::size_t i = 0; i < out.size(); ++i) {
        const char c = out.at(i);
        if (quote != '\0') {
            if (c == '\\' && i + 1 < out.size()) {
                ++i;
            } else if (c == quote) {
                quote = '\0';
            }
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            continue;
        }
        if (c == '{') {
            opens.push_back(i);
        } else if (c == '}' && !opens.empty()) {
            const std::size_t start = opens.back();
            opens.pop_back();
            // Only blank out declaration blocks (innermost `{...}` that didn't contain another `{`).
            bool had_nested = false;
            for (std::size_t j = start + 1; j < i; ++j) {
                if (out.at(j) == '\x01') {
                    had_nested = true;
                    break;
                }
            }
            if (!had_nested) {
                for (std::size_t j = start; j <= i; ++j) {
                    out.at(j) = ' ';
                }
                out.at(start) = '\x01'; // mark that an enclosing block had a nested rule
            }
        }
    }
    // Also drop any unclosed trailing `{ ...` (multi-line rule opening) if it's not an at-rule.
    if (!opens.empty()) {
        const std::size_t last_open = opens.back();
        const std::string_view prefix = std::string_view(out).substr(0, last_open);
        if (!strip(prefix).starts_with('@')) {
            out.resize(last_open);
        }
    }
    std::replace(out.begin(), out.end(), '\x01', ' ');
    return out;
}

} // namespace

auto gen_styles(const Ctx& ctx) -> int {
    const fs::path out_path = setup(ctx, "styles.hpp");
    const fs::path styles_dir = ctx.proj / "app" / "styles";
    if (!file_exists(styles_dir)) {
        throw GenError("gen_styles: styles directory not found: " + styles_dir.string());
    }

    const std::string named_class_t = tmpl(ctx, "styles_named_class.tmpl");
    const std::string id_t = tmpl(ctx, "styles_id.tmpl");

    Lines out = file_header({"#include <revet/css.hpp>"});
    out.emplace_back("namespace styles {");
    out.emplace_back("");

    std::vector<std::string> all_css;
    std::set<std::string> defined_classes;
    std::map<std::string, std::string> defined_ids; // cpp name → css name

    for (const auto& css_file : glob(styles_dir, ".css")) {
        all_css.push_back(read_text(css_file));
        const std::string scan_content = strip_css_comments(all_css.back());

        // Selectors on lines that end with a comma carry over to the block's '{' line.
        std::vector<std::pair<size_t, std::string>> pending;
        const Lines scan_lines = splitlines(scan_content);
        for (size_t idx = 0; idx < scan_lines.size(); ++idx) {
            const size_t lineno = idx + 1;
            const std::string& line = scan_lines[idx];
            std::string stripped = strip(line);
            if (stripped.empty()) {
                pending.clear();
                continue;
            }
            const bool has_open = stripped.contains('{');
            const bool ends_comma = stripped.back() == ',';
            if (!has_open && !ends_comma) {
                pending.clear();
                continue;
            }

            auto candidates = pending;
            candidates.emplace_back(lineno, has_open ? selectors_on_line(stripped) : stripped);
            if (has_open) {
                for (const auto& [li, sel] : candidates) {
                    for (const auto& css_name : captures<R"RE(\.([A-Za-z][A-Za-z0-9_\-]*))RE">(sel)) {
                        std::string cpp_name = replace_dashes(css_name);
                        if (!defined_classes.contains(cpp_name)) {
                            out.push_back(subst(named_class_t, {{"line", std::to_string(li)},
                                                                {"file", css_file.string()},
                                                                {"cpp_name", cpp_name},
                                                                {"css_name", css_name}}));
                            defined_classes.insert(cpp_name);
                        }
                    }
                    for (const std::string& css_name : captures<R"RE(#([A-Za-z][A-Za-z0-9_\-]*))RE">(sel)) {
                        defined_ids.emplace(replace_dashes(css_name), css_name);
                    }
                }
                pending.clear();
            } else {
                pending = candidates;
            }
        }
    }

    out.emplace_back("} // namespace styles");
    out.emplace_back("");

    if (!defined_ids.empty()) {
        out.emplace_back("namespace ids {");
        out.emplace_back("");
        for (const auto& [cpp_name, css_name] : defined_ids) {
            out.push_back(subst(id_t, {{"cpp_name", cpp_name}, {"css_name", css_name}}));
        }
        out.emplace_back("");
        out.emplace_back("} // namespace ids");
    }
    auto minify_css = [](std::string_view src) -> std::string {
        std::string out;
        out.reserve(src.size());
        char quote_ch = '\0';
        bool pending_space = false;
        for (std::size_t i = 0; i < src.size(); ++i) {
            const char c = src[i];
            if (quote_ch != '\0') {
                out.push_back(c);
                if (c == '\\' && i + 1 < src.size()) {
                    out.push_back(src[++i]);
                } else if (c == quote_ch) {
                    quote_ch = '\0';
                }
                continue;
            }
            if (c == '\'' || c == '"') {
                if (pending_space && !out.empty() && out.back() != '{' && out.back() != '}' && out.back() != ';') {
                    out.push_back(' ');
                }
                pending_space = false;
                quote_ch = c;
                out.push_back(c);
                continue;
            }
            if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
                i += 2;
                while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                    ++i;
                }
                ++i;
                pending_space = true;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                pending_space = true;
                continue;
            }
            if (c == '{' || c == '}' || c == ';') {
                pending_space = false;
                out.push_back(c);
                continue;
            }
            if (pending_space && !out.empty() && out.back() != '{' && out.back() != '}' && out.back() != ';') {
                out.push_back(' ');
            }
            pending_space = false;
            out.push_back(c);
        }
        return out;
    };

    const std::string minified_css = minify_css(join(all_css, "\n"));
    std::uint64_t css_hash = 14695981039346656037ULL;
    for (const char c : minified_css) {
        css_hash ^= static_cast<unsigned char>(c);
        css_hash *= 1099511628211ULL;
    }
    std::string css_url;
    if (!minified_css.empty()) {
        char url_buf[48];
        const int n = std::snprintf(url_buf, sizeof(url_buf), "/_app/styles.%010llx.css",
                                    static_cast<unsigned long long>(css_hash & 0xFFFFFFFFFFULL));
        if (n > 0) {
            css_url.assign(url_buf, static_cast<size_t>(n));
        }
    }

    out.emplace_back("");
    out.emplace_back("namespace html::detail {");
    out.push_back(cat("inline constexpr std::string_view _all_css_sv = \"", escape_str(minified_css), "\";"));
    out.push_back(cat("inline constexpr std::string_view _all_css_url = \"", css_url, "\";"));
    out.emplace_back(
        "inline const bool _all_css_init = ([]{{ set_static_css(_all_css_sv, _all_css_url); return true; }})();");
    out.emplace_back("} // namespace html::detail");
    out.emplace_back("");

    write_lines(out_path, out);
    return 0;
}

auto gen_i18n(const Ctx& ctx) -> int {
    const fs::path out_path = setup(ctx, "i18n.hpp");
    const fs::path csv_path = ctx.proj / "app" / "locale" / "strings.csv";

    if (!file_exists(csv_path)) {
        write_file(out_path, "#pragma once\n\nnamespace i18n {}\n");
        return 0;
    }

    auto rows = parse_csv(read_text(csv_path));
    if (rows.empty()) {
        throw GenError("gen_i18n: strings.csv has no header");
    }
    const auto& header = rows.front();

    Lines locales;
    for (const std::string& h : header) {
        if (h != "key") {
            locales.push_back(h);
        }
    }

    // Each row as column name → value (stops at the shorter of header and row).
    using Record = std::map<std::string, std::string>;
    std::vector<Record> records;
    records.reserve(rows.size() > 0 ? rows.size() - 1 : 0);
    for (size_t ri = 1; ri < rows.size(); ++ri) {
        Record rec;
        const size_t cols = std::min(header.size(), rows[ri].size());
        for (size_t ci = 0; ci < cols; ++ci) {
            rec.emplace(header[ci], rows[ri][ci]);
        }
        records.push_back(std::move(rec));
    }

    Lines bad;
    for (const std::string& l : locales) {
        if (!iso_639_1().contains(l)) {
            bad.push_back(l);
        }
    }
    if (!bad.empty()) {
        throw GenError("ERROR gen_i18n: unrecognized locale code(s): " + join(bad, ", ") +
                       "\n  Locale column headers must be ISO 639-1 two-letter codes (e.g. en, es, fr, de).");
    }

    const size_t n = locales.size();
    Lines picker_lines;
    picker_lines.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const std::string& l = locales[i];
        std::string upper = l;
        for (char& c : upper) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        picker_lines.push_back(cat(R"(html::button{html::attr.type("submit"), html::attr.name("lang"), html::attr.value(")",
                                   l, "\"), styles::btn, detail::locale_idx() == ", std::to_string(i),
                                   " ? html::Node(styles::btn_solid) : html::Node(styles::btn_ghost), \"", upper, "\"},"));
    }
    std::string picker = join(picker_lines, "\n        ");

    const std::string str_const_t = tmpl(ctx, "i18n_str_const.tmpl");
    Lines str_const_lines;
    str_const_lines.reserve(records.size());
    for (const Record& rec : records) {
        auto key_it = rec.find("key");
        if (key_it == rec.end()) {
            throw GenError("gen_i18n: row without a 'key' column");
        }
        Lines trans_parts;
        trans_parts.reserve(n);
        for (const std::string& locale : locales) {
            const auto v = rec.find(locale);
            if (v == rec.end()) {
                throw GenError("gen_i18n: missing translation for " + locale + " in " + key_it->second);
            }
            trans_parts.push_back("\"" + escape_str(v->second) + "\"");
        }
        str_const_lines.push_back(
            subst(str_const_t, {{"n", std::to_string(n)}, {"key", key_it->second}, {"translations", join(trans_parts, ", ")}}));
    }
    std::string str_consts = join(str_const_lines, "\n");

    Lines quoted_parts;
    Lines enum_locales;
    quoted_parts.reserve(n);
    enum_locales.reserve(n);
    for (const std::string& l : locales) {
        quoted_parts.push_back("\"" + l + "\"");
        enum_locales.push_back(replace_dashes(l));
    }
    std::string quoted_locales = join(quoted_parts, ", ");

    const std::string header_t = tmpl_whole(ctx, "i18n_header.tmpl");
    write_file(out_path, subst(header_t, {{"locale_enum", join(enum_locales, ", ")},
                                          {"locale_names_arr", quoted_locales},
                                          {"n", std::to_string(n)},
                                          {"picker_buttons", picker},
                                          {"str_consts", str_consts}}));
    return 0;
}

} // namespace revet::codegen
