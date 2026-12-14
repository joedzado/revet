// Auto-generated — do not edit
#pragma once
#include <revet/css.hpp>

namespace styles {

#line 79 "<PROJ>/app/styles/layout.css"
inline constexpr html::named_class btn_icon{"btn-icon"};
#line 88 "<PROJ>/app/styles/layout.css"
inline constexpr html::named_class or_{"or"};
#line 88 "<PROJ>/app/styles/layout.css"
inline constexpr html::named_class not_{"not"};
#line 89 "<PROJ>/app/styles/layout.css"
inline constexpr html::named_class float_end{"float-end"};
#line 89 "<PROJ>/app/styles/layout.css"
inline constexpr html::named_class default_{"default"};
} // namespace styles

namespace ids {

inline constexpr html::id sb_cb{"sb-cb"};
inline constexpr html::id sidebar{"sidebar"};
inline constexpr html::id wrap{"wrap"};

} // namespace ids

namespace html::detail {
inline constexpr std::string_view _all_css_sv = "@font-face{font-family: 'JetBrains Mono';font-style: normal;font-weight: 400;font-display: block;src: url('/fonts/JetBrainsMono-Regular.woff2') format('woff2');}@font-face{font-family: 'JetBrains Mono';font-style: italic;font-weight: 400;font-display: block;src: url('/fonts/JetBrainsMono-Italic.woff2') format('woff2');}@font-face{font-family: 'JetBrains Mono';font-style: normal;font-weight: 500;font-display: block;src: url('/fonts/JetBrainsMono-Medium.woff2') format('woff2');}@font-face{font-family: 'JetBrains Mono';font-style: italic;font-weight: 500;font-display: block;src: url('/fonts/JetBrainsMono-MediumItalic.woff2') format('woff2');}@font-face{font-family: 'IBM Plex Sans';font-style: normal;font-weight: 300 500;font-display: block;src: url('/fonts/ibm-plex-sans.woff2') format('woff2');}*,*::before,*::after{box-sizing:border-box;margin:0;padding:0}:root{--sw: 272px;--hh: 56px;--r: 6px;--shadow-sm: 0 8px 24px rgba(0,0,0,.12);--shadow-lg: 0 20px 60px rgba(0,0,0,.22);--shadow-bd: rgba(0,0,0,.5);--mono: 'JetBrains Mono', monospace;}@media (prefers-color-scheme: dark){body{--bg: #060b14;--surface: #0c1220;--surface2: #111927;--border: #1c2a3a;--text: #e0e8f4;--muted: #7086a0;--accent: #38bdf8;--accent-dim: #0ea5e9;--accent-fg: #001220;--code-bg: #040810;--code-fg: #7dd3fc;--ok: #4ade80;--ok-bg: #042011;--ok-bd: #166534;--err: #fca5a5;--err-bg: #3b0808;--err-bd: #991b1b;--focus-ring: rgba(56,189,248,.15);}}body{--bg: #f4f1eb;--surface: #eae7e0;--surface2: #dedad2;--border: #cdc9bf;--text: #1b1916;--muted: #6c6860;--accent: #2563eb;--accent-dim: #1d4ed8;--accent-fg: #fff;--code-bg: #e4e0d8;--code-fg: #1e293b;--ok: #166534;--ok-bg: #dcfce7;--ok-bd: #86efac;--err: #991b1b;--err-bg: #fee2e2;--err-bd: #fca5a5;--focus-ring: rgba(37,99,235,.2);font-family: 'IBM Plex Sans', sans-serif;background: var(--bg);color: var(--text);line-height: 1.65;font-size: 16px;-webkit-font-smoothing: antialiased;color-scheme: light dark;}#sidebar{position: fixed;top: 0;left: 0;width: var(--sw);height: 100vh;background: var(--surface);border-right: 1px solid var(--border);display: flex;flex-direction: column;z-index: 200;transform: translateX(calc(-1 * var(--sw)));overflow: hidden;transition: transform 0.2s ease-in-out;}.btn-icon{background: none;border: none;padding: 4px 8px;cursor: pointer;font-size: 1.1rem;color: var(--text);display: flex;align-items: center;justify-content: center;border-radius: var(--r);transition: background 0.1s;}.or, .not{opacity: .6}.float-end, .default{float: right}#sb-cb{position:absolute;opacity:0;width:0;height:0;pointer-events:none;}body:has(#sb-cb:checked) #sidebar{transform: translateX(0);}@media (min-width: 769px){body:has(#sb-cb:checked) #wrap{margin-left: var(--sw);}}";
inline constexpr std::string_view _all_css_url = "/_app/styles.aac9f04920.css";
inline const bool _all_css_init = ([]{{ set_static_css(_all_css_sv, _all_css_url); return true; }})();
} // namespace html::detail
