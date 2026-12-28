#pragma once
#include "html.hpp"

#include "css.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "validate.hpp"

namespace revet {

// ── Field type tags ───────────────────────────────────────────────────────────

struct Email {
    static constexpr const char* input_type = "email";
    static constexpr const char* inputmode = "email";
    static constexpr const char* autocomplete = "email";
    static constexpr const char* label = "Email";
    static constexpr sceptre::FixedString regex_pattern =
        "[a-zA-Z0-9.!#$%&'*+/=?^_`{|}~\\-]+@[a-zA-Z0-9\\-]+(?:\\.[a-zA-Z0-9\\-]+)*\\.[a-zA-Z]{2,}";
    static constexpr std::size_t max_length = 254; // RFC 5321
    static constexpr bool has_regex = true;
    static constexpr bool is_textarea = false;
};

struct PasswordNew {
    static constexpr const char* input_type = "password";
    static constexpr const char* inputmode = "";
    static constexpr const char* autocomplete = "new-password";
    static constexpr const char* label = "Password";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct PasswordCurrent {
    static constexpr const char* input_type = "password";
    static constexpr const char* inputmode = "";
    static constexpr const char* autocomplete = "current-password";
    static constexpr const char* label = "Password";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct Tel {
    static constexpr const char* input_type = "tel";
    static constexpr const char* inputmode = "tel";
    static constexpr const char* autocomplete = "tel";
    static constexpr const char* label = "Phone";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct WebUrl {
    static constexpr const char* input_type = "url";
    static constexpr const char* inputmode = "url";
    static constexpr const char* autocomplete = "url";
    static constexpr const char* label = "URL";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct GivenName {
    static constexpr const char* input_type = "text";
    static constexpr const char* inputmode = "text";
    static constexpr const char* autocomplete = "given-name";
    static constexpr const char* label = "First Name";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct FamilyName {
    static constexpr const char* input_type = "text";
    static constexpr const char* inputmode = "text";
    static constexpr const char* autocomplete = "family-name";
    static constexpr const char* label = "Last Name";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct FullName {
    static constexpr const char* input_type = "text";
    static constexpr const char* inputmode = "text";
    static constexpr const char* autocomplete = "name";
    static constexpr const char* label = "Full Name";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct Username {
    static constexpr const char* input_type = "text";
    static constexpr const char* inputmode = "text";
    static constexpr const char* autocomplete = "username";
    static constexpr const char* label = "Username";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct PostalCode {
    static constexpr const char* input_type = "text";
    static constexpr const char* inputmode = "numeric";
    static constexpr const char* autocomplete = "postal-code";
    static constexpr const char* label = "Postal Code";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct Integer {
    static constexpr const char* input_type = "number";
    static constexpr const char* inputmode = "numeric";
    static constexpr const char* autocomplete = "";
    static constexpr const char* label = "Number";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct DecimalInput {
    static constexpr const char* input_type = "number";
    static constexpr const char* inputmode = "decimal";
    static constexpr const char* autocomplete = "";
    static constexpr const char* label = "Number";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct Date {
    static constexpr const char* input_type = "date";
    static constexpr const char* inputmode = "";
    static constexpr const char* autocomplete = "";
    static constexpr const char* label = "Date";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct PlainText {
    static constexpr const char* input_type = "text";
    static constexpr const char* inputmode = "text";
    static constexpr const char* autocomplete = "";
    static constexpr const char* label = "Text";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

struct Textarea {
    static constexpr const char* input_type = "";
    static constexpr const char* inputmode = "text";
    static constexpr const char* autocomplete = "";
    static constexpr const char* label = "Message";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = true;
};

struct Search {
    static constexpr const char* input_type = "search";
    static constexpr const char* inputmode = "search";
    static constexpr const char* autocomplete = "";
    static constexpr const char* label = "Search";
    static constexpr bool has_regex = false;
    static constexpr bool is_textarea = false;
};

// ── Field<FieldType, Rules...> ────────────────────────────────────────────────
// FieldType controls HTML attributes and built-in regex.
// Rules... are validate:: rule types with static check()/msg().
// CSS class is passed at construction: Field<Email> email{styles::my_input};
// Required-ness is determined by codegen from whether the member is std::optional.
// name and error are set by the generated populate()/validate() functions.

template<typename FieldType, typename... Rules>
struct Field {
    using field_type = FieldType;

    std::string value;
    std::string name;
    std::string error;
    std::optional<html::css_class> _style;

    Field() = default;
    explicit Field(const html::css_class& s) : _style(s) {}

    void validate(bool required) {
        error.clear();
        if (required && value.empty()) {
            error = "required";
            return;
        }
        if (value.empty()) {
            return;
        }

        if constexpr (FieldType::has_regex) {
            // Bounded first: matching recurses with the length of the value (validate::k_max_regex_input).
            std::size_t limit = validate::k_max_regex_input;
            if constexpr (requires { FieldType::max_length; }) {
                limit = std::min(limit, FieldType::max_length);
            }
            if (value.size() > limit || !static_cast<bool>(sceptre::match<FieldType::regex_pattern>(value))) {
                error = "invalid format";
                return;
            }
        }

        auto check_rule = [this]<typename R> -> bool {
            if (!R::check(value)) {
                error = R::msg();
                return false;
            }
            return true;
        };
        (void)(check_rule.template operator()<Rules>() && ...);
    }

    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, forms render where an html node is expected
    operator html::Node() const {
        // NOLINTEND(*-explicit-constructor)
        html::detail::ui_css_registry().emplace("revet_form",
                                                ".revet-field{display:block;margin-bottom:1rem}"
                                                ".revet-field-label{display:block;margin-bottom:.25rem;font-weight:500}"
                                                ".revet-field-error{color:#e53e3e;font-size:.875rem;display:block}"
                                                ".revet-field-invalid{border-color:#e53e3e}");

        std::string classes;
        if (_style.has_value()) {
            html::detail::style_registry()[_style->name] = _style->rules;
            for (const auto& [sel, r] : _style->pseudo) {
                html::detail::style_registry()[_style->name + sel] = r;
            }
            classes = _style->name;
        }
        if (!error.empty()) {
            if (!classes.empty()) {
                classes += ' ';
            }
            classes += "revet-field-invalid";
        }
        const std::string class_attr = classes.empty() ? std::string{} : std::format(" class=\"{}\"", classes);

        const std::string escaped_name = sanitize::html_escape(name);
        const std::string err_id = escaped_name + "-error";

        std::string extra;
        if (!std::string_view(FieldType::inputmode).empty()) {
            extra += std::format(" inputmode=\"{}\"", FieldType::inputmode);
        }
        if (!std::string_view(FieldType::autocomplete).empty()) {
            extra += std::format(" autocomplete=\"{}\"", FieldType::autocomplete);
        }
        if (!error.empty()) {
            extra += std::format(R"( aria-invalid="true" aria-describedby="{}")", err_id);
        }

        html::Node input_node;
        if constexpr (FieldType::is_textarea) {
            input_node = html::Node{html::raw_tag{}, "<textarea name=\"" + escaped_name + R"(" rows="5")" + class_attr +
                                                         extra + ">" + sanitize::html_escape(value) + "</textarea>"};
        } else {
            const std::string escaped_value =
                std::string_view(FieldType::input_type) == "password" ? std::string{} : sanitize::html_escape(value);
            input_node = html::Node{html::raw_tag{},
                                    std::format(R"(<input type="{}" name="{}" value="{}"{}{}>)", FieldType::input_type,
                                                escaped_name, escaped_value, class_attr, extra)};
        }

        html::Node error_node;
        if (!error.empty()) {
            error_node = html::span{html::attr.id(std::string(name) + "-error"), html::attr.role("alert"),
                                    html::Node{html::raw_tag{}, " .revet-field-error"},
                                    html::Node{html::raw_tag{}, sanitize::html_escape(error)}};
        }

        return html::label{html::Node{html::raw_tag{}, " .revet-field"},
                           html::span{html::Node{html::raw_tag{}, " .revet-field-label"}, html::raw(FieldType::label)},
                           error_node, input_node};
    }
};

} // namespace revet
