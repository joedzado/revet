#pragma once
// Flame graphs for revet_perf: fold profiler output into collapsed stacks, render a self-contained SVG.
//
//   fold_sample()       macOS `sample` call-graph text   -> folded stacks
//   fold_perf_script()  Linux `perf script` output       -> folded stacks
//   load_folded()       Brendan Gregg collapsed format ("a;b;c 42") -> folded stacks
//   render_flame_svg()  folded stacks -> SVG (click to zoom, hover for counts, Ctrl-F search)

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <ranges>
#include <revet/html.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace revet_perf::flame {

using Folded = std::map<std::string, std::uint64_t>; // "root;child;leaf" -> self samples

namespace detail {

inline auto trim(std::string_view s) -> std::string_view {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

// Drop argument lists, ABI tags and noise so frames from different call sites merge.
inline auto clean_frame(std::string_view f) -> std::string {
    f = trim(f);
    std::string out;
    out.reserve(f.size());
    int paren = 0;
    int angle = 0;
    for (std::size_t i = 0; i < f.size(); ++i) {
        const char c = f[i];
        // Keep "(anonymous namespace)" and "operator()" readable; elide other parenthesised arg lists.
        if (c == '(' && paren == 0) {
            if (f.substr(i).starts_with("(anonymous namespace)")) {
                out += "(anon)";
                i += std::string_view("(anonymous namespace)").size() - 1;
                continue;
            }
            if (out.ends_with("operator")) {
                out += "()";
                if (f.substr(i).starts_with("()")) {
                    i += 1;
                    continue;
                }
            }
            ++paren;
            continue;
        }
        if (paren > 0) {
            if (c == '(') {
                ++paren;
            } else if (c == ')') {
                --paren;
            }
            continue;
        }
        // Collapse deeply nested template args beyond depth 1 to keep labels short.
        if (c == '<') {
            ++angle;
            if (angle == 1) {
                out += '<';
            } else if (angle == 2) {
                out += "…";
            }
            continue;
        }
        if (c == '>') {
            if (angle == 1) {
                out += '>';
            }
            angle = std::max(0, angle - 1);
            continue;
        }
        if (angle >= 2) {
            continue;
        }
        if (c == ';') {
            out += ':'; // ';' is the folded-stack separator
            continue;
        }
        out += c;
    }
    // libc++ inline namespace noise
    for (const std::string_view noise : {"std::__1::", "std::__fs::"}) {
        for (std::size_t p = out.find(noise); p != std::string::npos; p = out.find(noise, p)) {
            out.replace(p, noise.size(), "std::");
        }
    }
    return std::string(trim(out));
}

} // namespace detail

// macOS `sample <pid> N -f out.txt`: the "Call graph:" section is an indented tree of inclusive counts.
//   + ! : 38 html::Buf::append_escaped(std::string_view)  (in revet_perf) + 20  [0x...]
// Depth comes from the column of the count; self = inclusive - sum(children).
inline auto fold_sample(std::string_view text, std::string_view only_thread = {}) -> Folded {
    Folded out;
    const auto start = text.find("Call graph:");
    if (start == std::string_view::npos) {
        return out;
    }
    text.remove_prefix(start);
    const auto stop = text.find("\nTotal number in stack");
    if (stop != std::string_view::npos) {
        text = text.substr(0, stop);
    }

    struct Frame {
        std::size_t col;
        std::string name;
        std::uint64_t count;
        std::uint64_t child_sum;
    };
    std::vector<Frame> stack;
    bool thread_ok = true;

    auto pop_to = [&](std::size_t col) -> void {
        while (!stack.empty() && stack.back().col >= col) {
            const Frame f = std::move(stack.back());
            stack.pop_back();
            if (f.count > f.child_sum && thread_ok) {
                std::string key;
                for (const auto& s : stack) {
                    key += s.name;
                    key += ';';
                }
                key += f.name;
                out[key] += f.count - f.child_sum;
            }
            if (!stack.empty()) {
                stack.back().child_sum += f.count;
            }
        }
    };

    for (auto line_r : text | std::views::split('\n')) {
        std::string_view line(line_r.begin(), line_r.end());
        if (line.starts_with("Call graph:")) {
            continue;
        }
        // Column of first digit after the tree-drawing prefix.
        std::size_t col = 0;
        while (col < line.size() &&
               (line[col] == ' ' || line[col] == '+' || line[col] == '!' || line[col] == ':' || line[col] == '|')) {
            ++col;
        }
        if (col >= line.size() || line[col] < '0' || line[col] > '9') {
            continue;
        }
        std::uint64_t count = 0;
        const auto* const b = line.data() + col;
        const auto [p, ec] = std::from_chars(b, line.data() + line.size(), count);
        if (ec != std::errc{}) {
            continue;
        }
        std::string_view rest = line.substr(static_cast<std::size_t>(p - line.data()));
        rest = detail::trim(rest);
        if (const auto in = rest.find("  (in "); in != std::string_view::npos) {
            rest = rest.substr(0, in);
        } else if (const auto br = rest.find("  ["); br != std::string_view::npos) {
            rest = rest.substr(0, br);
        }
        pop_to(col);
        std::string name;
        if (stack.empty() && rest.starts_with("Thread_")) {
            // Thread root: "Thread_123   DispatchQueue_1: com.apple.main-thread  (serial)"
            const auto sp = rest.find("  ");
            const std::string_view tail =
                sp == std::string_view::npos ? std::string_view{} : detail::trim(rest.substr(sp));
            name = tail.empty() ? std::string("thread") : std::string(tail.substr(0, tail.find("  ")));
            thread_ok = only_thread.empty() || rest.contains(only_thread);
            name = "[" + detail::clean_frame(name) + "]";
        } else {
            name = detail::clean_frame(rest);
        }
        stack.push_back({col, std::move(name), count, 0});
    }
    pop_to(0);
    return out;
}

// Linux `perf script` (default format): a header line per sample, then indented "addr sym+off (dso)" frames,
// leaf first, blank line between samples.
inline auto fold_perf_script(std::string_view text) -> Folded {
    Folded out;
    std::vector<std::string> frames;
    std::string comm;
    auto flush = [&]() -> void {
        if (frames.empty()) {
            return;
        }
        std::string key = comm.empty() ? std::string("[process]") : "[" + comm + "]";
        for (auto& frame : std::views::reverse(frames)) {
            key += ';';
            key += frame;
        }
        ++out[key];
        frames.clear();
    };
    for (auto line_r : text | std::views::split('\n')) {
        std::string_view line(line_r.begin(), line_r.end());
        if (detail::trim(line).empty()) {
            flush();
            continue;
        }
        if (line.front() != ' ' && line.front() != '\t') {
            flush();
            comm = std::string(line.substr(0, line.find_first_of(" \t")));
            continue;
        }
        std::string_view f = detail::trim(line);
        if (const auto sp = f.find(' '); sp != std::string_view::npos) {
            f = f.substr(sp + 1); // drop address
        }
        if (const auto dso = f.rfind(" ("); dso != std::string_view::npos) {
            f = f.substr(0, dso);
        }
        if (const auto plus = f.rfind("+0x"); plus != std::string_view::npos) {
            f = f.substr(0, plus);
        }
        frames.push_back(detail::clean_frame(f));
    }
    flush();
    return out;
}

inline auto load_folded(std::string_view text) -> Folded {
    Folded out;
    for (auto line_r : text | std::views::split('\n')) {
        const std::string_view line = detail::trim(std::string_view(line_r.begin(), line_r.end()));
        const auto sp = line.rfind(' ');
        if (sp == std::string_view::npos) {
            continue;
        }
        std::uint64_t n = 0;
        const auto tail = line.substr(sp + 1);
        if (std::from_chars(tail.data(), tail.data() + tail.size(), n).ec != std::errc{}) {
            continue;
        }
        out[std::string(line.substr(0, sp))] += n;
    }
    return out;
}

// Off-CPU leaves: threads parked in the kernel. `sample` records them like running frames, so an idle pool
// would otherwise swamp the graph. Dropped by default (revet_perf --idle keeps them).
inline auto is_idle_leaf(std::string_view leaf) -> bool {
    static constexpr std::array<std::string_view, 16> idle{
        "__psynch_cvwait", "__semwait_signal", "kevent",        "kevent64",           "__select",     "poll",
        "__poll",          "mach_msg2_trap",   "mach_msg_trap", "__workq_kernreturn", "__sigsuspend", "nanosleep",
        "__ulock_wait",    "__ulock_wait2",    "epoll_wait",    "futex_wait",
    };
    return std::ranges::contains(idle, leaf) || leaf.starts_with("__futex") || leaf == "do_syscall_64";
}

inline auto drop_idle(const Folded& f) -> Folded {
    Folded out;
    for (const auto& [stack, n] : f) {
        const auto semi = stack.rfind(';');
        const std::string_view leaf =
            semi == std::string::npos ? std::string_view(stack) : std::string_view(stack).substr(semi + 1);
        if (!is_idle_leaf(leaf)) {
            out.emplace(stack, n);
        }
    }
    return out;
}

inline auto to_folded_text(const Folded& f) -> std::string {
    std::string out;
    for (const auto& [k, v] : f) {
        out += std::format("{} {}\n", k, v);
    }
    return out;
}

// Self time per frame name (leaf), highest first: the "where does time go" table.
struct TopEntry {
    std::string name;
    std::uint64_t self = 0;
    std::uint64_t total = 0; // inclusive (counted once per stack)
};

inline auto top_frames(const Folded& f, std::size_t limit = 25) -> std::pair<std::vector<TopEntry>, std::uint64_t> {
    std::map<std::string, TopEntry, std::less<>> agg;
    std::uint64_t all = 0;
    for (const auto& [stack, n] : f) {
        all += n;
        std::vector<std::string_view> parts;
        for (auto p : std::string_view(stack) | std::views::split(';')) {
            parts.emplace_back(p.begin(), p.end());
        }
        if (parts.empty()) {
            continue;
        }
        const std::string leaf(parts.back());
        auto& e = agg[leaf];
        e.name = leaf;
        e.self += n;
        std::ranges::sort(parts);
        const auto [first, last] = std::ranges::unique(parts);
        parts.erase(first, last);
        for (const auto part : parts) {
            auto& t = agg[std::string(part)];
            t.name = std::string(part);
            t.total += n;
        }
    }
    std::vector<TopEntry> v;
    v.reserve(agg.size());
    for (auto& [_, e] : agg) {
        v.push_back(std::move(e));
    }
    std::ranges::sort(v, [](const TopEntry& a, const TopEntry& b) -> bool { return a.self > b.self; });
    if (v.size() > limit) {
        v.resize(limit);
    }
    return {std::move(v), all};
}

namespace detail {

struct Node {
    std::string name;
    std::uint64_t total = 0;
    std::vector<std::unique_ptr<Node>> kids;
    auto child(std::string_view n) -> Node& {
        for (auto& k : kids) {
            if (k->name == n) {
                return *k;
            }
        }
        kids.push_back(std::make_unique<Node>());
        kids.back()->name = std::string(n);
        return *kids.back();
    }
};

// Warm palette keyed by name hash (stable across runs so A/B graphs look alike).
inline auto color_for(std::string_view name) -> std::string {
    std::uint32_t h = 2166136261U;
    for (const char c : name) {
        h = (h ^ static_cast<unsigned char>(c)) * 16777619U;
    }
    const bool sys = name.starts_with("_") || name.starts_with("std::") || name.contains("(in lib") ||
                     name.starts_with("[") || name.starts_with("DYLD");
    if (sys) {
        return std::format("rgb({},{},{})", 120 + (h % 50), 160 + ((h >> 8) % 50), 200 + ((h >> 16) % 40));
    }
    return std::format("rgb({},{},{})", 205 + (h % 50), 80 + ((h >> 8) % 120), 40 + ((h >> 16) % 50));
}

inline auto depth_of(const Node& n) -> int {
    int d = 0;
    for (const auto& k : n.kids) {
        d = std::max(d, depth_of(*k));
    }
    return d + 1;
}

struct Layout {
    double width;
    double frame_h;
    std::uint64_t total;
    int max_depth;
};

inline void emit(html::Buf& b, const Node& n, int depth, double x, const Layout& L, const std::string& path) {
    const double w = L.width * static_cast<double>(n.total) / static_cast<double>(L.total);
    if (w < 0.1) {
        return;
    }
    const double y = (L.max_depth - depth - 1) * L.frame_h;
    const double pct = 100.0 * static_cast<double>(n.total) / static_cast<double>(L.total);
    b.open("g").attr("class", "f").attr("data-x", x, 2).attr("data-w", w, 2).attr("data-d", depth).gt();
    b.open("title").gt().text(std::format("{} ({} samples, {:.2f}%)", n.name, n.total, pct)).close("title");
    b.open("rect")
        .attr_unchecked("x", x, 2)
        .attr_unchecked("y", y, 1)
        .attr_unchecked("width", std::max(0.0, w - 0.5), 2)
        .attr_unchecked("height", L.frame_h - 1, 1)
        .attr("fill", color_for(n.name))
        .self_close();
    b.open("text").attr_unchecked("x", x + 3, 2).attr_unchecked("y", y + L.frame_h - 5, 1).gt();
    const auto max_chars = static_cast<std::size_t>(std::max(0.0, (w - 6) / 6.6));
    if (max_chars >= 3) {
        if (n.name.size() <= max_chars) {
            b.text(n.name);
        } else {
            b.text(std::string_view(n.name).substr(0, max_chars - 2)).text("..");
        }
    }
    b.close("text");
    b.close("g");
    double cx = x;
    for (const auto& k : n.kids) {
        emit(b, *k, depth + 1, cx, L, path);
        cx += L.width * static_cast<double>(k->total) / static_cast<double>(L.total);
    }
}

} // namespace detail

// Self-contained SVG flame graph; open in a browser. Click a frame to zoom, click the root to reset.
inline auto render_flame_svg(const Folded& folded, std::string_view title, double width = 1600.0) -> std::string {
    detail::Node root;
    root.name = "all";
    for (const auto& [stack, n] : folded) {
        root.total += n;
        detail::Node* cur = &root;
        for (auto part : std::string_view(stack) | std::views::split(';')) {
            cur = &cur->child(std::string_view(part.begin(), part.end()));
            cur->total += n;
        }
    }
    // Widest children first reads better than alphabetical.
    auto sort_rec = [](auto& self, detail::Node& n) -> void {
        std::ranges::sort(n.kids, [](const auto& a, const auto& b) -> bool { return a->name < b->name; });
        for (auto& k : n.kids) {
            self(self, *k);
        }
    };
    sort_rec(sort_rec, root);

    const detail::Layout L{
        .width = width,
        .frame_h = 17.0,
        .total = std::max<std::uint64_t>(root.total, 1),
        .max_depth = detail::depth_of(root),
    };
    const double pad_top = 40.0;
    const double height = (L.max_depth * L.frame_h) + pad_top + 20.0;

    html::Buf b(1 << 20);
    b.raw(R"(<?xml version="1.0" standalone="no"?>)").raw("\n");
    b.open("svg")
        .attr_unchecked("xmlns", "http://www.w3.org/2000/svg")
        .attr_unchecked("width", width + 20, 0)
        .attr_unchecked("height", height, 0)
        .attr("viewBox", std::format("0 0 {:.0f} {:.0f}", width + 20, height))
        .attr_unchecked("font-family", "ui-monospace,Menlo,monospace")
        .attr_unchecked("font-size", "11")
        .gt();
    b.open("style").gt().raw(".f text{pointer-events:none;fill:#111}.f:hover rect{stroke:#000;stroke-width:.6}"
                             ".f{cursor:pointer}.hl rect{fill:#e0f!important}#d{fill:#333}");
    b.close("style");
    b.open("rect").attr_unchecked("width", "100%").attr_unchecked("height", "100%").attr_unchecked("fill", "#f8f6f0");
    b.self_close();
    b.open("text").attr_unchecked("x", 10).attr_unchecked("y", 18).attr_unchecked("font-size", "15");
    b.gt().text(std::format("{} — {} samples", title, root.total)).close("text");
    b.open("text").attr_unchecked("id", "d").attr_unchecked("x", 10).attr_unchecked("y", 34).gt().close("text");
    b.open("g").attr_unchecked("transform", std::format("translate(10,{:.0f})", pad_top)).gt();
    detail::emit(b, root, 0, 0.0, L, {});
    b.close("g");
    // ~30 lines of zoom/search; no dependencies.
    b.open("script")
        .gt()
        .raw(R"JS(<![CDATA[
(function(){
const W=)JS")
        .raw(std::format("{:.2f}", width))
        .raw(R"JS(;
const gs=[...document.querySelectorAll('g.f')];
const d=document.getElementById('d');
const data=gs.map(g=>({g,x:+g.dataset.x,w:+g.dataset.w,dep:+g.dataset.d,r:g.querySelector('rect'),t:g.querySelector('text'),n:g.querySelector('title').textContent}));
data.forEach(o=>{o.label=o.n.replace(/ \(\d+ samples.*$/,'');});
function lay(x0,w0,dep0){const k=W/w0;for(const o of data){
 const inside=o.x>=x0-1e-6&&o.x+o.w<=x0+w0+1e-6;
 const show=(o.dep<dep0)?(o.x<=x0+1e-6&&o.x+o.w>=x0+w0-1e-6):inside;
 if(!show){o.g.style.display='none';continue;}o.g.style.display='';
 const nx=Math.max(0,(o.x-x0)*k),nw=Math.min(W,o.w*k);
 o.r.setAttribute('x',nx);o.r.setAttribute('width',Math.max(0,nw-.5));
 o.t.setAttribute('x',nx+3);const m=Math.floor((nw-6)/6.6);
 o.t.textContent=m<3?'':(o.label.length<=m?o.label:o.label.slice(0,m-2)+'..');}}
for(const o of data){o.g.addEventListener('click',()=>{o.dep===0?lay(0,W,0):lay(o.x,o.w,o.dep);});
 o.g.addEventListener('mouseover',()=>{d.textContent=o.n;});}
document.addEventListener('keydown',e=>{if((e.ctrlKey||e.metaKey)&&e.key==='f'){e.preventDefault();
 const q=prompt('Search frames (regex)');if(q===null)return;let re;try{re=new RegExp(q);}catch{return;}
 let hit=0;for(const o of data){const m=q&&re.test(o.label);o.g.classList.toggle('hl',!!m);}
 const tot=data[0]?data[0].w:1;const seen=[];for(const o of data){if(o.g.classList.contains('hl')&&!seen.some(s=>o.x>=s.x&&o.x+o.w<=s.x+s.w)){seen.push(o);hit+=o.w;}}
 d.textContent=q?`match "${q}": ${(100*hit/tot).toFixed(2)}%`:'';}});
})();
]]>)JS");
    b.close("script");
    b.close("svg");
    return std::move(b).str();
}

} // namespace revet_perf::flame
