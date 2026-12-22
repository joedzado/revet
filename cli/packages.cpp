// `revet packages`: browse, add, upgrade and remove Conan dependencies (FTXUI).
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <iterator>
#include <map>
#include <mutex>
#include <ranges>
#include <revet/background.hpp>
#include <thread>
#include <utility>

#include "cli.hpp"

namespace revet::cli {
namespace {

using namespace ftxui; // NOLINT(google-build-using-namespace): FTXUI is written as a DSL

enum class View : std::uint8_t { Installed, Search, Versions };

constexpr int k_name_w = 22;
constexpr int k_ver_w = 12;
constexpr int k_lat_w = 12;

struct State {
    Deps installed;
    std::map<std::string, std::string> latest; // name -> newest ref, filled in the background
    View view = View::Installed;

    int inst_cur = 0;

    std::string query;
    std::vector<std::pair<std::string, std::string>> results; // (name, newest ref)
    int srch_cur = 0;
    bool searching = false;
    unsigned query_gen = 0; // bumped per keystroke; a search runs when it settles

    std::string ver_pkg;
    std::vector<std::string> versions;
    int ver_cur = 0;
    bool ver_loading = false;
    View ver_origin = View::Installed;

    struct Status {
        std::string text;
        bool ok = false; // a change was made (green), not a note or a problem (yellow)
    } status;
};

// Background work posts results back to the UI thread. The screen and state are never
// freed: threads still waiting on `conan list` may post after the loop has ended.
struct SearchDebouncer {
    std::mutex mu;
    std::condition_variable_any cv;
    unsigned pending_gen = 0;
    std::chrono::steady_clock::time_point deadline;
    bool armed = false;
    bool started = false;
};

struct Ui {
    App* screen = nullptr;
    State* st = nullptr;
    std::atomic<bool> bg_failed{false};
    SearchDebouncer debouncer;
};
auto tui() -> Ui& {
    static Ui state;
    return state;
}

// Background tasks. in_background catches everything, but clang-tidy does not see through its
// catch (...) and flags every task lambda.
// NOLINTBEGIN(bugprone-exception-escape)

// Runs f(stop_token) on a background thread; quitting stops it (and any conan it is waiting on).
template<class F>
void in_background(F f) {
    revet::background::spawn([f = std::move(f)](const std::stop_token& stop) mutable noexcept -> void {
        try {
            f(stop);
        } catch (...) {
            tui().bg_failed = true;
        }
    });
}

void post(std::function<void()> task) {
    tui().screen->Post(std::move(task));
    tui().screen->PostEvent(Event::Custom);
}

void bg_latest(std::vector<std::string> names) {
    in_background([names = std::move(names)](const std::stop_token& stop) -> void {
        for (const auto& name : names) {
            if (auto ref = conan_latest(name, 12, stop)) {
                post([name, ref = *ref] -> void { tui().st->latest[name] = ref; });
            }
        }
    });
}

void bg_search(const std::string& q) {
    if (!is_valid_search_query(q)) {
        tui().st->searching = false;
        tui().st->results.clear();
        return;
    }
    in_background([q](const std::stop_token& stop) -> void {
        const Result r = run({"conan", "list", q + "*", "-r", "conancenter"}, {}, 15, stop);
        std::map<std::string, std::vector<std::string>> by_pkg;
        if (r.rc == 0) {
            for (auto& ref : conan_refs(r.out)) {
                by_pkg[ref.substr(0, ref.find('/'))].push_back(std::move(ref));
            }
        }
        const auto found = by_pkg | std::views::take(25) |
                           std::views::transform([](auto& pkg) -> std::pair<std::string, std::string> {
                               sort_refs_newest_first(pkg.second);
                               return {pkg.first, pkg.second.front()};
                           }) |
                           std::ranges::to<std::vector<std::pair<std::string, std::string>>>();
        post([q, found] -> void {
            State& st = *tui().st;
            if (q != st.query) {
                return;
            }
            st.results = found |
                         std::views::filter([&](const auto& f) -> bool { return !find_dep(st.installed, f.first); }) |
                         std::ranges::to<std::vector<std::pair<std::string, std::string>>>();
            st.srch_cur = std::clamp(st.srch_cur, 0, std::max(0, static_cast<int>(st.results.size()) - 1));
            st.searching = false;
        });
    });
}

void bg_versions(const std::string& pkg) {
    if (!is_valid_package_name(pkg)) {
        tui().st->ver_loading = false;
        return;
    }
    in_background([pkg](const std::stop_token& stop) -> void {
        const Result r = run({"conan", "list", pkg + "/*", "-r", "conancenter"}, {}, 15, stop);
        std::vector<std::string> refs = r.rc == 0 ? conan_refs(r.out, pkg) : std::vector<std::string>{};
        sort_refs_newest_first(refs);
        post([pkg, refs] -> void {
            State& st = *tui().st;
            if (pkg != st.ver_pkg) {
                return;
            }
            st.versions = refs;
            st.ver_loading = false;
            const std::string* cur = find_dep(st.installed, pkg);
            const auto it = cur ? std::ranges::find(refs, *cur) : refs.end();
            st.ver_cur = it == refs.end() ? 0 : static_cast<int>(it - refs.begin());
        });
    });
}

// NOLINTEND(bugprone-exception-escape)

// Next build re-runs Conan; the lockfile no longer matches.
void invalidate() {
    std::error_code ec;
    fs::remove(fs::path(k_build_dir) / "conan" / ".revet_deps_hash", ec);
    fs::remove("revet.lock", ec);
}

auto set_dep(State& st, const std::string& name, const std::string& ref) -> bool {
    if (!is_valid_package_name(name) || !is_valid_package_ref(ref)) {
        st.status = {.text = "Invalid package reference: " + ref};
        return false;
    }
    const std::string content = upsert_dep(read_toml(), name, ref);
    write_toml(content);
    st.installed = deps_from_toml(content);
    invalidate();
    return true;
}

void drop_installed_from_results(State& st) {
    std::erase_if(st.results, [&](const auto& r) -> auto { return find_dep(st.installed, r.first) != nullptr; });
    st.srch_cur = std::clamp(st.srch_cur, 0, std::max(0, static_cast<int>(st.results.size()) - 1));
}

void open_versions(State& st, const std::string& pkg, View origin) {
    st.ver_pkg = pkg;
    st.versions.clear();
    st.ver_cur = 0;
    st.ver_loading = true;
    st.ver_origin = origin;
    st.view = View::Versions;
    bg_versions(pkg);
}

// ── Rendering ───────────────────────────────────────────────────────────────

auto cell(const std::string& s, int width) -> Element {
    return text(s) | size(WIDTH, EQUAL, width);
}

auto tab(const std::string& label, bool active) -> Element {
    const Element e = text(" " + label + " ");
    return active ? (e | bold | underlined) : (e | ftxui::dim);
}

auto render_installed(const State& st) -> Element {
    if (st.installed.empty()) {
        return text("    No packages installed.  Press [tab] to search.") | ftxui::dim;
    }
    Elements rows;
    rows.push_back(hbox({text("  "), cell("Package", k_name_w), text("  "), cell("Installed", k_ver_w), text("  "),
                         cell("Latest", k_lat_w)}) |
                   bold | ftxui::dim);
    auto row_of = [&](const auto& indexed) -> Element {
        const auto& [i, dep] = indexed;
        const auto& [name, ref] = dep;
        const auto lat = st.latest.find(name);
        const bool known = lat != st.latest.end();
        const bool upgradeable = known && lat->second != ref;
        const std::string lat_ver = known ? ref_version(lat->second) : "…";
        Element sym = text("  ");
        if (upgradeable) {
            sym = text(" ↑") | color(Color::Yellow);
        } else if (known) {
            sym = text(" ✔") | color(Color::Green);
        }
        const Element row = hbox({text("  "), cell(name, k_name_w), text("  "), cell(ref_version(ref), k_ver_w),
                                  text("  "), cell(lat_ver, k_lat_w), text("  "), sym});
        const bool sel = std::cmp_equal(i, st.inst_cur);
        return sel ? (row | color(Color::Cyan) | inverted | focus) : row;
    };
    std::ranges::copy(std::views::zip(std::views::iota(0UZ), st.installed) | std::views::transform(row_of),
                      std::back_inserter(rows));
    return vbox(std::move(rows)) | yframe;
}

auto render_search(const State& st) -> Element {
    Elements rows;
    rows.push_back(hbox({text("  Search ▸ ") | bold, text(st.query), text(" ") | inverted}));
    if (st.searching) {
        rows.push_back(text(""));
        rows.push_back(text("    searching…") | color(Color::Yellow));
    } else if (!st.results.empty()) {
        rows.push_back(hbox({text("    "), cell("Package", k_name_w), text("  "), cell("Latest", k_ver_w)}) | bold |
                       ftxui::dim);
        auto list = std::views::zip(std::views::iota(0UZ), st.results) |
                    std::views::transform([&](const auto& indexed) -> Element {
                        const auto& [j, result] = indexed;
                        const bool sel = std::cmp_equal(j, st.srch_cur);
                        const Element row = hbox({text(sel ? "  ▶ " : "    "), cell(result.first, k_name_w), text("  "),
                                                  cell(ref_version(result.second), k_ver_w)});
                        return sel ? (row | color(Color::Cyan) | inverted | focus) : row;
                    }) |
                    std::ranges::to<Elements>();
        rows.push_back(vbox(std::move(list)) | yframe | flex);
    } else if (!st.query.empty()) {
        rows.push_back(text(""));
        rows.push_back(text("    no results") | ftxui::dim);
    }
    return vbox(std::move(rows));
}

auto render_versions(const State& st) -> Element {
    Elements rows;
    if (st.ver_loading) {
        rows.push_back(text("  loading versions…") | color(Color::Yellow));
    } else if (st.versions.empty()) {
        rows.push_back(text("  no versions found") | ftxui::dim);
    } else {
        const std::string* cur = find_dep(st.installed, st.ver_pkg);
        auto row_of = [&](const auto& indexed) -> Element {
            const auto& [i, version] = indexed;
            const bool installed = cur != nullptr && *cur == version;
            const bool sel = std::cmp_equal(i, st.ver_cur);
            Element row = text(std::string("  ") + (installed ? " ✔ " : "   ") + ref_version(version));
            if (installed) {
                row = row | color(Color::Green);
            }
            return sel ? (row | inverted | focus) : row;
        };
        std::ranges::copy(std::views::zip(std::views::iota(0UZ), st.versions) | std::views::transform(row_of),
                          std::back_inserter(rows));
    }
    const Element body = vbox(std::move(rows)) | yframe | size(HEIGHT, LESS_THAN, 20) | size(WIDTH, EQUAL, 44);
    return window(text(" versions: " + st.ver_pkg + " ") | bold,
                  vbox({body, separator(), text(" [enter] select  [esc] back ") | ftxui::dim | center})) |
           clear_under | center;
}

auto render(const State& st) -> Element {
    const View tab_view = st.view == View::Versions ? st.ver_origin : st.view;
    std::string hints;
    Element content;
    if (tab_view == View::Installed) {
        content = render_installed(st);
        hints = " [↑↓] navigate  [enter/v] pick version  [u] upgrade  [r] remove  [tab] search  [q] quit ";
    } else {
        content = render_search(st);
        hints = " [↑↓] navigate  [enter] add latest  [v] pick version  [esc] clear  [tab] installed ";
    }
    if (st.view == View::Versions) {
        hints = " [↑↓] navigate  [enter] select version  [esc] back  [q] quit ";
    }

    Element status = text("");
    if (!st.status.text.empty()) {
        status = text("  " + st.status.text) | color(st.status.ok ? Color::Green : Color::Yellow);
    } else if (tui().bg_failed) {
        status = text("  a conan lookup failed; results may be incomplete") | color(Color::Yellow);
    }
    Element page = vbox({
        text(" revet packages ") | bold | color(Color::Cyan) | center,
        separator() | color(Color::Cyan),
        hbox({text(" "), tab("Installed", tab_view == View::Installed), text(" "),
              tab("Search", tab_view == View::Search), filler(), text("[tab] switch ") | ftxui::dim}),
        text(""),
        content | flex,
        status,
        text(hints) | color(Color::Cyan) | ftxui::dim,
    });
    if (st.view == View::Versions) {
        return dbox({page, render_versions(st)});
    }
    return page;
}

// ── Keys ────────────────────────────────────────────────────────────────────

// NOLINTBEGIN(bugprone-exception-escape)
void schedule_search(State& st) {
    const unsigned gen = ++st.query_gen;
    st.status = {};
    SearchDebouncer& d = tui().debouncer;
    bool need_spawn = false;
    {
        const std::scoped_lock lock(d.mu);
        d.pending_gen = gen;
        d.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(450);
        d.armed = true;
        if (!d.started) {
            d.started = true;
            need_spawn = true;
        }
    }
    if (need_spawn) {
        in_background([](const std::stop_token& stop) -> void {
            SearchDebouncer& deb = tui().debouncer;
            std::unique_lock lock(deb.mu);
            while (!stop.stop_requested()) {
                if (!deb.armed) {
                    deb.cv.wait(lock, stop, [&] -> bool { return deb.armed; });
                    if (stop.stop_requested()) {
                        break;
                    }
                }
                const auto target = deb.deadline;
                const unsigned cur_gen = deb.pending_gen;
                (void)deb.cv.wait_until(lock, stop, target, [&] -> bool { return deb.pending_gen != cur_gen; });
                if (stop.stop_requested()) {
                    break;
                }
                if (deb.pending_gen != cur_gen) {
                    continue;
                }
                deb.armed = false;
                lock.unlock();
                post([cur_gen] -> void {
                    State& s = *tui().st;
                    if (cur_gen != s.query_gen || s.view != View::Search) {
                        return;
                    }
                    s.results.clear();
                    s.searching = !s.query.empty() && is_valid_search_query(s.query);
                    if (s.searching) {
                        bg_search(s.query);
                    }
                });
                lock.lock();
            }
        });
    }
    d.cv.notify_one();
}
// NOLINTEND(bugprone-exception-escape)

auto on_installed(State& st, const Event& e) -> bool {
    const auto n = static_cast<int>(st.installed.size());
    if (e == Event::Character('q') || e == Event::Escape) {
        tui().screen->Exit();
    } else if (e == Event::Tab) {
        st.view = View::Search;
        st.status = {};
    } else if (e == Event::ArrowUp) {
        st.inst_cur = std::max(0, st.inst_cur - 1);
    } else if (e == Event::ArrowDown) {
        st.inst_cur = (n != 0) ? std::min(n - 1, st.inst_cur + 1) : 0;
    } else if ((e == Event::Return || e == Event::Character('v')) && n != 0) {
        open_versions(st, st.installed.at(static_cast<size_t>(st.inst_cur)).first, View::Installed);
    } else if (e == Event::Character('u') && n != 0) {
        const std::string name = st.installed.at(static_cast<size_t>(st.inst_cur)).first;
        const auto lat = st.latest.find(name);
        if (lat == st.latest.end()) {
            st.status = {.text = "Still checking latest version for " + name + "…"};
        } else if (lat->second != *find_dep(st.installed, name)) {
            const std::string ref = lat->second;
            if (set_dep(st, name, ref)) {
                st.status = {.text = "✔ upgraded " + name + " → " + ref_version(ref) + "  (run revet build)",
                             .ok = true};
            }
        } else {
            st.status = {.text = name + " is already at latest (" + ref_version(lat->second) + ")"};
        }
    } else if (e == Event::Character('r') && n != 0) {
        const std::string name = st.installed.at(static_cast<size_t>(st.inst_cur)).first;
        const std::string content = remove_dep(read_toml(), name).first;
        write_toml(content);
        st.installed = deps_from_toml(content);
        invalidate();
        st.inst_cur = std::clamp(st.inst_cur, 0, std::max(0, static_cast<int>(st.installed.size()) - 1));
        st.status = {.text = "✔ removed " + name + "  (run revet build)", .ok = true};
    } else {
        return false;
    }
    return true;
}

auto on_search(State& st, const Event& e) -> bool {
    const auto n = static_cast<int>(st.results.size());
    if ((e == Event::Escape && st.query.empty()) || e == Event::Tab) {
        st.view = View::Installed;
        st.status = {};
    } else if (e == Event::Escape) {
        st.query.clear(); // a second Esc goes back to Installed
        schedule_search(st);
    } else if (e == Event::Backspace) {
        if (!st.query.empty()) {
            st.query.pop_back();
        }
        schedule_search(st);
    } else if (e == Event::ArrowUp) {
        st.srch_cur = std::max(0, st.srch_cur - 1);
    } else if (e == Event::ArrowDown) {
        st.srch_cur = (n != 0) ? std::min(n - 1, st.srch_cur + 1) : 0;
    } else if (e == Event::Return && n != 0) {
        auto [name, ref] = st.results.at(static_cast<size_t>(st.srch_cur));
        if (set_dep(st, name, ref)) {
            drop_installed_from_results(st);
            st.status = {.text = "✔ added " + ref + "  (run revet build to install)", .ok = true};
            bg_latest({name});
        }
    } else if (e == Event::Character('v') && n != 0) {
        open_versions(st, st.results.at(static_cast<size_t>(st.srch_cur)).first, View::Search);
    } else if (e.is_character() && e.character().size() == 1) {
        const char ch = e.character().at(0);
        const auto u = static_cast<unsigned char>(ch);
        const bool ok_char = std::isalnum(u) != 0 || ch == '_' || ch == '-' || ch == '.' || ch == '+';
        if (ok_char && (!st.query.empty() || ch != '-')) {
            st.query += ch;
            schedule_search(st);
        }
    } else {
        return false;
    }
    return true;
}

auto on_versions(State& st, const Event& e) -> bool {
    const auto n = static_cast<int>(st.versions.size());
    if (e == Event::Escape || e == Event::Character('q')) {
        st.view = st.ver_origin;
        st.status = {};
    } else if (e == Event::ArrowUp) {
        st.ver_cur = std::max(0, st.ver_cur - 1);
    } else if (e == Event::ArrowDown) {
        st.ver_cur = (n != 0) ? std::min(n - 1, st.ver_cur + 1) : 0;
    } else if (e == Event::Return && n != 0) {
        const std::string ref = st.versions.at(static_cast<size_t>(st.ver_cur));
        if (set_dep(st, st.ver_pkg, ref)) {
            if (st.ver_origin == View::Search) {
                drop_installed_from_results(st);
            }
            st.view = st.ver_origin;
            st.status = {.text = "✔ set " + st.ver_pkg + " → " + ref_version(ref) + "  (run revet build)", .ok = true};
        }
    } else {
        return false;
    }
    return true;
}

} // namespace

auto cmd_packages() -> int {
    // Never freed: background threads may still post to them after the screen closes.
    tui().screen = new App(App::Fullscreen()); // NOLINT(cppcoreguidelines-owning-memory)
    tui().st = new State();                    // NOLINT(cppcoreguidelines-owning-memory)
    State& st = *tui().st;
    st.installed = deps_from_toml(read_toml());
    if (!st.installed.empty()) {
        bg_latest(st.installed | std::views::keys | std::ranges::to<std::vector<std::string>>());
    }

    const auto ui = Renderer([] -> Element { return render(*tui().st); }) | CatchEvent([](const Event& e) -> bool {
                        State& s = *tui().st;
                        if (e == Event::Custom) {
                            return true;
                        }
                        switch (s.view) {
                            case View::Installed:
                                return on_installed(s, e);
                            case View::Search:
                                return on_search(s, e);
                            case View::Versions:
                                return on_versions(s, e);
                        }
                        return false;
                    });
    tui().screen->Loop(ui);
    return 0;
}

} // namespace revet::cli
