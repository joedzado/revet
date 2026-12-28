// Resource, upload, dependency and toggle generators.
// Each reads revet.toml (or app/states) and writes one generated include or CMake fragment.
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <sys/stat.h>

#include "common.hpp"
#include "node.hpp"

namespace revet::codegen {
namespace {

auto load_toml(const Ctx& ctx) -> Node {
    return parse_toml(read_text(ctx.proj / "revet.toml"));
}

auto table_or_empty(const Node& root, std::string_view key) -> const Node* {
    static const Node empty_table = [] -> Node {
        Node n;
        n.kind = Node::Kind::Table;
        return n;
    }();
    const Node* n = root.find(key);
    return (n != nullptr) ? n : &empty_table;
}

// ── stable ordered view of a table (insertion order) ───────────

struct Pair {
    std::string key;
    const Node* value;
};

auto items_of(const Node& table) -> std::vector<Pair> {
    std::vector<Pair> out;
    const size_t n = std::min(table.keys.size(), table.vals.size());
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        out.push_back({.key = table.keys[i], .value = &table.vals[i]});
    }
    return out;
}

} // namespace

// ── resources ───────────────────────────────────────────────────────────────

auto gen_resources(const Ctx& ctx) -> int {
    fs::path out = setup(ctx, "resources.hpp");
    const fs::path toml = ctx.proj / "revet.toml";
    fs::path backends_out = ctx.proj / "build" / "generated" / "db_backends.cmake";
    const std::string paths_block = tmpl(ctx, "resources_paths_block.tmpl");

    const auto exit_empty = [&](const std::string& msg) -> int {
        write_file(out, "// Auto-generated — do not edit\n#pragma once\n\n" + paths_block + "\n\n" + msg + "\n");
        write_file(backends_out, "set(REVET_DB_BACKENDS)\n");
        return 0;
    };

    if (!file_exists(toml)) {
        return exit_empty("// no revet.toml");
    }

    const Node data = load_toml(ctx);
    long long thread_count = 4;
    if (const Node* tc = data.find("thread_count")) {
        thread_count = py_int(*tc);
    }

    struct Resource {
        std::string name;
        std::string type;
        std::string path;
        long long pool = 0;
        bool is_default = false;
        std::string engine; // sqlite resources only
        bool per_user = false;
        long long max_open_pools = 32;
    };
    auto resource_of = [&](const Pair& item) -> Resource {
        const auto& [name, rnode] = item;
        Resource r;
        r.name = name;
        if (!is_ident(name)) {
            throw GenError("gen_resources: resource '" + name + "': the name becomes a C++ function, so it must be " +
                           "letters, digits and _ and not a C++ keyword");
        }
        const Node* type = rnode->find("type");
        r.type = (type != nullptr) ? py_str(*type) : "sqlite";
        if (const Node* p = rnode->find("path")) {
            r.path = py_str(*p);
        } else if (const Node* u = rnode->find("url")) {
            r.path = py_str(*u);
        } else {
            r.path = "app/data/" + name + ".db";
        }
        const Node* pu = rnode->find("per_user");
        r.per_user = (pu != nullptr) ? py_bool(*pu) : false;
        if (r.per_user && r.type != "sqlite") {
            throw GenError("gen_resources: resource '" + name + "': per_user applies to sqlite resources only");
        }
        if (const Node* pool = rnode->find("pool_size")) {
            r.pool = py_int(*pool);
            if (r.per_user && r.pool <= 0) {
                throw GenError("gen_resources: resource '" + name + "': pool_size must be positive");
            }
        } else {
            // Keep FD count bounded across users: 2 connections per user pool by default.
            r.pool = r.per_user ? 2 : thread_count;
        }
        if (const Node* mop = rnode->find("max_open_pools")) {
            if (!r.per_user) {
                throw GenError("gen_resources: resource '" + name +
                               "': max_open_pools applies to per_user resources only");
            }
            r.max_open_pools = py_int(*mop);
            if (r.max_open_pools <= 0) {
                throw GenError("gen_resources: resource '" + name + "': max_open_pools must be positive");
            }
        }
        const Node* def = rnode->find("default");
        r.is_default = (def != nullptr) ? py_bool(*def) : false;
        if (const Node* e = rnode->find("engine")) {
            if (r.type != "sqlite") {
                throw GenError("gen_resources: resource '" + name + "': engine applies to sqlite resources only");
            }
            r.engine = py_str(*e);
            if (r.engine != "sqlite" && r.engine != "libsql" && r.engine != "turso") {
                throw GenError("gen_resources: resource '" + name + "': unknown sqlite engine '" + r.engine +
                               "' (sqlite, libsql or turso)");
            }
        } else if (r.type == "sqlite") {
            r.engine = "sqlite";
        }
        return r;
    };
    std::vector<Resource> resources;
    for (const Pair& item : items_of(*table_or_empty(data, "resources"))) {
        resources.push_back(resource_of(item));
    }

    if (resources.empty()) {
        return exit_empty("// no [resources.*] in revet.toml");
    }

    // The engines export the same sqlite3_* symbols, so one binary links one of them.
    const Resource* first_sqlite = nullptr;
    for (const Resource& r : resources) {
        if (r.type == "sqlite") {
            if (first_sqlite == nullptr) {
                first_sqlite = &r;
            } else if (r.engine != first_sqlite->engine) {
                throw GenError("gen_resources: sqlite resources must share one engine: '" + first_sqlite->name +
                               "' uses " + first_sqlite->engine + ", '" + r.name + "' uses " + r.engine);
            }
        }
    }

    auto ns_for = [](const std::string& type) -> std::string {
        if (type == "sqlite") {
            return "db::sqlite";
        }
        if (type == "postgres") {
            return "db::postgres";
        }
        throw GenError("gen_resources: unknown resource type '" + type + "'");
    };

    // The first resource marked default, else the first one.
    const Resource* dflt_ptr = &resources.front();
    for (const Resource& r : resources) {
        if (r.is_default) {
            dflt_ptr = &r;
            break;
        }
    }
    const Resource& dflt_res = *dflt_ptr;
    std::string dflt = dflt_res.name;
    std::string dflt_ns = ns_for(dflt_res.type);

    const std::string pool_fn_t = tmpl(ctx, "resources_pool_fn.tmpl");
    const std::string handle_fn_t = tmpl(ctx, "resources_handle_fn.tmpl");
    const std::string db_alias_t = tmpl(ctx, "resources_db_alias.tmpl");
    const std::string user_pools_fn_t = tmpl(ctx, "resources_user_pools_fn.tmpl");
    const std::string user_handle_fn_t = tmpl(ctx, "resources_user_handle_fn.tmpl");
    const std::string user_db_alias_t = tmpl(ctx, "resources_user_db_alias.tmpl");

    Lines lines = {"// Auto-generated — do not edit",
                   "#pragma once",
                   "#include <revet/db.hpp>",
                   "",
                   paths_block,
                   "",
                   "namespace resources {",
                   "namespace _pools {",
                   ""};
    // Each pool function is followed by a blank line.
    for (const Resource& r : resources) {
        if (r.per_user) {
            lines.push_back(subst(user_pools_fn_t, {{"name", r.name},
                                                    {"path", escape_str(r.path)},
                                                    {"pool", std::to_string(r.pool)},
                                                    {"max_open_pools", std::to_string(r.max_open_pools)}}) +
                            "\n");
        } else {
            lines.push_back(subst(pool_fn_t, {{"ns", ns_for(r.type)},
                                              {"name", r.name},
                                              {"path", escape_str(r.path)},
                                              {"pool", std::to_string(r.pool)}}) +
                            "\n");
        }
    }
    lines.emplace_back("} // namespace _pools");
    lines.emplace_back("");
    std::set<std::string> backends;
    for (const Resource& r : resources) {
        if (r.per_user) {
            lines.push_back(subst(user_handle_fn_t, {{"name", r.name}}));
        } else {
            lines.push_back(subst(handle_fn_t, {{"ns", ns_for(r.type)}, {"name", r.name}}));
        }
        backends.insert(r.type);
    }

    if (dflt != "db") {
        lines.emplace_back("");
        if (dflt_res.per_user) {
            lines.push_back(subst(user_db_alias_t, {{"default", dflt}}));
        } else {
            lines.push_back(subst(db_alias_t, {{"ns", dflt_ns}, {"default", dflt}}));
        }
    }
    lines.emplace_back("");
    lines.emplace_back("} // namespace resources");
    lines.emplace_back("");
    write_lines(out, lines);

    const std::string list = join(Lines(backends.begin(), backends.end()), " ");
    write_file(backends_out, "# Auto-generated — do not edit\nset(REVET_DB_BACKENDS " + list + ")\n");
    return 0;
}

// ── uploads ─────────────────────────────────────────────────────────────────

auto gen_uploads(const Ctx& ctx) -> int {
    const fs::path out = setup(ctx, "uploads.hpp");
    const fs::path toml = ctx.proj / "revet.toml";
    const std::string empty = "#pragma once\n// no [uploads.*] in revet.toml\nnamespace uploads {}\n";

    if (!file_exists(toml)) {
        write_file(out, empty);
        return 0;
    }

    const Node data = load_toml(ctx);
    struct Bucket {
        std::string name;
        std::string incoming;
        std::string validated;
    };
    std::vector<Bucket> dirs;
    for (const Pair& item : items_of(*table_or_empty(data, "uploads"))) {
        const auto& [name, d] = item;
        if (!is_ident(name)) {
            throw GenError("gen_uploads: upload '" + name + "': the name becomes a C++ namespace, so it " +
                           "must be letters, digits and _ and not a C++ keyword");
        }
        const Node* inc = d->find("incoming");
        const Node* val = d->find("validated");
        dirs.push_back({.name = name,
                        .incoming = (inc != nullptr) ? py_str(*inc) : "app/uploads/" + name + "/incoming",
                        .validated = (val != nullptr) ? py_str(*val) : "app/uploads/" + name + "/validated"});
    }

    if (dirs.empty()) {
        write_file(out, empty);
        return 0;
    }

    // Created at configure time: incoming 0700 (not web-accessible), validated 0750.
    for (const auto& b : dirs) {
        for (const auto& [rel, mode] :
             std::vector<std::pair<std::string, mode_t>>{{b.incoming, 0700}, {b.validated, 0750}}) {
            const fs::path rp(rel);
            bool has_dotdot = false;
            for (const fs::path& part : rp) {
                if (part == "..") {
                    has_dotdot = true;
                    break;
                }
            }
            if (rp.empty() || rp.is_absolute() || has_dotdot) {
                throw GenError("gen_uploads: upload path '" + rel + "' must be relative inside project");
            }
            const fs::path p = ctx.proj / rp;
            fs::create_directories(p);
            ::chmod(p.c_str(), mode);
        }
    }

    const std::string ns_t = tmpl(ctx, "uploads_namespace.tmpl");
    Lines lines = file_header({"#include <filesystem>", "#include <string_view>"});
    lines.emplace_back("namespace uploads {");
    lines.emplace_back("");
    // Each namespace is followed by a blank line.
    for (const Bucket& b : dirs) {
        lines.push_back(subst(ns_t, {{"name", b.name}, {"incoming", escape_str(b.incoming)}, {"validated", escape_str(b.validated)}}) + "\n");
    }
    lines.emplace_back("} // namespace uploads");
    lines.emplace_back("");
    write_lines(out, lines);
    return 0;
}

// ── dependencies ────────────────────────────────────────────────────────────

auto gen_dependencies(const Ctx& ctx) -> int {
    const fs::path toml = ctx.proj / "revet.toml";
    const fs::path out = setup(ctx, "dependencies.cmake");
    const std::string dep_t = tmpl(ctx, "dependencies_dep.tmpl");

    // Line-based on purpose: matches the original parser's behaviour exactly.
    std::vector<std::pair<std::string, std::string>> deps; // key -> conan ref (insertion order)
    Lines lines;
    if (file_exists(toml)) {
        for (const std::string& raw : splitlines(read_text(toml))) {
            lines.push_back(strip(raw));
        }
    }
    size_t start_idx = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (starts_with(lines[i], "[build.dependencies]")) {
            start_idx = i;
            break;
        }
    }
    if (start_idx < lines.size()) {
        for (size_t i = start_idx + 1; i < lines.size(); ++i) {
            const std::string& stripped = lines[i];
            if (starts_with(stripped, "[")) {
                break;
            }
            std::string key;
            std::string ref;
            if (const auto m = sceptre::starts_with<R"RE(["']?([A-Za-z0-9_\-]+)["']?\s*=\s*"([^"]+)")RE">(stripped)) {
                key = std::string(m.get<1>().to_view());
                ref = std::string(m.get<2>().to_view());
            } else if (const auto b = sceptre::starts_with<R"RE(["']?([A-Za-z0-9_\-]+)["']?\s*=)RE">(stripped)) {
                key = std::string(b.get<1>().to_view());
                ref = key;
            } else {
                continue;
            }
            bool updated = false;
            for (auto& [k, v] : deps) {
                if (k == key) {
                    v = ref;
                    updated = true;
                    break;
                }
            }
            if (!updated) {
                deps.emplace_back(key, ref);
            }
        }
    }

    // Conan package name -> CMake package name, from the CMakeDeps files Conan wrote.
    // '<CMakeName>-release-<arch>-data.cmake' sets '<conan_name>_PACKAGE_FOLDER_RELEASE'.
    // Example: conan package 'libwebp' ships CMake package 'WebP'.
    std::map<std::string, std::string> cmake_names;
    const fs::path conan_dir = ctx.proj / "build" / "conan";
    if (fs::is_directory(conan_dir)) {
        for (const auto& f : glob(conan_dir, "-data.cmake")) {
            const std::string name = f.filename().string();
            if (starts_with(name, "module-") || !name.contains("-release-")) {
                continue;
            }
            std::string text = read_text(f);
            if (const auto m = sceptre::search<R"RE(set\((\w+)_PACKAGE_FOLDER_RELEASE)RE">(text)) {
                cmake_names[std::string(m.get<1>().to_view())] = name.substr(0, name.find("-release-"));
            }
        }
    }

    Lines cmake = {"# Generated by revet-codegen — do not edit"};
    for (const auto& [key, ref] : deps) {
        (void)key;
        const size_t slash = ref.find('/');
        std::string pkg = slash == std::string::npos ? ref : ref.substr(0, slash);
        const auto it = cmake_names.find(pkg);
        std::string cmake_name = it == cmake_names.end() ? pkg : it->second;
        cmake.push_back(subst(dep_t, {{"pkg_name", pkg}, {"cmake_name", cmake_name}}));
        // Conan's root target can be empty with the libraries on its components; forward them when present.
        cmake.push_back(cat("if(DEFINED ", pkg, "_COMPONENT_NAMES AND TARGET ", pkg, "::", pkg, ")"));
        cmake.push_back(cat("    set_property(TARGET ", pkg, "::", pkg, " APPEND PROPERTY INTERFACE_LINK_LIBRARIES ${",
                            pkg, "_COMPONENT_NAMES})"));
        cmake.emplace_back("endif()");
    }
    cmake.emplace_back("");
    write_file(out, join(cmake, "\n"));
    return 0;
}

// ── toggles ─────────────────────────────────────────────────────────────────

auto gen_toggles(const Ctx& ctx) -> int {
    const fs::path out = setup(ctx, "toggles.hpp");

    struct Toggle {
        std::string name;
        bool default_on;
    };
    std::vector<Toggle> toggles;
    for (const auto& f : glob(ctx.proj / "app" / "states", ".hpp")) {
        const std::string content = read_text(f);
        for (const auto& m : find_toggles(std::string_view(content))) {
            toggles.push_back({.name = std::string(m.template get<3>().to_view()),
                               .default_on = m.template get<2>().to_view() == "true"});
        }
    }

    if (toggles.empty()) {
        write_file(out, "#pragma once\n\nnamespace web::toggles {}\n");
        return 0;
    }

    const std::string fn_t = tmpl(ctx, "toggles_fn.tmpl");
    Lines fns;
    fns.reserve(toggles.size());
    for (const Toggle& t : toggles) {
        fns.push_back(subst(fn_t, {{"name", t.name}, {"default_str", t.default_on ? "true" : "false"}}));
    }
    const std::string header_t = tmpl_whole(ctx, "toggles_header.tmpl");
    write_file(out, subst(header_t, {{"functions", join(fns, "\n\n")}}));
    return 0;
}

} // namespace revet::codegen
