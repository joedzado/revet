# Attribute reference

revet uses C++23 attributes as markers for the codegen pipeline. The compiler silently ignores unknown attributes (warning suppressed via `-Wno-unknown-attributes`); the codegen tool picks them up at build time.

## `[[revet::model]]`

```cpp
// app/models/user.hpp
struct [[revet::model]] User {
    uint32_t    id;
    std::string name;
    std::string email;
    std::optional<std::string> phone;
};
```

**Scanned by:** `gen_json_models` (anywhere under `app/**` plus `app/apis/*.hpp`).

**Emits:** `revet::json::from_json<User>(Document&)` and `to_json<User>(const User&)` template specializations into `models.hpp`. Honors `std::optional` (absent or `null` → `nullopt`), `std::vector<T>` at field positions, nested `[[revet::model]]` types.

## `[[revet::external("METHOD URL")]]`

```cpp
// app/apis/usgs.hpp
namespace usgs_gov {
    struct [[revet::model]] CountResponse { uint32_t count; uint32_t maxAllowed; };
    [[revet::external("GET https://earthquake.usgs.gov/fdsnws/event/1/count?format=geojson")]]
    auto count(std::string starttime, std::string endtime) -> web::Task<CountResponse>;
}
```

**Scanned by:** `gen_api` (only `app/apis/*.hpp`).

**Emits:** an inline coroutine definition into `apis.hpp` that:

1. Builds the URL — substitutes `{name}` path placeholders with matching params, appends remaining params as query string.
2. `co_await`s `http::<method>(url)`.
3. Throws `http::Error(status, body)` if `!resp.ok()`.
4. Parses `resp.body` with `revet::json::from_json<Return>`.

The function declaration in the header is what `gen_api` reads; the codegen produces the *definition*. You can call the function from any code that includes `apis.hpp` (auto-included by `gen_routes`).

## `[[revet::toggle]]`

```cpp
// app/states/ui.hpp — the route, then the default
[[revet::toggle("/toggle_theme", false)]] bool dark_mode;
```

**Scanned by:** `gen_toggles` (`app/states/*.hpp`).

**Emits:** into `toggles.hpp`:

- A POST route at the given path that flips the toggle (`urls::dark_mode`).
- A reader `web::toggles::dark_mode(req.cookies)` that returns the current bool.
- A cookie named after the variable (`_cw_dark_mode`).

## `[[revet::form]]`

```cpp
// app/forms/contact.hpp
struct [[revet::form]] ContactForm {
    std::string name;
    std::string email;
    std::string message;
};
```

**Scanned by:** `gen_forms` (`app/forms/*.hpp`).

**Emits:** into `forms.hpp`, per form: `forms::populate(f, req.form)` to fill the fields from the posted form, and `forms::validate(f)`, which checks each field and records its error. A route's `render_post` fills a `ContactForm`, validates it, and re-renders on failure.

## `[[revet::export]]`

```cpp
// app/components/ui.cpp
[[revet::export]] auto button(std::string_view label) -> html::Node { ... }
```

**Scanned by:** `gen_components` (`app/components/*.cpp`, `app/layouts/*.cpp`).

**Emits:** a forward declaration into `components.hpp` so any route file can call the function without including the source. Resolves at link time.

## Caveats

- The scanners are **regex-based**, not AST-based. They handle most idiomatic C++ but will trip over heavy macros, deeply nested templates with `<>`-shaped contents at unfortunate positions, or attributes spread across lines via macro expansion. If a scanner doesn't pick up your declaration, simplify the surface or file a bug.
- Attributes go **on the declaration**, not the definition. For `[[revet::external]]`, the scanned text is the function declaration in the header; the codegen synthesizes the definition.
- Attribute typos are silent — `[[revet::modle]]` will compile fine and produce nothing. Run the codegen output (`build/generated/`) through eyeballs the first time you add a new attribute.

## See also

- [codegen.md](./codegen.md) for which generator reads which attribute and what each emits.
- [contributing.md → Adding a `[[revet::*]]` attribute](contributing.md#adding-a-revet-attribute).
