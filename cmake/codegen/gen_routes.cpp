// app/routes/**/*.cpp -> routes.hpp (urls::) and routes.cpp (route table).
#include <algorithm>
#include <array>
#include <cctype>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

#include "common.hpp"
#include "node.hpp"

namespace revet::codegen {
namespace {

// ── Path → route / namespace ────────────────────────────────────────────────

struct Entry {
    std::string route;
    std::string ns;
    fs::path file;
    std::string src;
};

// rel is relative to app/routes.
auto route_and_ns(const fs::path& rel) -> std::pair<std::string, std::string> {
    Lines parts;
    for (const fs::path& e : rel) {
        parts.push_back(e.string());
    }
    std::string& last = parts.back();
    const size_t dot = last.rfind('.');
    if (dot != std::string::npos && dot != 0) {
        last = last.substr(0, dot); // with_suffix("")
    }
    if (parts.back() == "index") {
        parts.pop_back();
    }

    // [id].cpp -> :id in the route, _id_ in the namespace.
    auto param = [](const std::string& part) -> std::optional<std::string> {
        if (const auto m = sceptre::match<R"RE(\[([^\n]+)\])RE">(part)) {
            return std::string(m.get<1>().to_view());
        }
        return std::nullopt;
    };
    Lines route_parts;
    Lines ns_parts;
    route_parts.reserve(parts.size());
    ns_parts.reserve(parts.size());
    for (const std::string& part : parts) {
        const auto p = param(part);
        route_parts.push_back(p ? ":" + *p : part);
        ns_parts.push_back(p ? "_" + *p + "_" : part);
    }
    const std::string route = "/" + join(route_parts, "/");
    // Real paths hold more than a C++ name can: /.well-known/assetlinks.json, /register, /404.
    return {route, ns_parts.empty() ? "index" : to_ident(join(ns_parts, "_"))};
}

auto scan_model_names(const fs::path& models_dir) -> std::set<std::string> {
    std::set<std::string> names;
    for (const auto& f : glob(models_dir, ".hpp")) {
        auto found = captures<
            R"RE((?:\[\[\s*revet::model[^\]]*\]\]\s*struct|struct\s*\[\[\s*revet::model[^\]]*\]\])\s+(\w+))RE">(
            read_text(f));
        names.insert(found.begin(), found.end());
    }
    return names;
}

// ── Per-route emission helpers ──────────────────────────────────────────────

struct StateInfo {
    bool needed = false;
    std::vector<std::string> state_vars;
    std::vector<std::tuple<std::string, std::string, std::string>> flashes; // (mode, type, var)
};

auto extract_state_vars(const std::string& func_name, const std::string& src) -> StateInfo {
    StateInfo info;
    std::string_view args;
    if (const auto head = search_after<R"RE(\s*\(([\s\S]*?)\))RE">(src, func_name)) {
        args = head.get<1>().to_view();
    }

    std::set<std::pair<std::string, std::string>> needed;
    for (const auto& m : find_state_types(args)) {
        needed.emplace(std::string(m.template get<1>().to_view()), std::string(m.template get<2>().to_view()));
    }
    info.needed = !needed.empty();
    info.state_vars.reserve(needed.size());
    info.flashes.reserve(needed.size());
    for (const auto& [mode, type] : needed) {
        info.state_vars.push_back("state_" + type);
        info.flashes.emplace_back(mode, type, "state_" + type);
    }
    return info;
}

auto handler_args(const std::vector<std::string>& state_vars, const std::string& suffix = "") -> std::string {
    Lines args = {"req"};
    args.insert(args.end(), state_vars.begin(), state_vars.end());
    return join(args, ", ") + suffix;
}

void emit_state_loading(Lines& out, const StateInfo& info) {
    for (const auto& [mode, type, var] : info.flashes) {
        out.push_back(cat("            web::", mode, "<", type, "> ", var, ";"));
        out.push_back(cat("            if (auto c = req.cookies.get_view(\"_cw_", type, "\"); !c.empty())"));
        out.push_back(cat("                ", var, ".data = web::states::unpack_", type, "(c);"));
        out.push_back(cat("            ctx.states[typeid(", type, ")] = ", var, ";"));
    }
}

struct ApiDetect {
    std::string param_type;  // empty when none
    std::string return_type; // empty when none
    bool is_async = false;
};

auto api_detect(const std::string& func_name, const std::string& src, const std::set<std::string>& names) -> ApiDetect {
    ApiDetect d;
    if (const auto pm = search_after<R"RE(\s*\(\s*const\s+([\w:]+)\s*&)RE">(src, func_name)) {
        std::string raw(pm.get<1>().to_view());
        const size_t sep = raw.rfind("::");
        if (sep != std::string::npos) {
            raw = raw.substr(sep + 2);
        }
        if (names.contains(raw)) {
            d.param_type = raw;
        }
    }

    d.is_async = static_cast<bool>(search_after<R"RE(\s*\([^)]*\)\s*->\s*(?:web::)?Task\s*<)RE">(src, func_name));

    if (const auto rm =
            search_after<R"RE(\s*\([^)]*\)\s*->\s*(?:(?:web::)?Task\s*<\s*)?(std::vector\s*<\s*(\w+)\s*>|(\w+)))RE">(
                src, func_name)) {
        if (rm.get<2>() && names.contains(std::string(rm.get<2>().to_view()))) {
            d.return_type = "std::vector<" + std::string(rm.get<2>().to_view()) + ">";
        } else if (rm.get<3>() && names.contains(std::string(rm.get<3>().to_view()))) {
            d.return_type = std::string(rm.get<3>().to_view());
        }
    }
    return d;
}

void emit_api_handler(Lines& out, const std::string& ns, const std::string& method, const std::string& field,
                      const std::string& src, const std::set<std::string>& names) {
    const ApiDetect d = api_detect("render_" + method, src, names);

    const std::string ret = d.is_async ? "co_return" : "return";
    const std::string wait = d.is_async ? "co_await " : "";
    const std::string handle = d.is_async ? "r.async_" + field : "r." + field;
    const std::string sig = d.is_async ? "-> web::Task<web::Response>" : "-> web::Response";

    out.push_back(cat("        ", handle, " = [](const web::Request& req) ", sig, " {"));
    const std::string fn = cat("route_", ns, "::render_", method);
    if (!d.param_type.empty()) {
        out.emplace_back(
            R"(            if (!req.headers.get_view("content-type").starts_with("application/json")))");
        out.push_back(cat("                ", ret,
                          " web::api::error(web::status::bad_request, \"Content-Type: application/json required\");"));
        out.emplace_back("            if (req.raw_body.empty())");
        out.push_back(
            cat("                ", ret, " web::api::error(web::status::bad_request, \"request body required\");"));
        out.push_back(cat("            ", d.param_type, " body{};"));
        out.emplace_back("            try {");
        out.emplace_back("                revet::json::Document doc(req.raw_body);");
        out.push_back(cat("                body = revet::json::from_json<", d.param_type, ">(doc);"));
        out.emplace_back("            } catch (const revet::json::ParseError& e) {");
        out.push_back(cat("                ", ret, " web::api::error(web::status::bad_request, e.what());"));
        out.emplace_back("            }");
        if (!d.return_type.empty()) {
            out.push_back(cat("            auto result = ", wait, fn, "(body);"));
            out.push_back(cat("            ", ret, " web::Response{.body = revet::json::to_json<", d.return_type,
                              ">(result), .content_type = \"application/json\"};"));
        } else {
            out.push_back(cat("            ", ret, " web::to_response(", wait, fn, "(body));"));
        }
    } else if (!d.return_type.empty()) {
        out.push_back(cat("            auto result = ", wait, fn, "(req);"));
        out.push_back(cat("            ", ret, " web::Response{.body = revet::json::to_json<", d.return_type,
                          ">(result), .content_type = \"application/json\"};"));
    } else {
        out.push_back(cat("            ", ret, " web::to_response(", wait, fn, "(req));"));
    }
    out.emplace_back("        };");
}

// ── compile_commands.json patch ─────────────────────────────────────────────

auto str_node(const std::string& s) -> Node {
    Node n;
    n.kind = Node::Kind::String;
    n.s = s;
    return n;
}

auto resolved(const fs::path& p) -> fs::path {
    std::error_code ec;
    const fs::path r = fs::weakly_canonical(p, ec);
    return ec ? p : r;
}

void patch_compile_commands(const Ctx& ctx, const fs::path& out_c, const fs::path& site) {
    const fs::path cc = ctx.proj / "build" / "compile_commands.json";
    if (!file_exists(cc)) {
        return;
    }

    Node db;
    try {
        db = parse_json(read_text(cc));
    } catch (const std::exception& e) {
        std::cerr << "gen_routes: warning: failed to parse " << cc.string() << ": " << e.what() << "\n";
        return;
    }
    if (db.kind != Node::Kind::Array) {
        return;
    }

    auto file_of = [](const Node& e) -> fs::path {
        const Node* f = e.find("file");
        return resolved(fs::path(f && f->kind == Node::Kind::String ? f->s : std::string()));
    };

    fs::path routes_cpp = resolved(out_c);
    const auto ref =
        std::find_if(db.items.begin(), db.items.end(), [&](const Node& e) -> bool { return file_of(e) == routes_cpp; });
    if (ref == db.items.end()) {
        return;
    }
    Node ref_copy = *ref;

    fs::path gen_dir = resolved(ctx.proj / "build" / "generated");
    const Lines always_headers = {"routes.hpp",  "components.hpp", "styles.hpp", "states.hpp",
                                  "toggles.hpp", "i18n.hpp",       "uploads.hpp"};
    const Lines optional_headers = {"queries.hpp", "resources.hpp", "models.hpp", "forms.hpp", "apis.hpp"};
    std::vector<fs::path> headers;
    headers.reserve(always_headers.size() + optional_headers.size());
    for (const std::string& h : always_headers) {
        headers.push_back(gen_dir / h);
    }
    for (const std::string& h : optional_headers) {
        fs::path p = gen_dir / h;
        if (file_exists(p)) {
            headers.push_back(std::move(p));
        }
    }
    // command form: "-include <abs>"
    Lines include_flags;
    include_flags.reserve(headers.size());
    for (const fs::path& h : headers) {
        include_flags.push_back("-include " + h.string());
    }

    const auto make_entry = [&](const fs::path& src_file) -> Node {
        Node entry = ref_copy;
        const fs::path src_abs = resolved(src_file);
        const std::string stem = src_file.stem().string();
        entry.set("file", str_node(src_abs.string()));
        if (const Node* cmd_node = ref_copy.find("command")) {
            const std::string cmd = replace_all<R"RE(-o\s+\S+)RE">(cmd_node->s, "-o " + stem + ".o");
            const std::string extra = " " + join(include_flags, " ") + " -Wno-unused-function";
            const size_t sp = cmd.rfind(' ');
            const std::string prefix = sp == std::string::npos ? "" : cmd.substr(0, sp);
            entry.set("command", str_node(prefix + extra + " " + src_abs.string()));
        } else if (const Node* args_node = ref_copy.find("arguments")) {
            Node args = *args_node;
            for (std::size_t idx = 0; idx + 1 < args.items.size(); ++idx) {
                if (args.items[idx].kind == Node::Kind::String && args.items[idx].s == "-o") {
                    args.items[idx + 1] = str_node(stem + ".o");
                    break;
                }
            }
            if (!args.items.empty()) {
                args.items.back() = str_node(src_abs.string());
            }
            // arguments form: "-include", "<abs>"
            for (const fs::path& h : headers) {
                args.items.push_back(str_node("-include"));
                args.items.push_back(str_node(h.string()));
            }
            args.items.push_back(str_node("-Wno-unused-function"));
            entry.set("arguments", std::move(args));
        }
        return entry;
    };

    std::set<fs::path> site_files;
    for (const fs::path& f : glob(site, ".cpp", true)) {
        if (f.filename() != "site_init.cpp") {
            site_files.insert(resolved(f));
        }
    }

    Node out;
    out.kind = Node::Kind::Array;
    for (const Node& e : db.items) {
        if (!site_files.contains(file_of(e))) {
            out.items.push_back(e);
        }
    }
    for (const fs::path& f : site_files) {
        out.items.push_back(make_entry(f));
    }

    write_file(cc, dump_json_indent2(out));
}

} // namespace

auto gen_routes(const Ctx& ctx) -> int {
    // routes.cpp includes these asset headers, so they must exist first.
    gen_htmx(ctx);
    gen_optimistic(ctx);
    const auto script_routes = gen_scripts_and_routes(ctx); // scripts.hpp, listed as a Routes output

    fs::path site = ctx.proj / "app" / "routes";
    const fs::path models_dir = ctx.proj / "models";
    const fs::path models_site = site / "models.hpp";
    const fs::path apis_dir = ctx.proj / "app" / "apis";
    const bool have_models = has_models(models_dir);
    const bool have_apis = !glob(apis_dir, ".hpp").empty();
    const std::set<std::string> model_names = scan_model_names(models_dir);

    const fs::path out_h = setup(ctx, "routes.hpp");
    const fs::path out_c = out_h.parent_path() / "routes.cpp";

    // Entries: sorted paths, then static routes before parameterized ones (stable).
    std::vector<Entry> entries;
    for (const fs::path& f : glob(site, ".cpp", true)) {
        auto [route, ns] = route_and_ns(fs::relative(f, site));
        entries.push_back({.route = std::move(route), .ns = std::move(ns), .file = f, .src = read_text(f)});
    }
    {
        std::map<std::string, fs::path> seen_ns;
        for (const auto& e : entries) {
            if (const auto [it, inserted] = seen_ns.emplace(e.ns, e.file); !inserted) {
                throw GenError("gen_routes: route namespace collision '" + e.ns + "' between " +
                               it->second.string() + " and " + e.file.string());
            }
        }
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) -> bool {
        const int ka = a.route.contains(':') ? 1 : 0;
        const int kb = b.route.contains(':') ? 1 : 0;
        if (ka != kb) {
            return ka < kb;
        }
        return a.route < b.route;
    });

    // ── urls:: entries ──
    const std::string url_param_t = tmpl(ctx, "routes_url_param.tmpl");
    const std::string url_static_t = tmpl(ctx, "routes_url_static.tmpl");
    const std::string static_asset_t = tmpl(ctx, "routes_static_asset.tmpl");
    const std::string toggle_handler_t = tmpl(ctx, "routes_toggle_handler.tmpl");

    auto prefixed = [](const Lines& items, std::string_view before, std::string_view after = "") -> Lines {
        Lines out;
        out.reserve(items.size());
        for (const std::string& p : items) {
            out.push_back(cat(before, p, after));
        }
        return out;
    };
    auto url_entry = [&](const Entry& e) -> std::string {
        // A parameter is a whole path segment, ":" and a name that may hold characters C++ does not take.
        Lines params;
        Lines segments;
        const std::string_view rest = std::string_view(e.route).substr(1);
        for (std::size_t pos = 0;;) {
            const std::size_t slash = rest.find('/', pos);
            const std::string_view s =
                slash == std::string_view::npos ? rest.substr(pos) : rest.substr(pos, slash - pos);
            if (s.starts_with(':')) {
                params.push_back(to_ident(s.substr(1)));
                segments.emplace_back("{}");
            } else {
                segments.emplace_back(s);
            }
            if (slash == std::string_view::npos) {
                break;
            }
            pos = slash + 1;
        }
        if (params.empty()) {
            return subst(url_static_t, {{"ns", e.ns}, {"route", escape_str(e.route)}});
        }
        // Args are url-encoded with sanitize::url_encode when building a URL.
        return subst(url_param_t, {{"ns", e.ns},
                                   {"param_args", join(prefixed(params, "std::string_view "), ", ")},
                                   {"fmt_route", escape_str("/" + join(segments, "/"))},
                                   {"args_list", join(prefixed(params, "sanitize::url_encode(", ")"), ", ")}});
    };
    Lines hpp_url_entries;
    hpp_url_entries.reserve(entries.size());
    for (const Entry& e : entries) {
        hpp_url_entries.push_back(url_entry(e));
    }

    // ── includes ──
    std::set<std::string> global_includes = {"#include \"routes.hpp\"", "#include \"styles.hpp\"", "#include <vector>"};
    for (const fs::path& hpp : glob(ctx.proj / "types", ".hpp")) {
        global_includes.insert(rel_include(hpp, ctx.proj));
    }
    if (have_models) {
        global_includes.insert("#include \"models.hpp\"");
    }
    if (have_apis) {
        global_includes.insert("#include \"apis.hpp\"");
    }
    if (file_exists(models_site)) {
        global_includes.insert(rel_include(models_site, ctx.proj));
    }

    for (const auto& e : entries) {
        if (sceptre::search<R"RE(render_ws\s*\()RE">(e.src)) {
            global_includes.insert("#include <revet/websocket.hpp>");
            break;
        }
    }

    // ── site bodies: includes hoisted, the rest kept (ordered map by namespace) ──
    std::vector<std::pair<std::string, std::string>> site_contents;
    site_contents.reserve(entries.size());
    for (const auto& e : entries) {
        Lines lines = splitlines(e.src);
        constexpr std::array<std::string_view, 5> k_provided = {"models.hpp", "json_models.hpp", "web.hpp",
                                                                "routes.hpp", "styles.hpp"};
        Lines kept;
        kept.reserve(lines.size());
        for (const std::string& line : lines) {
            const std::string trimmed = strip(line);
            if (trimmed.starts_with("#include")) {
                bool provided = false;
                for (const std::string_view h : k_provided) {
                    if (trimmed.contains(h)) {
                        provided = true;
                        break;
                    }
                }
                if (!provided) {
                    global_includes.insert(trimmed);
                }
            } else {
                kept.push_back(line);
            }
        }
        site_contents.emplace_back(e.ns, join(kept, "\n"));
    }

    // ── state toggles: [[revet::toggle("/route", default)]] bool name ──
    std::vector<std::pair<std::string, std::string>> toggle_routes; // (route, name)
    for (const auto& f : glob(ctx.proj / "app" / "states", ".hpp")) {
        const std::string content = read_text(f);
        for (const auto& m : find_toggles(std::string_view(content))) {
            toggle_routes.emplace_back(std::string(m.template get<1>().to_view()),
                                       std::string(m.template get<3>().to_view()));
        }
    }
    for (const auto& t : toggle_routes) {
        hpp_url_entries.push_back(subst(url_static_t, {{"ns", t.second}, {"route", t.first}}));
    }

    // ── routes.hpp ──
    const fs::path version_file = ctx.framework / "VERSION";
    std::string version_str = "unknown";
    if (file_exists(version_file)) {
        const std::string raw = strip(read_text(version_file));
        version_str = raw;
    }
    Lines hpp = file_header({"#include <string_view>", "#include <format>", "#include <revet/web.hpp>",
                             "#include <revet/upload.hpp>", "#include \"toggles.hpp\"", "#include \"components.hpp\"",
                             "#include \"i18n.hpp\"", "#include \"uploads.hpp\"", "#include \"resources.hpp\""});
    hpp.emplace_back("namespace urls {");
    hpp.insert(hpp.end(), hpp_url_entries.begin(), hpp_url_entries.end());
    hpp.insert(hpp.end(),
               {"}", "", "namespace revet {", cat("inline constexpr std::string_view version = \"", version_str, "\";"),
                "} // namespace revet"});
    write_lines(out_h, hpp);

    // ── routes.cpp ──
    Lines cpp(global_includes.begin(), global_includes.end()); // std::set is already sorted
    cpp.emplace_back("#include \"htmx_asset.hpp\"");
    cpp.emplace_back("#include \"optimistic_asset.hpp\"");
    cpp.emplace_back("#include \"scripts.hpp\"");
    cpp.emplace_back("#include \"server.hpp\"  // revet.toml max_body, applied at static init");
    cpp.emplace_back("");

    for (const auto& [ns, content] : site_contents) {
        cpp.push_back("namespace route_" + ns + " {");
        cpp.emplace_back("namespace log = web::log; // ::log is the math function on glibc");
        cpp.push_back(content);
        cpp.emplace_back("}");
        cpp.emplace_back("");
    }

    cpp.emplace_back("namespace routes {");
    cpp.emplace_back("void setup(std::vector<web::Route>& out) {");
    cpp.emplace_back("    web::detail::register_static_css_route(out);");
    const std::vector<std::pair<std::string, std::string>> framework_assets = {
        {"/_revet/htmx.js", "htmx_js"}, {"/_revet/optimistic.js", "optimistic_js"}};
    for (const auto& r : framework_assets) {
        cpp.push_back(subst(static_asset_t, {{"path", r.first}, {"symbol", r.second}}));
    }
    // App scripts (app/scripts/*.js): the URL carries a content hash, so they can be cached for good.
    const std::string app_script_t = tmpl(ctx, "routes_app_script.tmpl");
    for (const auto& r : script_routes) {
        cpp.push_back(subst(app_script_t, {{"path", r.first}, {"symbol", r.second}}));
    }
    for (const auto& r : toggle_routes) {
        cpp.push_back(subst(toggle_handler_t, {{"path", r.first}, {"name", r.second}}));
    }

    for (const auto& e : entries) {
        const std::string& src = e.src;
        const bool is_api = starts_with(e.route, "/api/") || e.route == "/api";
        cpp.emplace_back("    {");
        cpp.push_back(cat("        web::Route r; r.path = \"", e.route, "\";"));

        static const std::vector<std::pair<std::string, std::string>> method_field = {
            {"get", "get"}, {"post", "post"}, {"put", "put"}, {"delete", "del"}, {"patch", "patch"}};
        for (const auto& [method, field] : method_field) {
            const std::string func = "render_" + method;
            if (!search_after<R"RE(\s*\()RE">(src, func)) {
                continue;
            }

            if (is_api) {
                emit_api_handler(cpp, e.ns, method, field, src, model_names);
                continue;
            }

            StateInfo st = extract_state_vars(func, src);
            // `Task<Response> func(` or `func(...) -> web::Task<Response>`
            bool is_async = static_cast<bool>(
                search_after<R"RE(\s*\([^)]*\)\s*->\s*web::Task\s*<\s*(?:web::)?Response\s*>)RE">(src, func));
            if (!is_async) {
                for (const std::string& fn : captures<R"RE(Task\s*<\s*(?:web::)?Response\s*>\s+(\w+)\s*\()RE">(src)) {
                    if (fn == func) {
                        is_async = true;
                        break;
                    }
                }
            }

            auto emit_flash_clear = [&]() {
                for (const auto& [mode, type, var] : st.flashes) {
                    (void)var;
                    if (mode == "Flash") {
                        cpp.push_back(cat("            if (!req.cookies.get_view(\"_cw_", type,
                                          R"(").empty() && resp.cookies.get_view("_cw_)", type,
                                          R"(").empty()) resp.cookies["_cw_)", type, R"("] = "";)"));
                    }
                }
            };

            if (is_async) {
                cpp.push_back(
                    cat("        r.async_", field, " = [](const web::Request& req) -> web::Task<web::Response> {"));
                if (st.needed) {
                    cpp.emplace_back("            auto& ctx = web::Context::current();");
                }
                emit_state_loading(cpp, st);
                bool has_flash = false;
                for (const auto& f : st.flashes) {
                    if (std::get<0>(f) == "Flash") {
                        has_flash = true;
                        break;
                    }
                }
                if (has_flash) {
                    cpp.push_back(cat("            auto resp = co_await route_", e.ns, "::", func, "(",
                                      handler_args(st.state_vars), ");"));
                    emit_flash_clear();
                    cpp.emplace_back("            co_return resp;");
                } else {
                    cpp.push_back(
                        cat("            return route_", e.ns, "::", func, "(", handler_args(st.state_vars), ");"));
                }
                cpp.emplace_back("        };");
            } else {
                cpp.push_back(cat("        r.", field, " = [](const web::Request& req) -> web::Response {"));
                if (st.needed) {
                    cpp.emplace_back("            auto& ctx = web::Context::current();");
                }
                emit_state_loading(cpp, st);
                cpp.push_back(cat("            auto resp = web::to_response(route_", e.ns, "::", func, "(",
                                  handler_args(st.state_vars), "));"));
                emit_flash_clear();
                cpp.emplace_back("            return resp;");
                cpp.emplace_back("        };");
            }
        }

        if (sceptre::search<R"RE(render_sse\s*\()RE">(src)) {
            cpp.emplace_back("        r.sse = [](const web::Request& req, web::SSEWriter& sse) {");
            const StateInfo st = extract_state_vars("render_sse", src);
            if (st.needed || !st.flashes.empty()) {
                cpp.emplace_back("            auto& ctx = web::Context::current();");
            }
            emit_state_loading(cpp, st);
            cpp.push_back(cat("            route_", e.ns, "::render_sse(", handler_args(st.state_vars, ", sse"), ");"));
            cpp.emplace_back("        };");
        }

        // WebSocket handler: render_ws(req[, states...], conn) → void
        if (sceptre::search<R"RE(render_ws\s*\()RE">(src)) {
            cpp.emplace_back("        r.ws = [](const web::Request& req, web::ws::Conn& conn) {");
            const StateInfo st = extract_state_vars("render_ws", src);
            if (st.needed || !st.flashes.empty()) {
                cpp.emplace_back("            auto& ctx = web::Context::current();");
            }
            emit_state_loading(cpp, st);
            cpp.push_back(cat("            route_", e.ns, "::render_ws(", handler_args(st.state_vars, ", conn"), ");"));
            cpp.emplace_back("        };");
        }

        if (sceptre::search<R"RE(\bapi_guards\s*\(\s*\))RE">(src)) {
            cpp.push_back(cat("        r.guards = route_", e.ns, "::api_guards();"));
        } else if (sceptre::search<R"RE(\broute_guards\s*\(\s*\))RE">(src)) {
            cpp.push_back(cat("        r.guards = route_", e.ns, "::route_guards();"));
        }

        cpp.emplace_back("        out.push_back(std::move(r));");
        cpp.emplace_back("    }");
    }

    cpp.emplace_back("}");
    cpp.emplace_back("} // namespace routes");
    write_lines(out_c, cpp);

    patch_compile_commands(ctx, out_c, site);
    return 0;
}

} // namespace revet::codegen
