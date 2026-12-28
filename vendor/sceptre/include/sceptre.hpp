#pragma once
// sceptre — Value-level consteval compile-time regular expressions (C++23).
// Zero template-type recursion: each pattern compiles via a single consteval pass
// into a compact byte-class-compressed DFA + Thompson bytecode + literal prefix /
// first-byte prefilter, sharing one non-templated runtime engine.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__GNUC__) || defined(__clang__)
#define SCEPTRE_SIMD 1
#else
#define SCEPTRE_SIMD 0
#endif

namespace sceptre {

template <std::size_t N> struct FixedString {
    char data[N]{};
    static constexpr std::size_t size = N > 0 ? N - 1 : 0;

    consteval FixedString(const char (&s)[N]) noexcept {
        for (std::size_t i = 0; i < N; ++i) {
            data[i] = s[i];
        }
    }
    [[nodiscard]] constexpr auto view() const noexcept -> std::string_view { return {data, size}; }
};

struct Span {
    std::size_t begin = npos;
    std::size_t end = npos;
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return begin != npos; }
    [[nodiscard]] constexpr auto to_view(std::string_view input) const noexcept -> std::string_view {
        return begin == npos ? std::string_view{} : input.substr(begin, end - begin);
    }
};

struct CaptureView {
    std::string_view sv{};
    bool matched = false;

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return matched; }
    [[nodiscard]] constexpr auto to_view() const noexcept -> std::string_view { return sv; }
    [[nodiscard]] constexpr auto size() const noexcept -> std::size_t { return sv.size(); }
    [[nodiscard]] constexpr auto data() const noexcept -> const char* { return sv.data(); }
    [[nodiscard]] constexpr operator std::string_view() const noexcept { return sv; }
};

template <std::size_t NumCaps> struct MatchResult {
    bool ok = false;
    std::array<CaptureView, NumCaps> caps{};

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return ok; }
    [[nodiscard]] constexpr auto to_view() const noexcept -> std::string_view { return caps[0].sv; }
    [[nodiscard]] constexpr auto size() const noexcept -> std::size_t { return caps[0].sv.size(); }

    template <std::size_t I> [[nodiscard]] constexpr auto get() const noexcept -> CaptureView {
        static_assert(I < NumCaps, "capture group index out of range");
        return caps[I];
    }
};

namespace detail {

// ── Limits & Encoding Constants ──────────────────────────────────────────────

constexpr std::size_t kAlphabetSize = 256;
constexpr std::size_t kBitSetWords = 4;
constexpr unsigned kWordBits = 64;
constexpr unsigned kWordShift = 6;
constexpr unsigned kWordMask = kWordBits - 1;
constexpr std::uint64_t kAllBits64 = ~std::uint64_t{0};

constexpr std::size_t kMaxInsts = 256;
constexpr std::size_t kMaxDfaInsts = 64;
constexpr std::size_t kMaxClasses = 48;
constexpr std::size_t kMaxCaps = 16;
constexpr std::size_t kMaxPrefix = 32;
constexpr std::size_t kMaxAlts = 32;
constexpr std::size_t kMaxDfaStates = 96;
constexpr std::size_t kMaxEqClasses = 48;
constexpr int kMaxSigBits = 128;

constexpr std::size_t kMaxFirstBytes = 4;
constexpr std::size_t kMaxPrefixTuples = 5;
constexpr std::size_t kMaxBoundedOffset = 64;
constexpr std::size_t kMaxOffset16 = 0xFFFF;
constexpr int kUnboundedQuantifier = -2;

constexpr std::uint8_t kDeadState = 0xFF;
constexpr std::uint16_t kDeadTrans = 0xFFFF;
constexpr std::uint16_t kAcceptBit = 0x8000;
constexpr std::uint16_t kStateMask = 0x7FFF;

constexpr std::uint8_t kOnePassLitPad = 0x7F;
constexpr std::uint8_t kOnePassClassMask = 0x7F;
constexpr std::uint8_t kOnePassEofBit = 0x80;
constexpr std::uint16_t kMaxOnePassClassIdx = 127;
constexpr std::size_t kMaxOnePassLitLen = 16;

constexpr std::uint16_t kCap1StartSlot = 2;
constexpr std::uint16_t kCap1EndSlot = 3;

constexpr int kAnchorUsableBonus = 1000;
constexpr int kAnchorLenWeight = 20;

constexpr std::size_t kPikeMaxThreads = 64;
constexpr std::size_t kPikeMaxSlots = 8;
constexpr std::uint32_t kNoSlot = 0xFFFFFFFFU;

constexpr std::size_t kSimdWidth = 16;
constexpr std::size_t kSimdWidth2 = kSimdWidth * 2;
constexpr std::size_t kSimdWidth4 = kSimdWidth * 4;
constexpr std::size_t kLaneBytes = 8;
constexpr unsigned kByteBitShift = 3;
constexpr std::uint64_t kByteMask = 0xFFULL;
constexpr std::size_t kDfaUnrollStep = 4;

enum class Op : std::uint8_t {
    Match,
    Byte,        // arg = literal byte
    Any,         // any byte != '\n'
    AnyAll,      // any byte
    Class,       // arg = index into cclasses
    Split,       // arg = target1, arg2 = target2 (try arg first)
    Jump,        // arg = target
    Save,        // arg = slot (2*group + 0/1)
    Bol,         // ^
    Eol,         // $
    WordBound,   // \b
    NotWordBound // \B
};

struct Inst {
    Op op = Op::Match;
    std::uint8_t pad = 0; // 1-pass Split metadata: bit 7 = eof_takes_a, bits 0..6 = class_idx (or kOnePassLitPad)
    std::uint16_t arg = 0;
    std::uint16_t arg2 = 0;
};

struct BitSet256 {
    std::uint64_t w[kBitSetWords]{};

    constexpr void set(unsigned c) noexcept { w[c >> kWordShift] |= (std::uint64_t{1} << (c & kWordMask)); }
    [[nodiscard]] constexpr auto test(unsigned c) const noexcept -> bool {
        return (w[c >> kWordShift] & (std::uint64_t{1} << (c & kWordMask))) != 0;
    }
    constexpr void fill_all() noexcept {
        for (auto& x : w) x = kAllBits64;
    }
    constexpr void fill_not_newline() noexcept {
        w[0] |= ~(std::uint64_t{1} << static_cast<unsigned>('\n'));
        w[1] = kAllBits64;
        w[2] = kAllBits64;
        w[3] = kAllBits64;
    }
    constexpr void invert() noexcept {
        for (auto& x : w) x = ~x;
    }
    constexpr void merge(const BitSet256& o) noexcept {
        for (std::size_t i = 0; i < kBitSetWords; ++i) w[i] |= o.w[i];
    }
    [[nodiscard]] constexpr auto intersects(const BitSet256& o) const noexcept -> bool {
        return ((w[0] & o.w[0]) | (w[1] & o.w[1]) | (w[2] & o.w[2]) | (w[3] & o.w[3])) != 0;
    }
    [[nodiscard]] constexpr auto operator==(const BitSet256&) const noexcept -> bool = default;
    [[nodiscard]] constexpr auto empty() const noexcept -> bool { return (w[0] | w[1] | w[2] | w[3]) == 0; }
    [[nodiscard]] constexpr auto single_byte() const noexcept -> int {
        int found = -1;
        for (std::size_t wi = 0; wi < kBitSetWords; ++wi) {
            const std::uint64_t x = w[wi];
            if (x == 0) continue;
            if ((x & (x - 1)) != 0 || found != -1) return -1;
            found = static_cast<int>(wi * kWordBits) + __builtin_ctzll(x);
        }
        return found;
    }
};

[[nodiscard]] constexpr auto is_word_byte(unsigned c) noexcept -> bool {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

constexpr void add_shorthand(BitSet256& bs, char esc) noexcept {
    // Precomputed 256-bit masks for \d, \w, \s (ASCII)
    constexpr std::uint64_t kDigit0 = 0x03FF000000000000ULL; // '0'-'9' (48..57)
    constexpr std::uint64_t kWord0 = 0x03FF000000000000ULL;  // '0'-'9'
    constexpr std::uint64_t kWord1 = 0x07FFFFFE87FFFFFEULL;  // 'A'-'Z' (65..90), '_' (95), 'a'-'z' (97..122)
    constexpr std::uint64_t kSpace0 = (std::uint64_t{1} << ' ') | (std::uint64_t{1} << '\t') |
                                      (std::uint64_t{1} << '\n') | (std::uint64_t{1} << '\r') |
                                      (std::uint64_t{1} << '\f') | (std::uint64_t{1} << '\v');
    switch (esc) {
    case 'd':
        bs.w[0] |= kDigit0;
        break;
    case 'D':
        bs.w[0] |= ~kDigit0;
        bs.w[1] = bs.w[2] = bs.w[3] = kAllBits64;
        break;
    case 'w':
        bs.w[0] |= kWord0;
        bs.w[1] |= kWord1;
        break;
    case 'W':
        bs.w[0] |= ~kWord0;
        bs.w[1] |= ~kWord1;
        bs.w[2] = bs.w[3] = kAllBits64;
        break;
    case 's':
        bs.w[0] |= kSpace0;
        break;
    case 'S':
        bs.w[0] |= ~kSpace0;
        bs.w[1] = bs.w[2] = bs.w[3] = kAllBits64;
        break;
    default:
        break;
    }
}

enum class ReqMode : std::uint8_t { None = 0, CheckOnly = 1, Bounded = 2, PreClass = 3, PrefixPreClass = 4 };

struct BuildProgram {
    std::array<Inst, kMaxInsts> insts{};
    std::size_t n_insts = 0;
    std::array<BitSet256, kMaxClasses> cclasses{};
    std::size_t n_cclasses = 0;
    std::size_t n_caps = 1; // group 0 is whole match
    bool anchored_start = false;
    bool anchored_end = false;
    bool leading_wb = false;
    bool trailing_wb = false;
    bool has_assertions = false;
    bool has_lazy = false;
    std::array<char, kMaxPrefix> prefix{};
    std::size_t prefix_len = 0;
    std::uint8_t prefix_r0 = 0;
    std::uint8_t prefix_r1 = 0;
    std::array<char, kMaxPrefix> req_lit{};
    std::size_t req_lit_len = 0;
    std::uint8_t req_r0 = 0;
    std::uint8_t req_r1 = 0;
    ReqMode req_mode = ReqMode::None;
    std::uint16_t req_min_off = 0;
    std::uint16_t req_max_off = 0;
    BitSet256 req_pre_class{};
    BitSet256 first_bytes{};
    int first_single_byte = -1;
    std::uint8_t first_count = 0; // 1..kMaxFirstBytes if small set, >kMaxFirstBytes otherwise
    std::array<std::uint8_t, kMaxFirstBytes> first_list{};
    std::uint8_t pair_count = 0; // 1..kMaxPrefixTuples exact 2- or 3-byte prefix tuples from DFA
    std::uint8_t pair_len = 0;   // 2 or 3
    std::array<std::uint8_t, kMaxPrefixTuples> pair_b0{};
    std::array<std::uint8_t, kMaxPrefixTuples> pair_b1{};
    std::array<std::uint8_t, kMaxPrefixTuples> pair_b2{};
    bool has_fixed_cap1 = false;
    std::uint16_t cap1_lead = 0;
    std::uint16_t cap1_trail = 0;
    bool is_onepass = false;

    // Optional byte-class-compressed DFA
    bool has_dfa = false;
    std::uint8_t dfa_states = 0;
    std::uint8_t dfa_classes = 0;
    std::array<std::uint8_t, kAlphabetSize> eq_class{};
    std::array<std::uint8_t, kMaxDfaStates> dfa_accept{};
    std::array<std::uint8_t, kMaxDfaStates * kMaxEqClasses> dfa_trans{};

    consteval auto add_class(const BitSet256& bs) -> std::uint16_t {
        for (std::size_t i = 0; i < n_cclasses; ++i) {
            if (cclasses[i] == bs) {
                return static_cast<std::uint16_t>(i);
            }
        }
        if (n_cclasses >= kMaxClasses) {
            throw "sceptre: too many character classes";
        }
        cclasses[n_cclasses] = bs;
        return static_cast<std::uint16_t>(n_cclasses++);
    }

    consteval auto emit(Op op, std::uint16_t arg = 0, std::uint16_t arg2 = 0) -> std::uint16_t {
        if (n_insts >= kMaxInsts) {
            throw "sceptre: pattern too large";
        }
        const auto idx = static_cast<std::uint16_t>(n_insts++);
        insts[idx] = Inst{op, 0, arg, arg2};
        return idx;
    }
};

struct Compiler {
    std::string_view pat;
    std::size_t pos = 0;
    BuildProgram prog{};

    consteval auto eof() const noexcept -> bool { return pos >= pat.size(); }
    consteval auto peek() const noexcept -> char { return pat[pos]; }
    consteval auto get() noexcept -> char { return pat[pos++]; }

    consteval auto decode_escape_char(char c) const noexcept -> char {
        switch (c) {
        case 'n':
            return '\n';
        case 'r':
            return '\r';
        case 't':
            return '\t';
        case 'f':
            return '\f';
        case 'v':
            return '\v';
        default:
            return c;
        }
    }

    consteval void parse_class() {
        BitSet256 bs{};
        bool negate = false;
        if (!eof() && peek() == '^') {
            negate = true;
            ++pos;
        }
        bool first = true;
        while (!eof() && (peek() != ']' || first)) {
            first = false;
            auto read_atom = [&](bool& is_shorthand) -> unsigned {
                is_shorthand = false;
                const char c = get();
                if (c == '\\' && !eof()) {
                    const char e = get();
                    if (e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' || e == 'S') {
                        add_shorthand(bs, e);
                        is_shorthand = true;
                        return 0;
                    }
                    return static_cast<unsigned char>(decode_escape_char(e));
                }
                return static_cast<unsigned char>(c);
            };
            bool sh1 = false;
            const unsigned lo = read_atom(sh1);
            if (!sh1 && pos + 1 < pat.size() && pat[pos] == '-' && pat[pos + 1] != ']') {
                ++pos; // consume '-'
                bool sh2 = false;
                const unsigned hi = read_atom(sh2);
                if (!sh2 && lo <= hi) {
                    for (unsigned c = lo; c <= hi; ++c) {
                        bs.set(c);
                    }
                } else {
                    bs.set(lo);
                    bs.set('-');
                    if (!sh2) bs.set(hi);
                }
            } else if (!sh1) {
                bs.set(lo);
            }
        }
        if (eof() || get() != ']') {
            throw "sceptre: unterminated character class";
        }
        if (negate) {
            bs.invert();
        }
        // Optimize single-byte class into Op::Byte
        if (const int sb = bs.single_byte(); sb >= 0) {
            prog.emit(Op::Byte, static_cast<std::uint16_t>(sb));
        } else {
            prog.emit(Op::Class, prog.add_class(bs));
        }
    }

    consteval auto parse_uint() -> int {
        int v = 0;
        bool any = false;
        while (!eof() && peek() >= '0' && peek() <= '9') {
            v = v * 10 + (get() - '0');
            any = true;
        }
        return any ? v : -1;
    }

    // Clone instructions [start, end) adjusting internal jump targets by delta.
    consteval void clone_range(std::uint16_t start, std::uint16_t end) {
        const auto dst = static_cast<std::uint16_t>(prog.n_insts);
        const int delta = static_cast<int>(dst) - static_cast<int>(start);
        for (std::uint16_t i = start; i < end; ++i) {
            Inst ins = prog.insts[i];
            if (ins.op == Op::Jump) {
                ins.arg = static_cast<std::uint16_t>(static_cast<int>(ins.arg) + delta);
            } else if (ins.op == Op::Split) {
                ins.arg = static_cast<std::uint16_t>(static_cast<int>(ins.arg) + delta);
                ins.arg2 = static_cast<std::uint16_t>(static_cast<int>(ins.arg2) + delta);
            }
            prog.emit(ins.op, ins.arg, ins.arg2);
        }
    }

    // Shift instructions [from, n_insts) forward by 1 to insert an instruction at `from`.
    consteval void insert_at(std::uint16_t from, Inst ins) {
        if (prog.n_insts >= kMaxInsts) {
            throw "sceptre: pattern too large";
        }
        for (std::size_t i = prog.n_insts; i > from; --i) {
            Inst cur = prog.insts[i - 1];
            if (cur.op == Op::Jump && cur.arg >= from) ++cur.arg;
            if (cur.op == Op::Split) {
                if (cur.arg >= from) ++cur.arg;
                if (cur.arg2 >= from) ++cur.arg2;
            }
            prog.insts[i] = cur;
        }
        prog.insts[from] = ins;
        ++prog.n_insts;
    }

    consteval void parse_atom() {
        const char c = get();
        switch (c) {
        case '.':
            prog.emit(Op::Any);
            break;
        case '^':
            prog.emit(Op::Bol);
            prog.has_assertions = true;
            break;
        case '$':
            prog.emit(Op::Eol);
            prog.has_assertions = true;
            break;
        case '[':
            parse_class();
            break;
        case '(': {
            bool capturing = true;
            if (pos + 1 < pat.size() && pat[pos] == '?' && pat[pos + 1] == ':') {
                capturing = false;
                pos += 2;
            }
            std::uint16_t cap_idx = 0;
            if (capturing) {
                if (prog.n_caps >= kMaxCaps) {
                    throw "sceptre: too many capture groups";
                }
                cap_idx = static_cast<std::uint16_t>(prog.n_caps++);
                prog.emit(Op::Save, static_cast<std::uint16_t>(cap_idx * 2));
            }
            parse_alt();
            if (eof() || get() != ')') {
                throw "sceptre: unmatched '('";
            }
            if (capturing) {
                prog.emit(Op::Save, static_cast<std::uint16_t>(cap_idx * 2 + 1));
            }
            break;
        }
        case '\\': {
            if (eof()) throw "sceptre: trailing backslash";
            const char e = get();
            if (e == 'b') {
                prog.emit(Op::WordBound);
                prog.has_assertions = true;
            } else if (e == 'B') {
                prog.emit(Op::NotWordBound);
                prog.has_assertions = true;
            } else if (e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' || e == 'S') {
                BitSet256 bs{};
                add_shorthand(bs, e);
                prog.emit(Op::Class, prog.add_class(bs));
            } else {
                prog.emit(Op::Byte, static_cast<unsigned char>(decode_escape_char(e)));
            }
            break;
        }
        default:
            prog.emit(Op::Byte, static_cast<unsigned char>(c));
            break;
        }
    }

    consteval void parse_quantified() {
        const auto atom_start = static_cast<std::uint16_t>(prog.n_insts);
        parse_atom();
        const auto atom_end = static_cast<std::uint16_t>(prog.n_insts);
        if (eof()) return;

        const char q = peek();
        if (q == '*' || q == '+' || q == '?') {
            ++pos;
            bool lazy = false;
            if (!eof() && peek() == '?') {
                lazy = true;
                prog.has_lazy = true;
                ++pos;
            }
            if (q == '?') {
                const auto after = static_cast<std::uint16_t>(prog.n_insts + 1);
                const auto body = static_cast<std::uint16_t>(atom_start + 1);
                insert_at(atom_start, Inst{Op::Split, 0, lazy ? after : body, lazy ? body : after});
            } else if (q == '*') {
                const auto body = static_cast<std::uint16_t>(atom_start + 1);
                const auto after = static_cast<std::uint16_t>(prog.n_insts + 2);
                insert_at(atom_start, Inst{Op::Split, 0, lazy ? after : body, lazy ? body : after});
                prog.emit(Op::Jump, atom_start);
            } else { // '+'
                const auto after = static_cast<std::uint16_t>(prog.n_insts + 1);
                prog.emit(Op::Split, lazy ? after : atom_start, lazy ? atom_start : after);
            }
        } else if (q == '{') {
            const std::size_t save = pos++;
            const int lo = parse_uint();
            int hi = lo;
            if (lo >= 0 && !eof() && peek() == ',') {
                ++pos;
                hi = (!eof() && peek() == '}') ? kUnboundedQuantifier : parse_uint();
            }
            if (lo < 0 || eof() || peek() != '}') {
                pos = save;
                return;
            }
            ++pos; // consume '}'
            bool lazy = false;
            if (!eof() && peek() == '?') {
                lazy = true;
                prog.has_lazy = true;
                ++pos;
            }
            if (lo == 0 && hi == 0) {
                prog.n_insts = atom_start;
                return;
            }
            // Emit (lo - 1) additional copies if lo >= 1, or wrap first as optional if lo == 0.
            if (lo == 0) {
                if (hi == kUnboundedQuantifier) {
                    const auto body = static_cast<std::uint16_t>(atom_start + 1);
                    const auto after = static_cast<std::uint16_t>(prog.n_insts + 2);
                    insert_at(atom_start, Inst{Op::Split, 0, lazy ? after : body, lazy ? body : after});
                    prog.emit(Op::Jump, atom_start);
                } else {
                    for (int k = 1; k < hi; ++k) {
                        const auto s = static_cast<std::uint16_t>(prog.n_insts);
                        clone_range(atom_start, atom_end);
                        const auto after = static_cast<std::uint16_t>(prog.n_insts + 1);
                        insert_at(s, Inst{Op::Split, 0, lazy ? after : static_cast<std::uint16_t>(s + 1),
                                          lazy ? static_cast<std::uint16_t>(s + 1) : after});
                    }
                    const auto after = static_cast<std::uint16_t>(atom_end + 1);
                    insert_at(atom_start, Inst{Op::Split, 0, lazy ? after : static_cast<std::uint16_t>(atom_start + 1),
                                               lazy ? static_cast<std::uint16_t>(atom_start + 1) : after});
                }
            } else {
                for (int k = 1; k < lo; ++k) {
                    clone_range(atom_start, atom_end);
                }
                if (hi == kUnboundedQuantifier) {
                    const auto loop_start = static_cast<std::uint16_t>(prog.n_insts);
                    clone_range(atom_start, atom_end);
                    const auto body = static_cast<std::uint16_t>(loop_start + 1);
                    const auto after = static_cast<std::uint16_t>(prog.n_insts + 2);
                    insert_at(loop_start, Inst{Op::Split, 0, lazy ? after : body, lazy ? body : after});
                    prog.emit(Op::Jump, loop_start);
                } else {
                    for (int k = lo; k < hi; ++k) {
                        const auto s = static_cast<std::uint16_t>(prog.n_insts);
                        clone_range(atom_start, atom_end);
                        const auto after = static_cast<std::uint16_t>(prog.n_insts + 1);
                        insert_at(s, Inst{Op::Split, 0, lazy ? after : static_cast<std::uint16_t>(s + 1),
                                          lazy ? static_cast<std::uint16_t>(s + 1) : after});
                    }
                }
            }
        }
    }

    consteval void parse_concat() {
        while (!eof() && peek() != '|' && peek() != ')') {
            parse_quantified();
        }
    }

    consteval void parse_alt() {
        const auto start = static_cast<std::uint16_t>(prog.n_insts);
        parse_concat();
        if (eof() || peek() != '|') return;

        // Collect all branches: rewrite iteratively as Split(branch, next_alt) ... Jump(end)
        std::array<std::uint16_t, kMaxAlts> jumps{};
        std::size_t n_jumps = 0;
        std::uint16_t cur_start = start;
        while (!eof() && peek() == '|') {
            ++pos;
            const auto jmp_idx = prog.emit(Op::Jump, 0);
            if (n_jumps >= jumps.size()) throw "sceptre: too many alternations";
            jumps[n_jumps++] = static_cast<std::uint16_t>(jmp_idx + 1); // shifted by insert_at below
            const auto b1 = static_cast<std::uint16_t>(cur_start + 1);
            const auto b2 = static_cast<std::uint16_t>(prog.n_insts + 1);
            insert_at(cur_start, Inst{Op::Split, 0, b1, b2});
            cur_start = static_cast<std::uint16_t>(prog.n_insts);
            parse_concat();
        }
        const auto end = static_cast<std::uint16_t>(prog.n_insts);
        for (std::size_t i = 0; i < n_jumps; ++i) {
            prog.insts[jumps[i]].arg = end;
        }
    }

    // ── Compile-time static analysis: prefix, first-bytes, and compressed DFA ──
    consteval void analyze_and_build_dfa() {
        // 1. Anchored start, mandatory literal prefix, and longest top-level mandatory literal
        std::uint16_t pc = 0;
        while (pc < prog.n_insts) {
            const Inst& ins = prog.insts[pc];
            if (ins.op == Op::Save || ins.op == Op::WordBound) {
                ++pc;
            } else if (ins.op == Op::Jump) {
                pc = ins.arg;
            } else if (ins.op == Op::Bol && prog.prefix_len == 0) {
                prog.anchored_start = true;
                ++pc;
            } else if (ins.op == Op::Byte && prog.prefix_len < kMaxPrefix) {
                prog.prefix[prog.prefix_len++] = static_cast<char>(ins.arg);
                ++pc;
            } else {
                break;
            }
        }
        // Walk mandatory dominator chain from pc=0 to find best mandatory literal anchor
        {
            auto byte_rarity = [](unsigned char c) constexpr -> int {
                if (c == '@' || c == '#' || c == '$' || c == '%' || c == '^' || c == '&' || c == '<' || c == '>' ||
                    c == '[' || c == ']' || c == '{' || c == '}' || c == '\\' || c == '~')
                    return 6;
                if (c == ':' || c == ';' || c == '?' || c == '!' || c == '=' || c == '+' || c == '_') return 5;
                if (c >= 'A' && c <= 'Z') return 4;
                if (c == 'q' || c == 'x' || c == 'z' || c == 'j' || c == 'k' || c == 'v' || c == 'w') return 3;
                if (c == '.' || c == '-' || c == '/' || (c >= '0' && c <= '9')) return 2;
                if (c == ' ' || c == '\n' || c == '\t' || c == 'e' || c == 't' || c == 'a' || c == 'i' || c == 'o' ||
                    c == 'n' || c == 's' || c == 'r')
                    return 0;
                return 1;
            };
            auto pick_rare_pair = [&](const std::array<char, kMaxPrefix>& buf, std::size_t len, std::uint8_t& r0,
                                      std::uint8_t& r1) constexpr {
                if (len < 2) {
                    r0 = 0;
                    r1 = 0;
                    return;
                }
                std::size_t b0 = 0;
                int s0 = -1;
                for (std::size_t i = 0; i < len; ++i) {
                    const int sc = byte_rarity(static_cast<unsigned char>(buf[i]));
                    if (sc > s0) {
                        s0 = sc;
                        b0 = i;
                    }
                }
                std::size_t b1 = (b0 == 0) ? (len - 1) : 0;
                int s1 = -1;
                for (std::size_t i = 0; i < len; ++i) {
                    if (i == b0) continue;
                    const int sc = byte_rarity(static_cast<unsigned char>(buf[i])) * 2 + (buf[i] != buf[b0] ? 1 : 0);
                    if (sc > s1) {
                        s1 = sc;
                        b1 = i;
                    }
                }
                r0 = static_cast<std::uint8_t>(b0);
                r1 = static_cast<std::uint8_t>(b1);
            };
            pick_rare_pair(prog.prefix, prog.prefix_len, prog.prefix_r0, prog.prefix_r1);
            auto inst_class = [&](const Inst& ins, BitSet256& out) constexpr -> bool {
                if (ins.op == Op::Class) {
                    out = prog.cclasses[ins.arg];
                    return true;
                }
                if (ins.op == Op::Any) {
                    out = {};
                    out.fill_not_newline();
                    return true;
                }
                if (ins.op == Op::AnyAll) {
                    out = {};
                    out.fill_all();
                    return true;
                }
                return false;
            };
            auto straight_len = [&](std::uint16_t s, std::uint16_t e, std::size_t& out_len) constexpr -> bool {
                std::size_t len = 0;
                for (std::uint16_t i = s; i < e; ++i) {
                    const Op op = prog.insts[i].op;
                    if (op == Op::Byte || op == Op::Any || op == Op::AnyAll || op == Op::Class) {
                        ++len;
                    } else if (op == Op::Save || op == Op::Bol || op == Op::Eol || op == Op::WordBound ||
                               op == Op::NotWordBound) {
                        continue;
                    } else {
                        return false;
                    }
                }
                out_len = len;
                return true;
            };

            std::array<char, kMaxPrefix> cur{};
            std::size_t cur_len = 0;
            std::size_t cur_min_off = 0;
            std::size_t cur_max_off = 0;
            bool cur_bounded = true;
            bool cur_pre_class_ok = false;
            BitSet256 cur_pre_class{};

            std::size_t min_off = 0;
            std::size_t max_off = 0;
            bool bounded = true;
            bool single_class_only = true;
            bool has_only_class = false;
            BitSet256 only_class{};
            bool after_prefix_class_ok = (prog.prefix_len > 0);
            bool after_prefix_has_class = false;
            BitSet256 after_prefix_class{};
            std::size_t after_prefix_min = 0;
            bool in_prefix = (prog.prefix_len > 0);
            bool cur_is_prefix = false;
            std::size_t prefix_seen = 0;
            int best_score = -1;

            auto flush_lit = [&]() constexpr {
                if (cur_len == 0) return;
                const bool was_prefix = cur_is_prefix;
                cur_is_prefix = false;
                ReqMode mode = ReqMode::CheckOnly;
                BitSet256 chosen_pre = cur_pre_class;
                std::size_t chosen_min = cur_min_off;
                if (!prog.anchored_start && prog.prefix_len == 0) {
                    if (cur_bounded && cur_max_off <= kMaxBoundedOffset) {
                        mode = ReqMode::Bounded;
                    } else if (cur_pre_class_ok && cur_min_off <= kMaxBoundedOffset) {
                        mode = ReqMode::PreClass;
                    }
                } else if (!prog.anchored_start && prog.prefix_len > 0 && !was_prefix && cur_len > prog.prefix_len &&
                           after_prefix_class_ok && after_prefix_has_class &&
                           !after_prefix_class.test(static_cast<unsigned char>(prog.prefix[prog.prefix_len - 1]))) {
                    mode = ReqMode::PrefixPreClass;
                    chosen_pre = after_prefix_class;
                    chosen_min = after_prefix_min;
                }
                const int usable =
                    (mode == ReqMode::Bounded || mode == ReqMode::PreClass || mode == ReqMode::PrefixPreClass)
                        ? kAnchorUsableBonus
                        : 0;
                int rare = 0;
                for (std::size_t i = 0; i < cur_len; ++i) {
                    const int r = byte_rarity(static_cast<unsigned char>(cur[i]));
                    if (r > rare) rare = r;
                }
                const int score = usable + static_cast<int>(cur_len) * kAnchorLenWeight + rare;
                if (score > best_score) {
                    best_score = score;
                    prog.req_lit = cur;
                    prog.req_lit_len = cur_len;
                    prog.req_mode = mode;
                    prog.req_min_off =
                        static_cast<std::uint16_t>(chosen_min <= kMaxOffset16 ? chosen_min : kMaxOffset16);
                    prog.req_max_off =
                        static_cast<std::uint16_t>(cur_max_off <= kMaxOffset16 ? cur_max_off : kMaxOffset16);
                    prog.req_pre_class = chosen_pre;
                }
                if (!was_prefix && !in_prefix) after_prefix_class_ok = false;
                cur_len = 0;
            };

            std::uint16_t p = 0;
            std::size_t steps = 0;
            while (p < prog.n_insts && steps++ < kMaxInsts) {
                const Inst& ins = prog.insts[p];
                if (ins.op == Op::Byte) {
                    if (cur_len == 0) {
                        cur_min_off = min_off;
                        cur_max_off = max_off;
                        cur_bounded = bounded;
                        cur_pre_class_ok = single_class_only && has_only_class;
                        cur_pre_class = only_class;
                        cur_is_prefix = in_prefix;
                    }
                    if (cur_len < kMaxPrefix) cur[cur_len++] = static_cast<char>(ins.arg);
                    ++min_off;
                    if (bounded) ++max_off;
                    single_class_only = false;
                    if (in_prefix) {
                        ++prefix_seen;
                        if (prefix_seen >= prog.prefix_len) in_prefix = false;
                    }
                    ++p;
                } else if (ins.op == Op::Save || ins.op == Op::Bol || ins.op == Op::Eol || ins.op == Op::WordBound ||
                           ins.op == Op::NotWordBound) {
                    ++p;
                } else if (ins.op == Op::Jump) {
                    flush_lit();
                    if (!in_prefix) after_prefix_class_ok = false;
                    if (ins.arg <= p) break;
                    p = ins.arg;
                } else if (ins.op == Op::Any || ins.op == Op::AnyAll || ins.op == Op::Class) {
                    flush_lit();
                    BitSet256 bs{};
                    const bool got_bs = inst_class(ins, bs);
                    if (single_class_only && got_bs) {
                        if (!has_only_class) {
                            only_class = bs;
                            has_only_class = true;
                        } else if (!(only_class == bs)) {
                            single_class_only = false;
                        }
                    } else {
                        single_class_only = false;
                    }
                    if (!in_prefix && after_prefix_class_ok) {
                        if (got_bs) {
                            if (!after_prefix_has_class) {
                                after_prefix_class = bs;
                                after_prefix_has_class = true;
                            } else if (!(after_prefix_class == bs)) {
                                after_prefix_class_ok = false;
                            }
                            ++after_prefix_min;
                        } else {
                            after_prefix_class_ok = false;
                        }
                    }
                    ++min_off;
                    if (bounded) ++max_off;
                    ++p;
                } else if (ins.op == Op::Split) {
                    flush_lit();
                    if (ins.arg > p && ins.arg2 > p) {
                        const std::uint16_t lo = ins.arg < ins.arg2 ? ins.arg : ins.arg2;
                        const std::uint16_t hi = ins.arg > ins.arg2 ? ins.arg : ins.arg2;
                        // Case 1: '*' loop: Split(body, after) ... Jump(p)
                        if (hi > p + 1 && prog.insts[hi - 1].op == Op::Jump && prog.insts[hi - 1].arg == p) {
                            bounded = false;
                            BitSet256 bs{};
                            const bool one_cls = (hi - 1 == p + 2) && inst_class(prog.insts[p + 1], bs);
                            if (single_class_only) {
                                if (one_cls) {
                                    if (!has_only_class) {
                                        only_class = bs;
                                        has_only_class = true;
                                    } else if (!(only_class == bs)) {
                                        single_class_only = false;
                                    }
                                } else {
                                    single_class_only = false;
                                }
                            }
                            if (!in_prefix && after_prefix_class_ok) {
                                if (one_cls) {
                                    if (!after_prefix_has_class) {
                                        after_prefix_class = bs;
                                        after_prefix_has_class = true;
                                    } else if (!(after_prefix_class == bs)) {
                                        after_prefix_class_ok = false;
                                    }
                                } else {
                                    after_prefix_class_ok = false;
                                }
                            }
                            p = hi;
                            continue;
                        }
                        // Case 2: '?' optional: Split(p+1, hi) with no Jump at hi-1
                        if (lo == p + 1 && hi > p + 1 && prog.insts[hi - 1].op != Op::Jump) {
                            std::size_t opt_len = 0;
                            if (bounded && straight_len(p + 1, hi, opt_len)) {
                                max_off += opt_len;
                            } else {
                                bounded = false;
                            }
                            single_class_only = false;
                            if (!in_prefix) after_prefix_class_ok = false;
                            p = hi;
                            continue;
                        }
                        // Case 3: Alternation: Split(b1, b2) ... Jump(end)
                        if (lo == p + 1 && hi > p + 1 && prog.insts[hi - 1].op == Op::Jump &&
                            prog.insts[hi - 1].arg > hi) {
                            const std::uint16_t end = prog.insts[hi - 1].arg;
                            std::size_t alt_min = kMaxOffset16;
                            std::size_t alt_max = 0;
                            bool alt_ok = true;
                            std::uint16_t cur_p = p;
                            while (cur_p < end) {
                                const Inst& si = prog.insts[cur_p];
                                if (si.op == Op::Split && si.arg == cur_p + 1 && si.arg2 > cur_p + 1 &&
                                    si.arg2 <= end && prog.insts[si.arg2 - 1].op == Op::Jump &&
                                    prog.insts[si.arg2 - 1].arg == end) {
                                    std::size_t blen = 0;
                                    if (straight_len(cur_p + 1, static_cast<std::uint16_t>(si.arg2 - 1), blen)) {
                                        if (blen < alt_min) alt_min = blen;
                                        if (blen > alt_max) alt_max = blen;
                                    } else {
                                        alt_ok = false;
                                    }
                                    cur_p = si.arg2;
                                } else {
                                    std::size_t blen = 0;
                                    if (straight_len(cur_p, end, blen)) {
                                        if (blen < alt_min) alt_min = blen;
                                        if (blen > alt_max) alt_max = blen;
                                    } else {
                                        alt_ok = false;
                                    }
                                    break;
                                }
                            }
                            if (alt_ok && alt_min <= alt_max) {
                                min_off += alt_min;
                                if (bounded) max_off += alt_max;
                            } else {
                                bounded = false;
                            }
                            single_class_only = false;
                            if (!in_prefix) after_prefix_class_ok = false;
                            p = end;
                            continue;
                        }
                        break;
                    } else if ((ins.arg2 > p && ins.arg <= p) || (ins.arg > p && ins.arg2 <= p)) {
                        const std::uint16_t loop_start = ins.arg <= p ? ins.arg : ins.arg2;
                        const std::uint16_t after = ins.arg > p ? ins.arg : ins.arg2;
                        bounded = false;
                        BitSet256 bs{};
                        const bool one_cls = (loop_start + 1 == p) && inst_class(prog.insts[loop_start], bs);
                        if (single_class_only) {
                            if (!(one_cls && has_only_class && only_class == bs)) {
                                single_class_only = false;
                            }
                        }
                        if (!in_prefix && after_prefix_class_ok) {
                            if (!(one_cls && after_prefix_has_class && after_prefix_class == bs)) {
                                after_prefix_class_ok = false;
                            }
                        }
                        p = after;
                    } else {
                        break;
                    }
                } else {
                    break;
                }
            }
            flush_lit();
            pick_rare_pair(prog.req_lit, prog.req_lit_len, prog.req_r0, prog.req_r1);
        }

        // 2. First-bytes bitset via epsilon closure from pc = 0
        std::array<bool, kMaxInsts> vis{};
        std::array<std::uint16_t, kMaxInsts> stk{};
        std::size_t top = 0;
        stk[top++] = 0;
        bool can_match_empty = false;
        while (top > 0) {
            const std::uint16_t p = stk[--top];
            if (p >= prog.n_insts || vis[p]) continue;
            vis[p] = true;
            const Inst& ins = prog.insts[p];
            switch (ins.op) {
            case Op::Save:
            case Op::Bol:
            case Op::Eol:
            case Op::WordBound:
            case Op::NotWordBound:
                stk[top++] = static_cast<std::uint16_t>(p + 1);
                break;
            case Op::Jump:
                stk[top++] = ins.arg;
                break;
            case Op::Split:
                stk[top++] = ins.arg;
                stk[top++] = ins.arg2;
                break;
            case Op::Byte:
                prog.first_bytes.set(ins.arg);
                break;
            case Op::Any:
                prog.first_bytes.fill_not_newline();
                break;
            case Op::AnyAll:
                prog.first_bytes.fill_all();
                break;
            case Op::Class:
                prog.first_bytes.merge(prog.cclasses[ins.arg]);
                break;
            case Op::Match:
                can_match_empty = true;
                break;
            }
        }
        if (can_match_empty) {
            prog.first_bytes.fill_all();
        }
        prog.first_single_byte = prog.first_bytes.single_byte();
        {
            std::uint8_t cnt = 0;
            for (std::size_t wi = 0; wi < kBitSetWords && cnt <= kMaxFirstBytes; ++wi) {
                std::uint64_t x = prog.first_bytes.w[wi];
                while (x != 0) {
                    const unsigned b =
                        static_cast<unsigned>(wi * kWordBits) + static_cast<unsigned>(__builtin_ctzll(x));
                    x &= (x - 1);
                    if (cnt < kMaxFirstBytes) prog.first_list[cnt] = static_cast<std::uint8_t>(b);
                    ++cnt;
                    if (cnt > kMaxFirstBytes) break;
                }
            }
            prog.first_count = cnt;
        }

        // 3. Build byte-class-compressed DFA if no inner assertions, no lazy, and <= 64 NFA states.
        // Detect if assertions are purely edge-only (leading ^/\b and/or trailing $/\b).
        bool has_inner_assertions = false;
        if (prog.has_assertions) {
            std::size_t core_start = 0;
            while (core_start < prog.n_insts) {
                const Op op = prog.insts[core_start].op;
                if (op == Op::Save) {
                    ++core_start;
                } else if (op == Op::Bol) {
                    prog.anchored_start = true;
                    ++core_start;
                } else if (op == Op::WordBound) {
                    prog.leading_wb = true;
                    ++core_start;
                } else {
                    break;
                }
            }
            std::size_t core_end = prog.n_insts;
            while (core_end > core_start) {
                const Op op = prog.insts[core_end - 1].op;
                if (op == Op::Match || op == Op::Save) {
                    --core_end;
                } else if (op == Op::Eol) {
                    prog.anchored_end = true;
                    --core_end;
                } else if (op == Op::WordBound) {
                    prog.trailing_wb = true;
                    --core_end;
                } else {
                    break;
                }
            }
            for (std::size_t i = core_start; i < core_end; ++i) {
                const Op op = prog.insts[i].op;
                if (op == Op::Bol || op == Op::Eol || op == Op::WordBound || op == Op::NotWordBound) {
                    has_inner_assertions = true;
                    break;
                }
            }
        }
        if (has_inner_assertions || prog.has_lazy || prog.n_insts > kMaxDfaInsts) {
            return;
        }

        // Partition kAlphabetSize bytes into equivalence classes based on all unique Byte/Any/Class instructions.
        std::array<std::uint64_t, kAlphabetSize> sig_lo{};
        std::array<std::uint64_t, kAlphabetSize> sig_hi{};
        int bit = 0;
        BitSet256 seen_single{};
        auto add_single = [&](unsigned c) {
            if (seen_single.test(c)) return;
            seen_single.set(c);
            if (bit < static_cast<int>(kWordBits)) {
                sig_lo[c] |= (std::uint64_t{1} << bit);
            } else if (bit < kMaxSigBits) {
                sig_hi[c] |= (std::uint64_t{1} << (bit - static_cast<int>(kWordBits)));
            }
            ++bit;
        };
        for (std::size_t i = 0; i < prog.n_insts; ++i) {
            const Inst& ins = prog.insts[i];
            if (ins.op == Op::Byte) {
                add_single(ins.arg);
            } else if (ins.op == Op::Any) {
                add_single('\n');
            }
        }
        for (std::size_t ci = 0; ci < prog.n_cclasses; ++ci) {
            const BitSet256& bs = prog.cclasses[ci];
            const bool lo = bit < static_cast<int>(kWordBits);
            const std::uint64_t mask =
                lo ? (std::uint64_t{1} << bit)
                   : (bit < kMaxSigBits ? (std::uint64_t{1} << (bit - static_cast<int>(kWordBits))) : 0ULL);
            if (mask != 0) {
                for (std::size_t wi = 0; wi < kBitSetWords; ++wi) {
                    std::uint64_t x = bs.w[wi];
                    while (x != 0) {
                        const unsigned c =
                            static_cast<unsigned>(wi * kWordBits) + static_cast<unsigned>(__builtin_ctzll(x));
                        x &= (x - 1);
                        if (lo)
                            sig_lo[c] |= mask;
                        else
                            sig_hi[c] |= mask;
                    }
                }
            }
            ++bit;
        }
        if (bit > kMaxSigBits) return;

        std::array<std::uint64_t, kMaxEqClasses> uniq_lo{};
        std::array<std::uint64_t, kMaxEqClasses> uniq_hi{};
        std::array<std::uint8_t, kMaxEqClasses> rep_byte{};
        std::array<std::uint16_t, kMaxEqClasses> eq_count{};
        std::size_t n_eq = 0;
        std::size_t zero_eq = kMaxEqClasses;
        for (unsigned c = 0; c < kAlphabetSize; ++c) {
            const std::uint64_t sl = sig_lo[c];
            const std::uint64_t sh = sig_hi[c];
            if ((sl | sh) == 0 && zero_eq != kMaxEqClasses) {
                prog.eq_class[c] = static_cast<std::uint8_t>(zero_eq);
                ++eq_count[zero_eq];
                continue;
            }
            std::size_t found = n_eq;
            for (std::size_t k = 0; k < n_eq; ++k) {
                if (uniq_lo[k] == sl && uniq_hi[k] == sh) {
                    found = k;
                    break;
                }
            }
            if (found == n_eq) {
                if (n_eq >= kMaxEqClasses) return; // too many classes, fall back to NFA
                uniq_lo[n_eq] = sl;
                uniq_hi[n_eq] = sh;
                rep_byte[n_eq] = static_cast<std::uint8_t>(c);
                if ((sl | sh) == 0) zero_eq = n_eq;
                ++n_eq;
            }
            prog.eq_class[c] = static_cast<std::uint8_t>(found);
            ++eq_count[found];
        }

        // Precompute per-PC epsilon closure and per-equivalence-class transition bitmasks for O(1) subset steps.
        std::array<std::uint64_t, kMaxDfaInsts> eps_of{};
        for (std::size_t i = 0; i < prog.n_insts; ++i) {
            std::uint64_t closed = 0;
            std::uint64_t work = 1ULL << i;
            while (work != 0) {
                const unsigned p = static_cast<unsigned>(__builtin_ctzll(work));
                work &= (work - 1);
                if ((closed & (1ULL << p)) != 0) continue;
                closed |= (1ULL << p);
                const Inst& ins = prog.insts[p];
                if (ins.op == Op::Save || ins.op == Op::Bol || ins.op == Op::Eol || ins.op == Op::WordBound) {
                    work |= (1ULL << (p + 1));
                } else if (ins.op == Op::Jump) {
                    work |= (1ULL << ins.arg);
                } else if (ins.op == Op::Split) {
                    work |= (1ULL << ins.arg) | (1ULL << ins.arg2);
                }
            }
            eps_of[i] = closed;
        }
        auto eps_closure = [&](std::uint64_t mask) -> std::uint64_t {
            std::uint64_t closed = 0;
            while (mask != 0) {
                const unsigned p = static_cast<unsigned>(__builtin_ctzll(mask));
                mask &= (mask - 1);
                closed |= eps_of[p];
            }
            return closed;
        };

        std::array<std::uint64_t, kMaxEqClasses> ec_move{};
        for (std::size_t ec = 0; ec < n_eq; ++ec) {
            const unsigned c = rep_byte[ec];
            std::uint64_t mv = 0;
            for (std::size_t i = 0; i < prog.n_insts; ++i) {
                const Inst& ins = prog.insts[i];
                bool hit = false;
                if (ins.op == Op::Byte)
                    hit = (c == ins.arg);
                else if (ins.op == Op::Any)
                    hit = (c != '\n');
                else if (ins.op == Op::AnyAll)
                    hit = true;
                else if (ins.op == Op::Class)
                    hit = prog.cclasses[ins.arg].test(c);
                if (hit) mv |= (1ULL << i);
            }
            ec_move[ec] = mv;
        }

        std::uint64_t match_mask = 0;
        for (std::size_t i = 0; i < prog.n_insts; ++i) {
            if (prog.insts[i].op == Op::Match) match_mask |= (1ULL << i);
        }

        std::array<std::uint64_t, kMaxDfaStates> state_masks{};
        std::size_t n_states = 0;
        state_masks[n_states++] = eps_of[0];
        prog.dfa_accept[0] = (state_masks[0] & match_mask) != 0 ? 1 : 0;
        if (prog.dfa_accept[0] != 0 && (prog.leading_wb || prog.trailing_wb || prog.anchored_end)) {
            return;
        }

        for (std::size_t s = 0; s < n_states; ++s) {
            const std::uint64_t smask = state_masks[s];
            for (std::size_t ec = 0; ec < n_eq; ++ec) {
                const std::uint64_t next_raw = (smask & ec_move[ec]) << 1;
                if (next_raw == 0) {
                    prog.dfa_trans[s * n_eq + ec] = kDeadState;
                    continue;
                }
                const std::uint64_t next_mask = eps_closure(next_raw);
                std::size_t dst = n_states;
                for (std::size_t k = 0; k < n_states; ++k) {
                    if (state_masks[k] == next_mask) {
                        dst = k;
                        break;
                    }
                }
                if (dst == n_states) {
                    if (n_states >= kMaxDfaStates) return; // fallback to NFA
                    state_masks[n_states] = next_mask;
                    prog.dfa_accept[n_states] = (next_mask & match_mask) != 0 ? 1 : 0;
                    ++n_states;
                }
                prog.dfa_trans[s * n_eq + ec] = static_cast<std::uint8_t>(dst);
            }
        }

        prog.has_dfa = true;
        prog.dfa_states = static_cast<std::uint8_t>(n_states);
        prog.dfa_classes = static_cast<std::uint8_t>(n_eq);

        // Detect fixed-offset single capture group (kCaps == 2) so DFA can extract group 1 without PikeVM.
        if (prog.n_caps == 2) {
            std::size_t lead = 0;
            std::size_t s2_pc = kMaxInsts;
            for (std::size_t i = 0; i < prog.n_insts; ++i) {
                const Inst& ins = prog.insts[i];
                if (ins.op == Op::Save && ins.arg == kCap1StartSlot) {
                    s2_pc = i;
                    break;
                }
                if (ins.op == Op::Byte || ins.op == Op::Class || ins.op == Op::Any || ins.op == Op::AnyAll) {
                    ++lead;
                } else if (ins.op == Op::Save || ins.op == Op::Bol || ins.op == Op::WordBound) {
                    continue;
                } else {
                    break;
                }
            }
            std::size_t trail = 0;
            std::size_t s3_pc = kMaxInsts;
            for (std::size_t i = prog.n_insts; i > 0; --i) {
                const Inst& ins = prog.insts[i - 1];
                if (ins.op == Op::Save && ins.arg == kCap1EndSlot) {
                    s3_pc = i - 1;
                    break;
                }
                if (ins.op == Op::Byte || ins.op == Op::Class || ins.op == Op::Any || ins.op == Op::AnyAll) {
                    ++trail;
                } else if (ins.op == Op::Match || ins.op == Op::Save || ins.op == Op::Eol || ins.op == Op::WordBound) {
                    continue;
                } else {
                    break;
                }
            }
            if (s2_pc < s3_pc && s3_pc < prog.n_insts) {
                bool interior_ok = true;
                for (std::size_t i = s2_pc + 1; i < s3_pc; ++i) {
                    const Inst& ins = prog.insts[i];
                    if (ins.op == Op::Jump && (ins.arg <= s2_pc || ins.arg > s3_pc)) interior_ok = false;
                    if (ins.op == Op::Split &&
                        (ins.arg <= s2_pc || ins.arg > s3_pc || ins.arg2 <= s2_pc || ins.arg2 > s3_pc)) {
                        interior_ok = false;
                    }
                }
                if (interior_ok) {
                    prog.has_fixed_cap1 = true;
                    prog.cap1_lead = static_cast<std::uint16_t>(lead);
                    prog.cap1_trail = static_cast<std::uint16_t>(trail);
                }
            }
        }

        // Detect 1-pass deterministic capture patterns (every Split has disjoint first-byte sets).
        // Encodes Split branch-A class index (bits 0..6) and eof_takes_a (bit 7) directly into Inst::pad.
        if (prog.n_caps >= 2 && !prog.has_fixed_cap1) {
            auto first_of = [&](std::uint16_t start_pc, BitSet256& out_bs, bool& out_eof) constexpr {
                out_bs = {};
                out_eof = false;
                std::uint64_t vis_mask = 0;
                std::array<std::uint16_t, kMaxDfaInsts> st{};
                std::size_t sp = 0;
                st[sp++] = start_pc;
                while (sp > 0) {
                    const std::uint16_t p = st[--sp];
                    if (p >= prog.n_insts) continue;
                    const std::uint64_t bit = std::uint64_t{1} << p;
                    if ((vis_mask & bit) != 0) continue;
                    vis_mask |= bit;
                    const Inst& ins = prog.insts[p];
                    switch (ins.op) {
                    case Op::Save:
                    case Op::Bol:
                    case Op::Eol:
                    case Op::WordBound:
                    case Op::NotWordBound:
                        st[sp++] = static_cast<std::uint16_t>(p + 1);
                        break;
                    case Op::Jump:
                        st[sp++] = ins.arg;
                        break;
                    case Op::Split:
                        st[sp++] = ins.arg;
                        st[sp++] = ins.arg2;
                        break;
                    case Op::Byte:
                        out_bs.set(ins.arg);
                        break;
                    case Op::Any:
                        out_bs.fill_not_newline();
                        break;
                    case Op::AnyAll:
                        out_bs.fill_all();
                        break;
                    case Op::Class:
                        out_bs.merge(prog.cclasses[ins.arg]);
                        break;
                    case Op::Match:
                        out_eof = true;
                        break;
                    }
                }
            };

            bool ok_op = true;
            std::array<std::uint8_t, kMaxDfaInsts> split_pads{};
            for (std::size_t i = 0; i < prog.n_insts; ++i) {
                const Inst& ins = prog.insts[i];
                if (ins.op != Op::Split) continue;
                BitSet256 fa{}, fb{};
                bool eof_a = false;
                bool eof_b = false;
                first_of(ins.arg, fa, eof_a);
                first_of(ins.arg2, fb, eof_b);
                if (fa.intersects(fb) || (eof_a && eof_b)) {
                    // Check if branch A is a pure literal of >= 2 bytes (followed by Jump/Save/Match)
                    // that branch B cannot match as a prefix (e.g. POST|PUT|PATCH).
                    std::size_t lit_len = 0;
                    std::uint16_t ap = ins.arg;
                    while (ap < prog.n_insts && prog.insts[ap].op == Op::Byte && lit_len < kMaxOnePassLitLen) {
                        ++ap;
                        ++lit_len;
                    }
                    bool lit_disjoint = false;
                    if (lit_len >= 2 && ap < prog.n_insts &&
                        (prog.insts[ap].op == Op::Jump || prog.insts[ap].op == Op::Save ||
                         prog.insts[ap].op == Op::Match)) {
                        // Simulate NFA from ins.arg2 over branch A's literal bytes; disjoint iff it dies.
                        std::uint64_t cur = eps_closure(std::uint64_t{1} << ins.arg2);
                        for (std::size_t k = 0; k < lit_len && cur != 0; ++k) {
                            const unsigned c = prog.insts[ins.arg + k].arg;
                            std::uint64_t nxt = 0;
                            std::uint64_t w = cur;
                            while (w != 0) {
                                const unsigned q = static_cast<unsigned>(__builtin_ctzll(w));
                                w &= (w - 1);
                                const Inst& qi = prog.insts[q];
                                bool hit = false;
                                if (qi.op == Op::Byte)
                                    hit = (c == qi.arg);
                                else if (qi.op == Op::Any)
                                    hit = (c != '\n');
                                else if (qi.op == Op::AnyAll)
                                    hit = true;
                                else if (qi.op == Op::Class)
                                    hit = prog.cclasses[qi.arg].test(c);
                                if (hit) nxt |= (std::uint64_t{1} << (q + 1));
                            }
                            cur = nxt != 0 ? eps_closure(nxt) : 0;
                        }
                        if (cur == 0) lit_disjoint = true;
                    }
                    if (!lit_disjoint) {
                        ok_op = false;
                        break;
                    }
                    split_pads[i] = kOnePassLitPad;
                    continue;
                }
                if (prog.n_cclasses >= kMaxClasses) {
                    ok_op = false;
                    break;
                }
                const std::uint16_t cidx = prog.add_class(fa);
                if (cidx >= kMaxOnePassClassIdx) {
                    ok_op = false;
                    break;
                }
                split_pads[i] = static_cast<std::uint8_t>(cidx | (eof_a ? kOnePassEofBit : 0U));
            }
            if (ok_op) {
                for (std::size_t i = 0; i < prog.n_insts; ++i) {
                    if (prog.insts[i].op == Op::Split) prog.insts[i].pad = split_pads[i];
                }
                prog.is_onepass = true;
            }
        }

        // Extract exact 2- or 3-byte prefix tuples from DFA using equivalence classes (O(n_eq^2))
        if (!prog.anchored_start && prog.prefix_len == 0 && prog.dfa_accept[0] == 0 && prog.first_count >= 1 &&
            prog.first_count <= kMaxPrefixTuples) {
            std::uint8_t np = 0;
            bool ok = true;
            for (std::size_t ec0 = 0; ec0 < n_eq && ok; ++ec0) {
                const std::uint8_t s1 = prog.dfa_trans[ec0];
                if (s1 == kDeadState) continue;
                if (prog.dfa_accept[s1] != 0 || eq_count[ec0] != 1) {
                    ok = false;
                    break;
                }
                for (std::size_t ec1 = 0; ec1 < n_eq; ++ec1) {
                    const std::uint8_t s2 = prog.dfa_trans[static_cast<std::size_t>(s1) * n_eq + ec1];
                    if (s2 == kDeadState) continue;
                    if (eq_count[ec1] != 1 || np >= kMaxPrefixTuples) {
                        ok = false;
                        break;
                    }
                    prog.pair_b0[np] = rep_byte[ec0];
                    prog.pair_b1[np] = rep_byte[ec1];
                    ++np;
                }
            }
            if (ok && np >= 1) {
                prog.pair_count = np;
                prog.pair_len = 2;
                // Try extending to exact 3-byte prefix triples when <= kMaxPrefixTuples triples exist
                std::uint8_t nt = 0;
                bool ok3 = true;
                std::array<std::uint8_t, kMaxPrefixTuples> tb0{}, tb1{}, tb2{};
                for (std::uint8_t k = 0; k < np && ok3; ++k) {
                    const std::uint8_t s1 = prog.dfa_trans[prog.eq_class[prog.pair_b0[k]]];
                    const std::uint8_t s2 =
                        prog.dfa_trans[static_cast<std::size_t>(s1) * n_eq + prog.eq_class[prog.pair_b1[k]]];
                    if (prog.dfa_accept[s2] != 0) {
                        ok3 = false;
                        break;
                    }
                    for (std::size_t ec2 = 0; ec2 < n_eq; ++ec2) {
                        const std::uint8_t s3 = prog.dfa_trans[static_cast<std::size_t>(s2) * n_eq + ec2];
                        if (s3 == kDeadState) continue;
                        if (eq_count[ec2] != 1 || nt >= kMaxPrefixTuples) {
                            ok3 = false;
                            break;
                        }
                        tb0[nt] = prog.pair_b0[k];
                        tb1[nt] = prog.pair_b1[k];
                        tb2[nt] = rep_byte[ec2];
                        ++nt;
                    }
                }
                if (ok3 && nt >= 1) {
                    prog.pair_count = nt;
                    prog.pair_len = 3;
                    prog.pair_b0 = tb0;
                    prog.pair_b1 = tb1;
                    prog.pair_b2 = tb2;
                }
            }
        }
    }

    consteval auto compile() -> BuildProgram {
        prog.emit(Op::Save, 0);
        parse_alt();
        if (!eof()) throw "sceptre: unexpected ')'";
        prog.emit(Op::Save, 1);
        prog.emit(Op::Match);
        analyze_and_build_dfa();
        return prog;
    }
};

template <FixedString Pat> consteval auto build_program() -> BuildProgram {
    Compiler c{Pat.view()};
    return c.compile();
}

// Compact exact-sized immutable artifact per pattern.
struct ProgramView {
    const Inst* insts;
    std::size_t n_insts;
    const BitSet256* cclasses;
    std::size_t n_caps;
    bool anchored_start;
    bool anchored_end;
    bool leading_wb;
    bool trailing_wb;
    const char* prefix;
    std::size_t prefix_len;
    std::uint8_t prefix_r0;
    std::uint8_t prefix_r1;
    const char* req_lit;
    std::size_t req_lit_len;
    std::uint8_t req_r0;
    std::uint8_t req_r1;
    ReqMode req_mode;
    std::uint16_t req_min_off;
    std::uint16_t req_max_off;
    const BitSet256* req_pre_class;
    const BitSet256* first_bytes;
    int first_single_byte;
    std::uint8_t first_count;
    std::uint8_t first_list[kMaxFirstBytes];
    std::uint8_t pair_count;
    std::uint8_t pair_len;
    std::uint8_t pair_b0[kMaxPrefixTuples];
    std::uint8_t pair_b1[kMaxPrefixTuples];
    std::uint8_t pair_b2[kMaxPrefixTuples];
    bool has_fixed_cap1;
    std::uint16_t cap1_lead;
    std::uint16_t cap1_trail;
    bool is_onepass;
    bool has_dfa;
    bool dfa_accept0;
    std::uint8_t dfa_states;
    std::uint8_t dfa_classes;
    const std::uint8_t* eq_class;
    const std::uint16_t* dfa_trans;
};

struct Meta {
    std::size_t kInsts;
    std::size_t kClasses;
    std::size_t kCaps;
    std::size_t kPrefix;
    std::size_t kReqLit;
    std::size_t kDfaTrans;
    std::size_t prefix_len;
    std::uint8_t prefix_r0;
    std::uint8_t prefix_r1;
    std::size_t req_lit_len;
    std::uint8_t req_r0;
    std::uint8_t req_r1;
    ReqMode req_mode;
    std::uint16_t req_min_off;
    std::uint16_t req_max_off;
    bool anchored_start;
    bool anchored_end;
    bool leading_wb;
    bool trailing_wb;
    int first_single_byte;
    std::uint8_t first_count;
    std::array<std::uint8_t, kMaxFirstBytes> first_list;
    std::uint8_t pair_count;
    std::uint8_t pair_len;
    std::array<std::uint8_t, kMaxPrefixTuples> pair_b0;
    std::array<std::uint8_t, kMaxPrefixTuples> pair_b1;
    std::array<std::uint8_t, kMaxPrefixTuples> pair_b2;
    bool has_fixed_cap1;
    std::uint16_t cap1_lead;
    std::uint16_t cap1_trail;
    bool is_onepass;
    bool has_dfa;
    bool dfa_accept0;
    std::uint8_t dfa_states;
    std::uint8_t dfa_classes;
};

consteval auto make_meta(const BuildProgram& p) noexcept -> Meta {
    return {
        p.n_insts,
        p.n_cclasses > 0 ? p.n_cclasses : 1,
        p.n_caps,
        p.prefix_len > 0 ? p.prefix_len : 1,
        p.req_lit_len > 0 ? p.req_lit_len : 1,
        p.has_dfa ? (static_cast<std::size_t>(p.dfa_states) * p.dfa_classes) : 1,
        p.prefix_len,
        p.prefix_r0,
        p.prefix_r1,
        p.req_lit_len,
        p.req_r0,
        p.req_r1,
        p.req_mode,
        p.req_min_off,
        p.req_max_off,
        p.anchored_start,
        p.anchored_end,
        p.leading_wb,
        p.trailing_wb,
        p.first_single_byte,
        p.first_count,
        p.first_list,
        p.pair_count,
        p.pair_len,
        p.pair_b0,
        p.pair_b1,
        p.pair_b2,
        p.has_fixed_cap1,
        p.cap1_lead,
        p.cap1_trail,
        p.is_onepass,
        p.has_dfa,
        p.has_dfa && p.dfa_accept[0] != 0,
        p.dfa_states,
        p.dfa_classes,
    };
}

template <FixedString Pat> struct Compiled {
    static constexpr BuildProgram bp = build_program<Pat>();
    static constexpr Meta m = make_meta(bp);
    static constexpr std::size_t kCaps = m.kCaps;

    struct Storage {
        std::array<Inst, m.kInsts> insts{};
        std::array<BitSet256, m.kClasses> cclasses{};
        std::array<char, m.kPrefix> prefix{};
        std::array<char, m.kReqLit> req_lit{};
        BitSet256 req_pre_class{};
        BitSet256 first_bytes{};
        std::array<std::uint8_t, kAlphabetSize> eq_class{};
        std::array<std::uint16_t, m.kDfaTrans> dfa_trans{};
    };

    static constexpr Storage data = []() consteval {
        Storage s{};
        for (std::size_t i = 0; i < m.kInsts; ++i) s.insts[i] = bp.insts[i];
        for (std::size_t i = 0; i < bp.n_cclasses; ++i) s.cclasses[i] = bp.cclasses[i];
        for (std::size_t i = 0; i < bp.prefix_len; ++i) s.prefix[i] = bp.prefix[i];
        for (std::size_t i = 0; i < bp.req_lit_len; ++i) s.req_lit[i] = bp.req_lit[i];
        s.req_pre_class = bp.req_pre_class;
        s.first_bytes = bp.first_bytes;
        if (bp.has_dfa) {
            s.eq_class = bp.eq_class;
            const std::uint16_t stride = bp.dfa_classes;
            for (std::size_t i = 0; i < m.kDfaTrans; ++i) {
                const std::uint8_t dst = bp.dfa_trans[i];
                if (dst == kDeadState) {
                    s.dfa_trans[i] = kDeadTrans;
                } else {
                    const std::uint16_t off = static_cast<std::uint16_t>(static_cast<std::uint16_t>(dst) * stride);
                    s.dfa_trans[i] = bp.dfa_accept[dst] != 0 ? static_cast<std::uint16_t>(off | kAcceptBit) : off;
                }
            }
        }
        return s;
    }();

    static constexpr ProgramView view{data.insts.data(),
                                      m.kInsts,
                                      data.cclasses.data(),
                                      m.kCaps,
                                      m.anchored_start,
                                      m.anchored_end,
                                      m.leading_wb,
                                      m.trailing_wb,
                                      data.prefix.data(),
                                      m.prefix_len,
                                      m.prefix_r0,
                                      m.prefix_r1,
                                      data.req_lit.data(),
                                      m.req_lit_len,
                                      m.req_r0,
                                      m.req_r1,
                                      m.req_mode,
                                      m.req_min_off,
                                      m.req_max_off,
                                      &data.req_pre_class,
                                      &data.first_bytes,
                                      m.first_single_byte,
                                      m.first_count,
                                      {m.first_list[0], m.first_list[1], m.first_list[2], m.first_list[3]},
                                      m.pair_count,
                                      m.pair_len,
                                      {m.pair_b0[0], m.pair_b0[1], m.pair_b0[2], m.pair_b0[3], m.pair_b0[4]},
                                      {m.pair_b1[0], m.pair_b1[1], m.pair_b1[2], m.pair_b1[3], m.pair_b1[4]},
                                      {m.pair_b2[0], m.pair_b2[1], m.pair_b2[2], m.pair_b2[3], m.pair_b2[4]},
                                      m.has_fixed_cap1,
                                      m.cap1_lead,
                                      m.cap1_trail,
                                      m.is_onepass,
                                      m.has_dfa,
                                      m.dfa_accept0,
                                      m.dfa_states,
                                      m.dfa_classes,
                                      data.eq_class.data(),
                                      data.dfa_trans.data()};
};

// ── Shared non-templated runtime engines ─────────────────────────────────────

[[nodiscard]] inline auto dfa_match_full(const ProgramView& p, std::string_view input) noexcept -> bool {
    if (p.leading_wb) {
        if (input.empty() || !is_word_byte(static_cast<unsigned char>(input[0]))) return false;
    }
    if (p.trailing_wb) {
        if (input.empty() || !is_word_byte(static_cast<unsigned char>(input.back()))) return false;
    }
    std::uint16_t cur = p.dfa_accept0 ? kAcceptBit : 0;
    const std::uint8_t* const eq = p.eq_class;
    const std::uint16_t* const trans = p.dfa_trans;
    const auto* const data = reinterpret_cast<const std::uint8_t*>(input.data());
    const std::size_t len = input.size();
    std::size_t i = 0;
    while (i + kDfaUnrollStep <= len) {
        cur = trans[(cur & kStateMask) + eq[data[i]]];
        if (cur == kDeadTrans) return false;
        cur = trans[(cur & kStateMask) + eq[data[i + 1]]];
        if (cur == kDeadTrans) return false;
        cur = trans[(cur & kStateMask) + eq[data[i + 2]]];
        if (cur == kDeadTrans) return false;
        cur = trans[(cur & kStateMask) + eq[data[i + 3]]];
        if (cur == kDeadTrans) return false;
        i += kDfaUnrollStep;
    }
    for (; i < len; ++i) {
        cur = trans[(cur & kStateMask) + eq[data[i]]];
        if (cur == kDeadTrans) return false;
    }
    return (cur & kAcceptBit) != 0;
}

[[nodiscard]] inline auto dfa_match_prefix(const ProgramView& p, std::string_view input, std::size_t start) noexcept
    -> std::size_t {
    const char* const data = input.data();
    const std::size_t len = input.size();
    if (p.leading_wb) {
        const bool left_w = start > 0 && is_word_byte(static_cast<unsigned char>(data[start - 1]));
        const bool right_w = start < len && is_word_byte(static_cast<unsigned char>(data[start]));
        if (left_w == right_w) return Span::npos;
    }
    std::uint16_t s = 0;
    std::size_t best = p.dfa_accept0 ? start : Span::npos;
    const std::uint8_t* const eq = p.eq_class;
    const std::uint16_t* const trans = p.dfa_trans;
    if (!p.trailing_wb && !p.anchored_end) {
        for (std::size_t i = start; i < len; ++i) {
            const std::uint16_t next = trans[s + eq[static_cast<unsigned char>(data[i])]];
            if (next == kDeadTrans) break;
            if ((next & kAcceptBit) != 0) best = i + 1;
            s = next & kStateMask;
        }
    } else {
        for (std::size_t i = start; i < len; ++i) {
            const std::uint16_t next = trans[s + eq[static_cast<unsigned char>(data[i])]];
            if (next == kDeadTrans) break;
            if ((next & kAcceptBit) != 0) {
                const std::size_t end_pos = i + 1;
                if (p.anchored_end && end_pos != len) {
                    s = next & kStateMask;
                    continue;
                }
                if (p.trailing_wb) {
                    const bool left_w = is_word_byte(static_cast<unsigned char>(data[i]));
                    const bool right_w = end_pos < len && is_word_byte(static_cast<unsigned char>(data[end_pos]));
                    if (left_w == right_w) {
                        s = next & kStateMask;
                        continue;
                    }
                }
                best = end_pos;
            }
            s = next & kStateMask;
        }
    }
    return best;
}

// Deterministic 1-pass capture extractor: zero queues, zero bitmasks, zero recursion.
// Precondition: DFA already verified that input[start_pos..input.size()) is a full match.
inline void onepass_exec(const ProgramView& p, std::string_view input, std::size_t start_pos, std::size_t* out_slots,
                         std::size_t n_slots) noexcept {
    for (std::size_t i = 0; i < n_slots; ++i) out_slots[i] = Span::npos;
    const Inst* const insts = p.insts;
    const BitSet256* const cclasses = p.cclasses;
    const char* const data = input.data();
    const std::size_t len = input.size();
    std::uint16_t pc = 0;
    std::size_t pos = start_pos;
    for (;;) {
        const Inst& ins = insts[pc];
        switch (ins.op) {
        case Op::Save:
            if (ins.arg < n_slots) out_slots[ins.arg] = pos;
            ++pc;
            break;
        case Op::Jump:
            pc = ins.arg;
            break;
        case Op::Split: {
            if (ins.pad == kOnePassLitPad) {
                std::uint16_t ap = ins.arg;
                std::size_t k = 0;
                bool ok_lit = true;
                while (insts[ap].op == Op::Byte) {
                    if (pos + k >= len || static_cast<unsigned char>(data[pos + k]) != insts[ap].arg) {
                        ok_lit = false;
                        break;
                    }
                    ++ap;
                    ++k;
                }
                if (ok_lit) {
                    pos += k;
                    pc = ap;
                } else {
                    pc = ins.arg2;
                }
                break;
            }
            const bool take_a = (pos == len)
                                    ? ((ins.pad & kOnePassEofBit) != 0)
                                    : cclasses[ins.pad & kOnePassClassMask].test(static_cast<unsigned char>(data[pos]));
            pc = take_a ? ins.arg : ins.arg2;
            break;
        }
        case Op::Byte:
        case Op::Any:
        case Op::AnyAll:
        case Op::Class:
            ++pos;
            ++pc;
            break;
        case Op::Bol:
        case Op::Eol:
        case Op::WordBound:
        case Op::NotWordBound:
            ++pc;
            break;
        case Op::Match:
            return;
        }
    }
}

template <class T> inline void swap_ptr(T*& a, T*& b) noexcept {
    T* const tmp = a;
    a = b;
    b = tmp;
}

// Single non-templated PikeVM: O(N * M) linear-time NFA with leftmost-first capture semantics.
// Zero-allocation, 64-bit bitmask `seen` (no memset), 32-byte fixed Slots copy, pointer-swapped queues (no memcpy).
[[gnu::noinline, nodiscard]] inline auto pike_exec(const ProgramView& p, std::string_view input, std::size_t start_pos,
                                                   bool full_match, std::size_t* out_slots,
                                                   std::size_t n_slots) noexcept -> bool {
    struct Slots {
        std::uint32_t v[kPikeMaxSlots];
    };
    const std::size_t stride = n_slots <= kPikeMaxSlots ? n_slots : kPikeMaxSlots;
    std::uint16_t pc_buf0[kPikeMaxThreads];
    std::uint16_t pc_buf1[kPikeMaxThreads];
    Slots slot_buf0[kPikeMaxThreads];
    Slots slot_buf1[kPikeMaxThreads];
    std::uint16_t* cur_pc = pc_buf0;
    std::uint16_t* nxt_pc = pc_buf1;
    Slots* cur_slots = slot_buf0;
    Slots* nxt_slots = slot_buf1;
    std::uint64_t seen[kBitSetWords]{0, 0, 0, 0};
    const bool small_prog = p.n_insts <= kMaxDfaInsts;
    std::size_t cur_n = 0;
    const std::size_t len = input.size();
    const char* const data = input.data();
    const Inst* const insts = p.insts;
    const BitSet256* const cclasses = p.cclasses;

    auto add_thread = [&](auto& self, std::uint16_t* pcs, Slots* sbuf, std::size_t& count, std::uint16_t pc,
                          const Slots& slots, std::size_t pos) noexcept -> void {
        const std::uint64_t bit = std::uint64_t{1} << (pc & kWordMask);
        std::uint64_t& word = seen[pc >> kWordShift];
        if ((word & bit) != 0) return;
        word |= bit;
        const Inst& ins = insts[pc];
        switch (ins.op) {
        case Op::Jump:
            self(self, pcs, sbuf, count, ins.arg, slots, pos);
            return;
        case Op::Split:
            self(self, pcs, sbuf, count, ins.arg, slots, pos);
            self(self, pcs, sbuf, count, ins.arg2, slots, pos);
            return;
        case Op::Save: {
            Slots ns = slots;
            if (ins.arg < kPikeMaxSlots) ns.v[ins.arg] = static_cast<std::uint32_t>(pos - start_pos);
            self(self, pcs, sbuf, count, static_cast<std::uint16_t>(pc + 1), ns, pos);
            return;
        }
        case Op::Bol:
            if (pos == 0) self(self, pcs, sbuf, count, static_cast<std::uint16_t>(pc + 1), slots, pos);
            return;
        case Op::Eol:
            if (pos == len) self(self, pcs, sbuf, count, static_cast<std::uint16_t>(pc + 1), slots, pos);
            return;
        case Op::WordBound:
        case Op::NotWordBound: {
            const bool left_w = pos > 0 && is_word_byte(static_cast<unsigned char>(data[pos - 1]));
            const bool right_w = pos < len && is_word_byte(static_cast<unsigned char>(data[pos]));
            if ((ins.op == Op::WordBound) == (left_w != right_w)) {
                self(self, pcs, sbuf, count, static_cast<std::uint16_t>(pc + 1), slots, pos);
            }
            return;
        }
        default:
            if (count < kPikeMaxThreads) {
                pcs[count] = pc;
                sbuf[count] = slots;
                ++count;
            }
            return;
        }
    };

    const Slots init_slots{{kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot}};
    add_thread(add_thread, cur_pc, cur_slots, cur_n, 0, init_slots, start_pos);

    bool matched = false;
    Slots best_slots = init_slots;
    for (std::size_t pos = start_pos; pos <= len; ++pos) {
        if (cur_n == 0) break;
        std::size_t nxt_n = 0;
        if (small_prog) {
            seen[0] = 0;
        } else {
            seen[0] = seen[1] = seen[2] = seen[3] = 0;
        }
        const bool at_end = (pos == len);
        const unsigned ch = at_end ? 0U : static_cast<unsigned char>(data[pos]);

        for (std::size_t i = 0; i < cur_n; ++i) {
            const std::uint16_t pc = cur_pc[i];
            const Inst& ins = insts[pc];
            const Slots& tslots = cur_slots[i];
            if (ins.op == Op::Match) {
                if (!full_match || at_end) {
                    matched = true;
                    best_slots = tslots;
                    break;
                }
                continue;
            }
            if (at_end) continue;
            bool hit = false;
            if (ins.op == Op::Byte)
                hit = (ch == ins.arg);
            else if (ins.op == Op::Any)
                hit = (ch != '\n');
            else if (ins.op == Op::AnyAll)
                hit = true;
            else if (ins.op == Op::Class)
                hit = cclasses[ins.arg].test(ch);
            if (hit) {
                add_thread(add_thread, nxt_pc, nxt_slots, nxt_n, static_cast<std::uint16_t>(pc + 1), tslots, pos + 1);
            }
        }
        if (at_end) break;
        swap_ptr(cur_pc, nxt_pc);
        swap_ptr(cur_slots, nxt_slots);
        cur_n = nxt_n;
    }

    if (matched) {
        for (std::size_t i = 0; i < stride; ++i) {
            out_slots[i] = best_slots.v[i] == kNoSlot ? Span::npos : (start_pos + best_slots.v[i]);
        }
        for (std::size_t i = stride; i < n_slots; ++i) out_slots[i] = Span::npos;
    }
    return matched;
}

#if SCEPTRE_SIMD
using i8x16 = signed char __attribute__((vector_size(kSimdWidth)));

[[nodiscard]] inline auto simd_splat(std::uint8_t ub) noexcept -> i8x16 {
    const auto b = static_cast<signed char>(ub);
    return i8x16{b, b, b, b, b, b, b, b, b, b, b, b, b, b, b, b};
}

[[nodiscard]] inline auto simd_load(const std::uint8_t* p) noexcept -> i8x16 {
    i8x16 v;
    std::memcpy(&v, p, kSimdWidth);
    return v;
}

template <class V> [[nodiscard]] inline auto simd_first_match(V v, std::size_t base) noexcept -> std::size_t {
    std::uint64_t lanes[2];
    std::memcpy(lanes, &v, kSimdWidth);
    if (lanes[0] != 0) return base + (static_cast<std::size_t>(__builtin_ctzll(lanes[0])) >> kByteBitShift);
    return base + kLaneBytes + (static_cast<std::size_t>(__builtin_ctzll(lanes[1])) >> kByteBitShift);
}

template <class V> [[nodiscard]] inline auto simd_any(V v) noexcept -> bool {
    std::uint64_t lanes[2];
    std::memcpy(lanes, &v, kSimdWidth);
    return (lanes[0] | lanes[1]) != 0;
}

[[nodiscard]] inline auto find_byte_simd(const char* data, std::size_t len, std::size_t pos, std::uint8_t b0) noexcept
    -> std::size_t {
    const i8x16 v0 = simd_splat(b0);
    std::size_t i = pos;
    const auto* const p = reinterpret_cast<const std::uint8_t*>(data);
    while (i + kSimdWidth4 <= len) {
        const auto m0 = (simd_load(p + i) == v0);
        const auto m1 = (simd_load(p + i + kSimdWidth) == v0);
        const auto m2 = (simd_load(p + i + kSimdWidth2) == v0);
        const auto m3 = (simd_load(p + i + kSimdWidth * 3) == v0);
        if (simd_any((m0 | m1) | (m2 | m3))) {
            if (simd_any(m0)) return simd_first_match(m0, i);
            if (simd_any(m1)) return simd_first_match(m1, i + kSimdWidth);
            if (simd_any(m2)) return simd_first_match(m2, i + kSimdWidth2);
            return simd_first_match(m3, i + kSimdWidth * 3);
        }
        i += kSimdWidth4;
    }
    while (i + kSimdWidth <= len) {
        const auto m0 = (simd_load(p + i) == v0);
        if (simd_any(m0)) return simd_first_match(m0, i);
        i += kSimdWidth;
    }
    for (; i < len; ++i) {
        if (p[i] == b0) return i;
    }
    return Span::npos;
}

[[nodiscard]] inline auto find_any2_simd(const char* data, std::size_t len, std::size_t pos, std::uint8_t b0,
                                         std::uint8_t b1) noexcept -> std::size_t {
    const i8x16 v0 = simd_splat(b0);
    const i8x16 v1 = simd_splat(b1);
    std::size_t i = pos;
    const auto* const p = reinterpret_cast<const std::uint8_t*>(data);
    while (i + kSimdWidth2 <= len) {
        const i8x16 c0 = simd_load(p + i);
        const i8x16 c1 = simd_load(p + i + kSimdWidth);
        const auto m0 = (c0 == v0) | (c0 == v1);
        const auto m1 = (c1 == v0) | (c1 == v1);
        if (simd_any(m0 | m1)) {
            if (simd_any(m0)) return simd_first_match(m0, i);
            return simd_first_match(m1, i + kSimdWidth);
        }
        i += kSimdWidth2;
    }
    while (i + kSimdWidth <= len) {
        const i8x16 c0 = simd_load(p + i);
        const auto m0 = (c0 == v0) | (c0 == v1);
        if (simd_any(m0)) return simd_first_match(m0, i);
        i += kSimdWidth;
    }
    for (; i < len; ++i) {
        if (p[i] == b0 || p[i] == b1) return i;
    }
    return Span::npos;
}

[[nodiscard]] inline auto find_any3_simd(const char* data, std::size_t len, std::size_t pos, std::uint8_t b0,
                                         std::uint8_t b1, std::uint8_t b2) noexcept -> std::size_t {
    const i8x16 v0 = simd_splat(b0);
    const i8x16 v1 = simd_splat(b1);
    const i8x16 v2 = simd_splat(b2);
    std::size_t i = pos;
    const auto* const p = reinterpret_cast<const std::uint8_t*>(data);
    while (i + kSimdWidth <= len) {
        const i8x16 c = simd_load(p + i);
        const auto m = (c == v0) | (c == v1) | (c == v2);
        if (simd_any(m)) return simd_first_match(m, i);
        i += kSimdWidth;
    }
    for (; i < len; ++i) {
        if (p[i] == b0 || p[i] == b1 || p[i] == b2) return i;
    }
    return Span::npos;
}

[[nodiscard]] inline auto find_any4_simd(const char* data, std::size_t len, std::size_t pos, std::uint8_t b0,
                                         std::uint8_t b1, std::uint8_t b2, std::uint8_t b3) noexcept -> std::size_t {
    const i8x16 v0 = simd_splat(b0);
    const i8x16 v1 = simd_splat(b1);
    const i8x16 v2 = simd_splat(b2);
    const i8x16 v3 = simd_splat(b3);
    std::size_t i = pos;
    const auto* const p = reinterpret_cast<const std::uint8_t*>(data);
    while (i + kSimdWidth <= len) {
        const i8x16 c = simd_load(p + i);
        const auto m = ((c == v0) | (c == v1)) | ((c == v2) | (c == v3));
        if (simd_any(m)) return simd_first_match(m, i);
        i += kSimdWidth;
    }
    for (; i < len; ++i) {
        if (p[i] == b0 || p[i] == b1 || p[i] == b2 || p[i] == b3) return i;
    }
    return Span::npos;
}

[[nodiscard]] inline auto find_pairs_simd(const char* data, std::size_t len, std::size_t pos, const std::uint8_t* b0,
                                          const std::uint8_t* b1, std::uint8_t count) noexcept -> std::size_t {
    if (pos + 2 > len) return Span::npos;
    const auto* const p = reinterpret_cast<const std::uint8_t*>(data);
    const std::size_t limit = len - 1;
    std::size_t i = pos;
    if (count == 2) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]);
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i);
            const i8x16 x1 = simd_load(p + i + 1);
            const auto m = ((x0 == a0) & (x1 == a1)) | ((x0 == c0) & (x1 == c1));
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    } else if (count == 3) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]);
        const i8x16 d0 = simd_splat(b0[2]), d1 = simd_splat(b1[2]);
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i);
            const i8x16 x1 = simd_load(p + i + 1);
            const auto m = ((x0 == a0) & (x1 == a1)) | ((x0 == c0) & (x1 == c1)) | ((x0 == d0) & (x1 == d1));
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    } else if (count == 4) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]);
        const i8x16 d0 = simd_splat(b0[2]), d1 = simd_splat(b1[2]);
        const i8x16 e0 = simd_splat(b0[3]), e1 = simd_splat(b1[3]);
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i);
            const i8x16 x1 = simd_load(p + i + 1);
            const auto m = (((x0 == a0) & (x1 == a1)) | ((x0 == c0) & (x1 == c1))) |
                           (((x0 == d0) & (x1 == d1)) | ((x0 == e0) & (x1 == e1)));
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    } else if (count == 5) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]);
        const i8x16 d0 = simd_splat(b0[2]), d1 = simd_splat(b1[2]);
        const i8x16 e0 = simd_splat(b0[3]), e1 = simd_splat(b1[3]);
        const i8x16 f0 = simd_splat(b0[4]), f1 = simd_splat(b1[4]);
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i);
            const i8x16 x1 = simd_load(p + i + 1);
            const auto m = (((x0 == a0) & (x1 == a1)) | ((x0 == c0) & (x1 == c1))) |
                           (((x0 == d0) & (x1 == d1)) | ((x0 == e0) & (x1 == e1))) | ((x0 == f0) & (x1 == f1));
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    } else {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]);
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i);
            const i8x16 x1 = simd_load(p + i + 1);
            const auto m = (x0 == a0) & (x1 == a1);
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    }
    for (; i < limit; ++i) {
        for (std::uint8_t k = 0; k < count; ++k) {
            if (p[i] == b0[k] && p[i + 1] == b1[k]) return i;
        }
    }
    return Span::npos;
}

[[nodiscard]] inline auto find_triples_simd(const char* data, std::size_t len, std::size_t pos, const std::uint8_t* b0,
                                            const std::uint8_t* b1, const std::uint8_t* b2, std::uint8_t count) noexcept
    -> std::size_t {
    if (pos + 3 > len) return Span::npos;
    const auto* const p = reinterpret_cast<const std::uint8_t*>(data);
    const std::size_t limit = len - 2;
    std::size_t i = pos;
    if (count == 2) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]), a2 = simd_splat(b2[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]), c2 = simd_splat(b2[1]);
        while (i + kSimdWidth2 <= limit) {
            const i8x16 x0 = simd_load(p + i), x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
            const i8x16 y0 = simd_load(p + i + kSimdWidth), y1 = simd_load(p + i + kSimdWidth + 1),
                        y2 = simd_load(p + i + kSimdWidth + 2);
            const auto m0 = ((x0 == a0) & (x1 == a1) & (x2 == a2)) | ((x0 == c0) & (x1 == c1) & (x2 == c2));
            const auto m1 = ((y0 == a0) & (y1 == a1) & (y2 == a2)) | ((y0 == c0) & (y1 == c1) & (y2 == c2));
            if (simd_any(m0 | m1)) {
                if (simd_any(m0)) return simd_first_match(m0, i);
                return simd_first_match(m1, i + kSimdWidth);
            }
            i += kSimdWidth2;
        }
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i), x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
            const auto m = ((x0 == a0) & (x1 == a1) & (x2 == a2)) | ((x0 == c0) & (x1 == c1) & (x2 == c2));
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    } else if (count == 4) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]), a2 = simd_splat(b2[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]), c2 = simd_splat(b2[1]);
        const i8x16 d0 = simd_splat(b0[2]), d1 = simd_splat(b1[2]), d2 = simd_splat(b2[2]);
        const i8x16 e0 = simd_splat(b0[3]), e1 = simd_splat(b1[3]), e2 = simd_splat(b2[3]);
        while (i + kSimdWidth2 <= limit) {
            const i8x16 x0 = simd_load(p + i), x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
            const i8x16 y0 = simd_load(p + i + kSimdWidth), y1 = simd_load(p + i + kSimdWidth + 1),
                        y2 = simd_load(p + i + kSimdWidth + 2);
            const auto m0 = (((x0 == a0) & (x1 == a1) & (x2 == a2)) | ((x0 == c0) & (x1 == c1) & (x2 == c2))) |
                            (((x0 == d0) & (x1 == d1) & (x2 == d2)) | ((x0 == e0) & (x1 == e1) & (x2 == e2)));
            const auto m1 = (((y0 == a0) & (y1 == a1) & (y2 == a2)) | ((y0 == c0) & (y1 == c1) & (y2 == c2))) |
                            (((y0 == d0) & (y1 == d1) & (y2 == d2)) | ((y0 == e0) & (y1 == e1) & (y2 == e2)));
            if (simd_any(m0 | m1)) {
                if (simd_any(m0)) return simd_first_match(m0, i);
                return simd_first_match(m1, i + kSimdWidth);
            }
            i += kSimdWidth2;
        }
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i), x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
            const auto m = (((x0 == a0) & (x1 == a1) & (x2 == a2)) | ((x0 == c0) & (x1 == c1) & (x2 == c2))) |
                           (((x0 == d0) & (x1 == d1) & (x2 == d2)) | ((x0 == e0) & (x1 == e1) & (x2 == e2)));
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    } else if (count == 5) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]), a2 = simd_splat(b2[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]), c2 = simd_splat(b2[1]);
        const i8x16 d0 = simd_splat(b0[2]), d1 = simd_splat(b1[2]), d2 = simd_splat(b2[2]);
        const i8x16 e0 = simd_splat(b0[3]), e1 = simd_splat(b1[3]), e2 = simd_splat(b2[3]);
        const i8x16 f0 = simd_splat(b0[4]), f1 = simd_splat(b1[4]), f2 = simd_splat(b2[4]);
        while (i + kSimdWidth2 <= limit) {
            const i8x16 x0 = simd_load(p + i);
            const i8x16 y0 = simd_load(p + i + kSimdWidth);
            const auto hx = (x0 == a0) | (x0 == c0) | (x0 == d0) | (x0 == e0) | (x0 == f0);
            const auto hy = (y0 == a0) | (y0 == c0) | (y0 == d0) | (y0 == e0) | (y0 == f0);
            if (simd_any(hx | hy)) {
                if (simd_any(hx)) {
                    const i8x16 x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
                    const auto m = (((x0 == a0) & (x1 == a1) & (x2 == a2)) | ((x0 == c0) & (x1 == c1) & (x2 == c2))) |
                                   (((x0 == d0) & (x1 == d1) & (x2 == d2)) | ((x0 == e0) & (x1 == e1) & (x2 == e2))) |
                                   ((x0 == f0) & (x1 == f1) & (x2 == f2));
                    if (simd_any(m)) return simd_first_match(m, i);
                }
                if (simd_any(hy)) {
                    const i8x16 y1 = simd_load(p + i + kSimdWidth + 1), y2 = simd_load(p + i + kSimdWidth + 2);
                    const auto m = (((y0 == a0) & (y1 == a1) & (y2 == a2)) | ((y0 == c0) & (y1 == c1) & (y2 == c2))) |
                                   (((y0 == d0) & (y1 == d1) & (y2 == d2)) | ((y0 == e0) & (y1 == e1) & (y2 == e2))) |
                                   ((y0 == f0) & (y1 == f1) & (y2 == f2));
                    if (simd_any(m)) return simd_first_match(m, i + kSimdWidth);
                }
            }
            i += kSimdWidth2;
        }
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i);
            const auto h0 = (x0 == a0) | (x0 == c0) | (x0 == d0) | (x0 == e0) | (x0 == f0);
            if (simd_any(h0)) {
                const i8x16 x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
                const auto m = (((x0 == a0) & (x1 == a1) & (x2 == a2)) | ((x0 == c0) & (x1 == c1) & (x2 == c2))) |
                               (((x0 == d0) & (x1 == d1) & (x2 == d2)) | ((x0 == e0) & (x1 == e1) & (x2 == e2))) |
                               ((x0 == f0) & (x1 == f1) & (x2 == f2));
                if (simd_any(m)) return simd_first_match(m, i);
            }
            i += kSimdWidth;
        }
    } else if (count == 3) {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]), a2 = simd_splat(b2[0]);
        const i8x16 c0 = simd_splat(b0[1]), c1 = simd_splat(b1[1]), c2 = simd_splat(b2[1]);
        const i8x16 d0 = simd_splat(b0[2]), d1 = simd_splat(b1[2]), d2 = simd_splat(b2[2]);
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i), x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
            const auto m = ((x0 == a0) & (x1 == a1) & (x2 == a2)) | ((x0 == c0) & (x1 == c1) & (x2 == c2)) |
                           ((x0 == d0) & (x1 == d1) & (x2 == d2));
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    } else {
        const i8x16 a0 = simd_splat(b0[0]), a1 = simd_splat(b1[0]), a2 = simd_splat(b2[0]);
        while (i + kSimdWidth <= limit) {
            const i8x16 x0 = simd_load(p + i), x1 = simd_load(p + i + 1), x2 = simd_load(p + i + 2);
            const auto m = (x0 == a0) & (x1 == a1) & (x2 == a2);
            if (simd_any(m)) return simd_first_match(m, i);
            i += kSimdWidth;
        }
    }
    for (; i < limit; ++i) {
        for (std::uint8_t k = 0; k < count; ++k) {
            if (p[i] == b0[k] && p[i + 1] == b1[k] && p[i + 2] == b2[k]) return i;
        }
    }
    return Span::npos;
}

[[nodiscard]] inline auto find_lit_simd(const char* data, std::size_t len, const char* needle, std::size_t nlen,
                                        std::size_t pos, std::uint8_t r0 = 0, std::uint8_t r1 = 0) noexcept
    -> std::size_t {
    if (pos + nlen > len) return Span::npos;
    if (nlen == 1) return find_byte_simd(data, len, pos, static_cast<std::uint8_t>(needle[0]));
    const std::size_t o0 = r0;
    const std::size_t o1 = (r1 == r0) ? (nlen - 1) : r1;
    const std::uint8_t b0 = static_cast<std::uint8_t>(needle[o0]);
    const std::uint8_t b1 = static_cast<std::uint8_t>(needle[o1]);
    const i8x16 v0 = simd_splat(b0);
    const i8x16 v1 = simd_splat(b1);
    const auto* const p = reinterpret_cast<const std::uint8_t*>(data);
    const std::size_t limit = len - nlen + 1;
    std::size_t i = pos;
    auto check_vec = [&](auto eq, std::size_t base) noexcept -> std::size_t {
        std::uint64_t lanes[2];
        std::memcpy(lanes, &eq, kSimdWidth);
        std::uint64_t lo = lanes[0];
        std::uint64_t hi = lanes[1];
        while (lo != 0) {
            const std::size_t off = static_cast<std::size_t>(__builtin_ctzll(lo)) >> kByteBitShift;
            if (nlen == 2 || std::memcmp(data + base + off, needle, nlen) == 0) return base + off;
            lo &= ~(kByteMask << (off * kLaneBytes));
        }
        while (hi != 0) {
            const std::size_t off = static_cast<std::size_t>(__builtin_ctzll(hi)) >> kByteBitShift;
            if (nlen == 2 || std::memcmp(data + base + kLaneBytes + off, needle, nlen) == 0) {
                return base + kLaneBytes + off;
            }
            hi &= ~(kByteMask << (off * kLaneBytes));
        }
        return Span::npos;
    };
    while (i + kSimdWidth4 <= limit) {
        const auto eq0 = (simd_load(p + i + o0) == v0) & (simd_load(p + i + o1) == v1);
        const auto eq1 = (simd_load(p + i + kSimdWidth + o0) == v0) & (simd_load(p + i + kSimdWidth + o1) == v1);
        const auto eq2 = (simd_load(p + i + kSimdWidth2 + o0) == v0) & (simd_load(p + i + kSimdWidth2 + o1) == v1);
        const auto eq3 =
            (simd_load(p + i + kSimdWidth * 3 + o0) == v0) & (simd_load(p + i + kSimdWidth * 3 + o1) == v1);
        if (simd_any((eq0 | eq1) | (eq2 | eq3))) {
            if (simd_any(eq0)) {
                if (const std::size_t hit = check_vec(eq0, i); hit != Span::npos) return hit;
            }
            if (simd_any(eq1)) {
                if (const std::size_t hit = check_vec(eq1, i + kSimdWidth); hit != Span::npos) return hit;
            }
            if (simd_any(eq2)) {
                if (const std::size_t hit = check_vec(eq2, i + kSimdWidth2); hit != Span::npos) return hit;
            }
            if (simd_any(eq3)) {
                if (const std::size_t hit = check_vec(eq3, i + kSimdWidth * 3); hit != Span::npos) return hit;
            }
        }
        i += kSimdWidth4;
    }
    while (i + kSimdWidth <= limit) {
        const auto eq = (simd_load(p + i + o0) == v0) & (simd_load(p + i + o1) == v1);
        if (simd_any(eq)) {
            if (const std::size_t hit = check_vec(eq, i); hit != Span::npos) return hit;
        }
        i += kSimdWidth;
    }
    for (; i < limit; ++i) {
        if (p[i + o0] == b0 && p[i + o1] == b1 && (nlen == 2 || std::memcmp(data + i, needle, nlen) == 0)) {
            return i;
        }
    }
    return Span::npos;
}
#endif

[[nodiscard]] inline auto find_lit(std::string_view input, const char* needle, std::size_t nlen, std::size_t pos,
                                   std::uint8_t r0 = 0, std::uint8_t r1 = 0) noexcept -> std::size_t {
    if (pos + nlen > input.size()) return Span::npos;
#if SCEPTRE_SIMD
    return find_lit_simd(input.data(), input.size(), needle, nlen, pos, r0, r1);
#else
    (void)r0;
    (void)r1;
    if (nlen == 1) {
        const void* hit = std::memchr(input.data() + pos, static_cast<unsigned char>(needle[0]), input.size() - pos);
        return hit ? static_cast<std::size_t>(static_cast<const char*>(hit) - input.data()) : Span::npos;
    }
    const std::size_t f = input.find(std::string_view{needle, nlen}, pos);
    return f == std::string_view::npos ? Span::npos : f;
#endif
}

[[nodiscard]] inline auto find_candidate(const ProgramView& p, std::string_view input, std::size_t pos) noexcept
    -> std::size_t {
    if (p.anchored_start) {
        return pos == 0 ? 0 : Span::npos;
    }
    if (p.prefix_len > 0) {
        return find_lit(input, p.prefix, p.prefix_len, pos, p.prefix_r0, p.prefix_r1);
    }
#if SCEPTRE_SIMD
    if (p.pair_count >= 1) {
        if (p.pair_len == 3) {
            return find_triples_simd(input.data(), input.size(), pos, p.pair_b0, p.pair_b1, p.pair_b2, p.pair_count);
        }
        return find_pairs_simd(input.data(), input.size(), pos, p.pair_b0, p.pair_b1, p.pair_count);
    }
    if (p.first_count == 1) {
        return find_byte_simd(input.data(), input.size(), pos, p.first_list[0]);
    }
    if (p.first_count == 2) {
        return find_any2_simd(input.data(), input.size(), pos, p.first_list[0], p.first_list[1]);
    }
    if (p.first_count == 3) {
        return find_any3_simd(input.data(), input.size(), pos, p.first_list[0], p.first_list[1], p.first_list[2]);
    }
    if (p.first_count == 4) {
        return find_any4_simd(input.data(), input.size(), pos, p.first_list[0], p.first_list[1], p.first_list[2],
                              p.first_list[3]);
    }
#else
    if (p.first_single_byte >= 0) {
        const void* hit = std::memchr(input.data() + pos, p.first_single_byte, input.size() - pos);
        return hit ? static_cast<std::size_t>(static_cast<const char*>(hit) - input.data()) : Span::npos;
    }
#endif
    const BitSet256& fb = *p.first_bytes;
    const char* const data = input.data();
    const std::size_t len = input.size();
    for (std::size_t i = pos; i < len; ++i) {
        if (fb.test(static_cast<unsigned char>(data[i]))) return i;
    }
    return Span::npos;
}

template <std::size_t NumCaps>
[[nodiscard]] inline auto fill_result(std::string_view input, const std::size_t* slots) noexcept
    -> MatchResult<NumCaps> {
    MatchResult<NumCaps> res{};
    res.ok = true;
    for (std::size_t i = 0; i < NumCaps; ++i) {
        const std::size_t b = slots[i * 2];
        const std::size_t e = slots[i * 2 + 1];
        if (b != Span::npos && e != Span::npos && e >= b) {
            res.caps[i] = CaptureView{input.substr(b, e - b), true};
        }
    }
    return res;
}

template <std::size_t kCaps>
[[nodiscard]] inline auto try_match_at(const ProgramView& p, std::string_view input, std::size_t cand) noexcept
    -> MatchResult<kCaps> {
    if (p.has_dfa) {
        const std::size_t end = dfa_match_prefix(p, input, cand);
        if (end != Span::npos) {
            if constexpr (kCaps == 1) {
                MatchResult<1> res{};
                res.ok = true;
                res.caps[0] = CaptureView{input.substr(cand, end - cand), true};
                return res;
            } else if constexpr (kCaps == 2) {
                if (p.has_fixed_cap1) {
                    MatchResult<2> res{};
                    res.ok = true;
                    res.caps[0] = CaptureView{input.substr(cand, end - cand), true};
                    const std::size_t c1_b = cand + p.cap1_lead;
                    const std::size_t c1_e = end - p.cap1_trail;
                    res.caps[1] = CaptureView{input.substr(c1_b, c1_e - c1_b), true};
                    return res;
                }
                std::array<std::size_t, kCaps * 2> slots{};
                if (p.is_onepass) {
                    onepass_exec(p, input.substr(0, end), cand, slots.data(), kCaps * 2);
                    return fill_result<kCaps>(input, slots.data());
                }
                if (pike_exec(p, input.substr(0, end), cand, true, slots.data(), kCaps * 2)) {
                    return fill_result<kCaps>(input, slots.data());
                }
            } else {
                std::array<std::size_t, kCaps * 2> slots{};
                if (p.is_onepass) {
                    onepass_exec(p, input.substr(0, end), cand, slots.data(), kCaps * 2);
                    return fill_result<kCaps>(input, slots.data());
                }
                if (pike_exec(p, input.substr(0, end), cand, true, slots.data(), kCaps * 2)) {
                    return fill_result<kCaps>(input, slots.data());
                }
            }
        }
        return {};
    }
    std::array<std::size_t, kCaps * 2> slots{};
    if (pike_exec(p, input, cand, false, slots.data(), kCaps * 2)) {
        return fill_result<kCaps>(input, slots.data());
    }
    return {};
}

} // namespace detail

// ── Public API ───────────────────────────────────────────────────────────────

template <FixedString Pat>
[[nodiscard]] inline auto match(std::string_view input) noexcept -> MatchResult<detail::Compiled<Pat>::kCaps> {
    constexpr auto& p = detail::Compiled<Pat>::view;
    constexpr std::size_t kCaps = detail::Compiled<Pat>::kCaps;
    if constexpr (kCaps == 1) {
        if (p.has_dfa) {
            if (!detail::dfa_match_full(p, input)) return {};
            MatchResult<1> res{};
            res.ok = true;
            res.caps[0] = CaptureView{input, true};
            return res;
        }
    } else if constexpr (kCaps == 2) {
        if (p.has_dfa) {
            if (!detail::dfa_match_full(p, input)) return {};
            if (p.has_fixed_cap1) {
                MatchResult<2> res{};
                res.ok = true;
                res.caps[0] = CaptureView{input, true};
                res.caps[1] = CaptureView{input.substr(p.cap1_lead, input.size() - p.cap1_lead - p.cap1_trail), true};
                return res;
            }
        }
    } else if (p.has_dfa) {
        if (!detail::dfa_match_full(p, input)) return {};
    }
    std::array<std::size_t, kCaps * 2> slots{};
    if (p.is_onepass) {
        detail::onepass_exec(p, input, 0, slots.data(), kCaps * 2);
        return detail::fill_result<kCaps>(input, slots.data());
    }
    if (!detail::pike_exec(p, input, 0, true, slots.data(), kCaps * 2)) return {};
    return detail::fill_result<kCaps>(input, slots.data());
}

template <FixedString Pat>
[[nodiscard]] inline auto starts_with(std::string_view input) noexcept -> MatchResult<detail::Compiled<Pat>::kCaps> {
    constexpr auto& p = detail::Compiled<Pat>::view;
    constexpr std::size_t kCaps = detail::Compiled<Pat>::kCaps;
    return detail::try_match_at<kCaps>(p, input, 0);
}

template <FixedString Pat>
[[nodiscard]] inline auto search(std::string_view input, std::size_t start = 0) noexcept
    -> MatchResult<detail::Compiled<Pat>::kCaps> {
    constexpr auto& p = detail::Compiled<Pat>::view;
    constexpr auto m = detail::Compiled<Pat>::m;
    constexpr std::size_t kCaps = detail::Compiled<Pat>::kCaps;
    const std::size_t len = input.size();
    const char* const data = input.data();

    // Fast Path 1: Inner mandatory literal at bounded offset [min_off, max_off]
    if constexpr (m.req_mode == detail::ReqMode::Bounded) {
        std::size_t min_cand = start;
        std::size_t search_r = start + m.req_min_off;
        const detail::BitSet256& fb = *p.first_bytes;
        while (search_r + m.req_lit_len <= len) {
            const std::size_t r = detail::find_lit(input, p.req_lit, m.req_lit_len, search_r, m.req_r0, m.req_r1);
            if (r == Span::npos) return {};
            const std::size_t lo = (r > m.req_max_off && r - m.req_max_off > min_cand) ? (r - m.req_max_off) : min_cand;
            const std::size_t hi = r - m.req_min_off;
            for (std::size_t cand = lo; cand <= hi; ++cand) {
                if (!fb.test(static_cast<unsigned char>(data[cand]))) continue;
                if (auto res = detail::try_match_at<kCaps>(p, input, cand)) return res;
            }
            min_cand = hi + 1;
            search_r = r + 1;
        }
        return {};
    }

    // Fast Path 2: Inner mandatory literal preceded by a single character class (e.g. email before '@')
    if constexpr (m.req_mode == detail::ReqMode::PreClass) {
        std::size_t min_cand = start;
        std::size_t search_r = start + m.req_min_off;
        const detail::BitSet256& pre = *p.req_pre_class;
        const detail::BitSet256& fb = *p.first_bytes;
        while (search_r + m.req_lit_len <= len) {
            const std::size_t r = detail::find_lit(input, p.req_lit, m.req_lit_len, search_r, m.req_r0, m.req_r1);
            if (r == Span::npos) return {};
            std::size_t b = r;
            while (b > min_cand && pre.test(static_cast<unsigned char>(data[b - 1]))) --b;
            if (r - b >= m.req_min_off) {
                const std::size_t hi = r - m.req_min_off;
                for (std::size_t cand = b; cand <= hi; ++cand) {
                    if (cand < len && !fb.test(static_cast<unsigned char>(data[cand]))) continue;
                    if (auto res = detail::try_match_at<kCaps>(p, input, cand)) return res;
                }
                min_cand = hi + 1;
            }
            search_r = r + 1;
        }
        return {};
    }

    // Fast Path 2b: prefix + Class*/Class+ + req_lit (e.g. --\s*@sql:name:, set\((\w+)_PACKAGE_DIR)
    if constexpr (m.req_mode == detail::ReqMode::PrefixPreClass) {
        std::size_t min_cand = start;
        std::size_t search_r = start + m.prefix_len + m.req_min_off;
        const detail::BitSet256& pre = *p.req_pre_class;
        while (search_r + m.req_lit_len <= len) {
            const std::size_t r = detail::find_lit(input, p.req_lit, m.req_lit_len, search_r, m.req_r0, m.req_r1);
            if (r == Span::npos) return {};
            std::size_t b = r;
            while (b > min_cand + m.prefix_len && pre.test(static_cast<unsigned char>(data[b - 1]))) --b;
            if (r - b >= m.req_min_off && b >= min_cand + m.prefix_len) {
                const std::size_t cand = b - m.prefix_len;
                if (std::memcmp(data + cand, p.prefix, m.prefix_len) == 0) {
                    if (auto res = detail::try_match_at<kCaps>(p, input, cand)) return res;
                    min_cand = cand + 1;
                }
            }
            search_r = r + 1;
        }
        return {};
    }

    // Fast Path 3: Mandatory literal existence prefilter when longer than prefix
    if constexpr (m.req_lit_len > m.prefix_len) {
        if (detail::find_lit(input, p.req_lit, m.req_lit_len, start, m.req_r0, m.req_r1) == Span::npos) {
            return {};
        }
    }

    std::size_t pos = start;
    while (pos <= len) {
        const std::size_t cand = detail::find_candidate(p, input, pos);
        if (cand == Span::npos) {
            if (pos == len && p.has_dfa && p.dfa_accept0) {
                MatchResult<kCaps> res{};
                res.ok = true;
                res.caps[0] = CaptureView{input.substr(len, 0), true};
                return res;
            }
            return {};
        }
        if (auto res = detail::try_match_at<kCaps>(p, input, cand)) return res;
        if constexpr (m.anchored_start) return {};
        pos = cand + 1;
    }
    return {};
}

template <FixedString Pat> struct SearchRange {
    std::string_view input;
    using Result = MatchResult<detail::Compiled<Pat>::kCaps>;

    struct Iterator {
        using difference_type = std::ptrdiff_t;
        using value_type = Result;

        std::string_view input{};
        std::size_t pos = 0;
        Result cur{};
        bool done = true;

        void advance() noexcept {
            if (pos > input.size()) {
                done = true;
                return;
            }
            cur = search<Pat>(input, pos);
            if (!cur) {
                done = true;
            } else {
                const std::size_t m_start = static_cast<std::size_t>(cur.to_view().data() - input.data());
                const std::size_t m_end = m_start + cur.size();
                pos = (m_end == m_start) ? m_end + 1 : m_end;
                done = false;
            }
        }
        [[nodiscard]] auto operator*() const noexcept -> const Result& { return cur; }
        auto operator++() noexcept -> Iterator& {
            advance();
            return *this;
        }
        auto operator++(int) noexcept -> void { advance(); }
        [[nodiscard]] auto operator==(const Iterator& o) const noexcept -> bool { return done == o.done; }
        [[nodiscard]] auto operator!=(const Iterator& o) const noexcept -> bool { return done != o.done; }
    };

    [[nodiscard]] auto begin() const noexcept -> Iterator {
        Iterator it{input, 0, {}, false};
        it.advance();
        return it;
    }
    [[nodiscard]] auto end() const noexcept -> Iterator { return {input, input.size() + 1, {}, true}; }
};

template <FixedString Pat> [[nodiscard]] inline auto search_all(std::string_view input) noexcept -> SearchRange<Pat> {
    return {input};
}

} // namespace sceptre
