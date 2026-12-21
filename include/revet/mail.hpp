#pragma once

// Outgoing mail over SMTP. Small on purpose: one message, plain text plus HTML, sent from a background
// thread so a slow mail server never holds up a request.
//
//   REVET_SMTP_URL    smtps://smtp.example.com:465 (TLS from the start) or smtp://smtp.example.com:587 (STARTTLS)
//   REVET_SMTP_USER   login, if the server wants one
//   REVET_SMTP_PASS
//   REVET_MAIL_FROM   "My App <login@example.com>" or a bare address
//   REVET_SMTP_CA_FILE  optional CA bundle for a relay whose certificate is not publicly trusted
//
//   web::mail::outbox().enqueue({.to = "ann@example.com", .subject = "Hello", .text = "Hi", .html = "<p>Hi</p>"});
//
// A message that fails is retried a few times with a growing pause, then dropped with a log line that names
// only the recipient's domain. Plain `smtp://` without TLS is refused unless the server is on this machine
// or REVET_SMTP_ALLOW_PLAINTEXT=1, because the login would cross the network in the clear.

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <expected>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <sodium.h>
#include <string>
#include <string_view>
#include <thread>

#include "crypto.hpp"
#include "log.hpp"

namespace web::mail {

struct Message {
    std::string to;      // one bare address, already validated by the caller or rejected here
    std::string subject; // single line
    std::string text;
    std::string html; // optional
};

struct Config {
    std::string smtp_url;
    std::string username;
    std::string password;
    std::string from;
    bool allow_plaintext = false;
    std::string ca_file; // REVET_SMTP_CA_FILE: trust this CA bundle for the server's certificate (a private relay)
    long timeout_seconds = 20;
};

// Mail may go out without TLS only to a server on this machine, or when the operator says so. The host is
// compared whole: "smtp://localhost.evil.example.com" is not this machine.
[[nodiscard]] inline auto plaintext_allowed(const Config& c) -> bool {
    if (c.allow_plaintext) {
        return true;
    }
    std::string_view u = c.smtp_url;
    if (!u.starts_with("smtp://")) {
        return false;
    }
    u.remove_prefix(7);
    const auto authority = u.substr(0, u.find_first_of("/?#"));
    const auto at = authority.rfind('@');
    const auto hostport = at == std::string_view::npos ? authority : authority.substr(at + 1);
    if (hostport.starts_with('[')) { // [::1]:25
        const auto close = hostport.find(']');
        if (close == std::string_view::npos || hostport.substr(0, close + 1) != "[::1]") {
            return false;
        }
        return close + 1 == hostport.size() || hostport.at(close + 1) == ':';
    }
    const auto host = hostport.substr(0, hostport.find(':'));
    return host == "localhost" || host == "127.0.0.1";
}

inline auto config() -> Config& {
    static Config c = [] -> Config {
        Config cfg;
        const auto env = [](const char* name) -> std::string {
            const char* v = std::getenv(name);
            return v != nullptr ? std::string(v) : std::string();
        };
        cfg.smtp_url = env("REVET_SMTP_URL");
        cfg.username = env("REVET_SMTP_USER");
        cfg.password = env("REVET_SMTP_PASS");
        cfg.from = env("REVET_MAIL_FROM");
        cfg.allow_plaintext = env("REVET_SMTP_ALLOW_PLAINTEXT") == "1";
        cfg.ca_file = env("REVET_SMTP_CA_FILE");
        return cfg;
    }();
    return c;
}

// ── addresses ────────────────────────────────────────────────────────────────

// A plain ASCII address: dot-atom local part, dotted domain, no quotes, comments, display names or IP
// literals. Narrower than the RFC on purpose: everything it accepts is safe to put in a header and an SMTP
// command, and everything real people use passes.
[[nodiscard]] inline auto valid_address(std::string_view a) -> bool {
    if (a.empty() || a.size() > 254) {
        return false;
    }
    const auto at = a.rfind('@');
    if (at == std::string_view::npos || at == 0 || at == a.size() - 1) {
        return false;
    }
    const auto local = a.substr(0, at);
    const auto domain = a.substr(at + 1);
    if (local.size() > 64 || domain.size() > 253) {
        return false;
    }
    constexpr std::string_view atext = "!#$%&'*+-/=?^_`{|}~";
    const auto alnum = [](char c) -> bool {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };
    if (local.front() == '.' || local.back() == '.' || local.contains("..")) {
        return false;
    }
    if (!std::ranges::all_of(local, [&](char c) -> bool { return alnum(c) || c == '.' || atext.contains(c); })) {
        return false;
    }
    if (std::ranges::count(a, '@') != 1) {
        return false;
    }
    if (!domain.contains('.')) {
        return false;
    }
    std::size_t start = 0;
    while (start <= domain.size()) {
        const auto dot = domain.find('.', start);
        const auto label = domain.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
            return false;
        }
        if (!std::ranges::all_of(label, [&](char c) -> bool { return alnum(c) || c == '-'; })) {
            return false;
        }
        if (dot == std::string_view::npos) {
            break;
        }
        start = dot + 1;
    }
    const auto tld = domain.substr(domain.rfind('.') + 1);
    return tld.size() >= 2 && !std::ranges::all_of(tld, [](char c) -> bool { return c >= '0' && c <= '9'; });
}

// What a person typed, made comparable: surrounding spaces dropped, lower case, and valid or nothing.
[[nodiscard]] inline auto normalize_address(std::string_view raw) -> std::optional<std::string> {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
        raw.remove_suffix(1);
    }
    std::string out(raw);
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    if (!valid_address(out)) {
        return std::nullopt;
    }
    return out;
}

// "My App <login@example.com>" or "login@example.com" -> "login@example.com"
[[nodiscard]] inline auto envelope_address(std::string_view from) -> std::optional<std::string> {
    const auto lt = from.rfind('<');
    const auto gt = from.rfind('>');
    if (lt != std::string_view::npos && gt != std::string_view::npos && gt > lt) {
        from = from.substr(lt + 1, gt - lt - 1);
    }
    return normalize_address(from);
}

// ── message ──────────────────────────────────────────────────────────────────

namespace detail {

inline auto base64(std::string_view bytes) -> std::string {
    std::string out(sodium_base64_ENCODED_LEN(bytes.size(), sodium_base64_VARIANT_ORIGINAL), '\0');
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libsodium takes unsigned char*
    sodium_bin2base64(out.data(), out.size(), reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(),
                      sodium_base64_VARIANT_ORIGINAL);
    out.resize(out.find('\0'));
    return out;
}

// RFC 2047 keeps an encoded word to 75 characters and "Subject: " counts toward the first line, so a
// long subject becomes several words joined by CRLF plus one space, cut only at UTF-8 boundaries.
inline auto encoded_subject(std::string_view subject) -> std::string {
    std::string out;
    std::size_t i = 0;
    while (i < subject.size()) {
        std::size_t cut = std::min(i + (out.empty() ? 39U : 45U), subject.size());
        // Never split a UTF-8 character between words; keep at least one byte so invalid UTF-8 still ends.
        while (cut > i + 1 && cut < subject.size() &&
               (static_cast<unsigned char>(subject[cut]) & 0xC0U) == 0x80U) {
            --cut;
        }
        out += out.empty() ? "" : "\r\n ";
        out += "=?UTF-8?B?" + base64(subject.substr(i, cut - i)) + "?=";
        i = cut;
    }
    return out;
}

inline auto wrapped_base64(std::string_view bytes) -> std::string {
    const auto b = base64(bytes);
    std::string out;
    for (std::size_t i = 0; i < b.size(); i += 76) {
        out += b.substr(i, 76);
        out += "\r\n";
    }
    return out;
}

inline auto has_line_break(std::string_view s) -> bool {
    return s.find_first_of("\r\n\0", 0, 3) != std::string_view::npos;
}

inline auto http_date(std::chrono::system_clock::time_point tp) -> std::string {
    static constexpr std::array<std::string_view, 7> days = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr std::array<std::string_view, 12> months = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const auto t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
    gmtime_r(&t, &tm);
    return std::format("{}, {:02} {} {:04} {:02}:{:02}:{:02} +0000", days.at(static_cast<std::size_t>(tm.tm_wday)),
                       tm.tm_mday, months.at(static_cast<std::size_t>(tm.tm_mon)), tm.tm_year + 1900, tm.tm_hour,
                       tm.tm_min, tm.tm_sec);
}

} // namespace detail

// The full RFC 5322 message, CRLF line ends, both bodies base64 so nothing in them can be mistaken for
// protocol (dots, long lines, 8-bit text). Error text when something would put a line break into a header.
[[nodiscard]] inline auto build_mime(const Config& cfg, const Message& m,
                                     std::chrono::system_clock::time_point when = std::chrono::system_clock::now())
    -> std::expected<std::string, std::string> {
    const auto sender = envelope_address(cfg.from);
    if (!sender) {
        return std::unexpected("REVET_MAIL_FROM is not a valid address");
    }
    if (!valid_address(m.to)) {
        return std::unexpected("recipient is not a valid address");
    }
    if (detail::has_line_break(cfg.from) || detail::has_line_break(m.subject)) {
        return std::unexpected("line break in a header");
    }
    if (m.subject.empty() || m.subject.size() > 200) {
        return std::unexpected("subject must be 1 to 200 characters");
    }
    if (sodium_init() < 0) {
        return std::unexpected("libsodium failed to initialise");
    }

    const bool ascii = std::ranges::all_of(m.subject, [](char c) -> bool {
        return static_cast<unsigned char>(c) < 0x80 && static_cast<unsigned char>(c) >= 0x20;
    });
    const auto subject = ascii ? m.subject : detail::encoded_subject(m.subject);
    const auto domain = sender->substr(sender->rfind('@') + 1);
    const auto boundary = "revet-" + web::crypto::random_hex(12);

    std::string out;
    out += "From: " + cfg.from + "\r\n";
    out += "To: " + m.to + "\r\n";
    out += "Subject: " + subject + "\r\n";
    out += "Date: " + detail::http_date(when) + "\r\n";
    out += "Message-ID: <" + web::crypto::random_hex(12) + "@" + domain + ">\r\n";
    out += "MIME-Version: 1.0\r\n";
    if (m.html.empty()) {
        out += "Content-Type: text/plain; charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n";
        out += detail::wrapped_base64(m.text);
    } else {
        out += "Content-Type: multipart/alternative; boundary=\"" + boundary + "\"\r\n\r\n";
        out += "--" + boundary +
               "\r\nContent-Type: text/plain; charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n" +
               detail::wrapped_base64(m.text);
        out += "--" + boundary +
               "\r\nContent-Type: text/html; charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n" +
               detail::wrapped_base64(m.html);
        out += "--" + boundary + "--\r\n";
    }
    return out;
}

// Which TLS library this build of libcurl uses, e.g. "OpenSSL/3.3.2" or "SecureTransport". REVET_SMTP_CA_FILE only
// works with the OpenSSL family; with SecureTransport (the macOS default) trust the CA in the system keychain instead.
[[nodiscard]] auto tls_backend() -> std::string;

// One SMTP delivery through libcurl (src/mail.cpp). False and an explanation on failure.
[[nodiscard]] auto send_smtp(const Config& cfg, const Message& m, std::string& error) -> bool;

// ── background delivery ──────────────────────────────────────────────────────

using Transport = std::function<bool(const Message&, std::string& error)>;

class Outbox {
public:
    // `pause` is the wait before the first retry; it quadruples each time.
    explicit Outbox(Transport transport = nullptr, int attempts = 4,
                    std::chrono::milliseconds pause = std::chrono::seconds(2))
        : transport_(transport ? std::move(transport) : Transport([](const Message& m, std::string& e) -> bool {
              return send_smtp(config(), m, e);
          })),
          attempts_(attempts), pause_(pause) {}

    ~Outbox() {
        {
            const std::scoped_lock lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }
    Outbox(const Outbox&) = delete;
    auto operator=(const Outbox&) -> Outbox& = delete;
    Outbox(Outbox&&) = delete;
    auto operator=(Outbox&&) -> Outbox& = delete;

    static constexpr std::size_t k_max_queue = 1000;

    void enqueue(Message m) {
        {
            const std::scoped_lock lock(mu_);
            if (queue_.size() >= k_max_queue) {
                log::error("mail outbox full ({} queued), dropping message", queue_.size());
                return;
            }
            if (!worker_.joinable()) {
                worker_ = std::thread([this] -> void { run(); });
            }
            queue_.push_back({.message = std::move(m), .attempts = 0, .due = Clock::now()});
        }
        cv_.notify_all();
    }

    // Waits until everything queued has been delivered or given up on. For tests and clean shutdown.
    void drain() {
        std::unique_lock lock(mu_);
        idle_cv_.wait(lock, [this] -> bool { return queue_.empty() && !busy_; });
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Item {
        Message message;
        int attempts;
        Clock::time_point due; // a failed message waits here; others are sent meanwhile
    };

    // The wait before retry number `attempts`: pause_, then x4 each time, capped at 10 minutes.
    [[nodiscard]] auto backoff(int attempts) const -> std::chrono::milliseconds {
        static constexpr std::chrono::milliseconds k_max_backoff = std::chrono::minutes(10);
        auto wait = std::max(pause_, std::chrono::milliseconds{0});
        for (int i = 1; i < attempts; ++i) {
            if (wait >= k_max_backoff / 4) {
                return k_max_backoff;
            }
            wait *= 4;
        }
        return wait;
    }

    // Sends the earliest-due message whenever one is due. A message waiting to retry stays in the
    // queue, so it never holds up mail behind it. On stop, what is due is still sent; retries not
    // yet due are dropped, with a log line.
    void run() {
        std::unique_lock lock(mu_);
        while (true) {
            const auto next = std::ranges::min_element(queue_, {}, &Item::due); // first of equals: FIFO
            const bool due = next != queue_.end() && next->due <= Clock::now();
            if (!due) {
                if (stop_) {
                    if (!queue_.empty()) {
                        log::warn("mail outbox stopping: {} message(s) waiting to retry are dropped", queue_.size());
                    }
                    return;
                }
                if (next == queue_.end()) {
                    cv_.wait(lock);
                } else {
                    cv_.wait_until(lock, next->due);
                }
                continue;
            }
            auto item = std::move(*next);
            queue_.erase(next);
            busy_ = true;
            lock.unlock();

            std::string error;
            bool ok = false;
            try {
                ok = transport_(item.message, error);
            } catch (const std::exception& e) {
                error = e.what();
            }
            ++item.attempts;

            lock.lock();
            busy_ = false;
            if (!ok) {
                const auto at = item.message.to.rfind('@');
                const std::string_view domain =
                    at == std::string::npos ? std::string_view("?") : std::string_view(item.message.to).substr(at + 1);
                if (item.attempts < attempts_) {
                    log::warn("mail to @{} failed ({}), will retry", domain, error);
                    item.due = Clock::now() + backoff(item.attempts);
                    queue_.push_back(std::move(item));
                } else {
                    log::error("mail to @{} given up after {} attempts: {}", domain, item.attempts, error);
                }
            }
            idle_cv_.notify_all();
        }
    }

    Transport transport_;
    int attempts_;
    std::chrono::milliseconds pause_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::deque<Item> queue_;
    std::thread worker_;
    bool stop_ = false;
    bool busy_ = false;
};

// The process-wide outbox that apps use.
inline auto outbox() -> Outbox& {
    static Outbox box;
    return box;
}

} // namespace web::mail
