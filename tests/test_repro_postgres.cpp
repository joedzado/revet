// db::postgres bugs, one test each, written before the fix (see test_repro_server.cpp).
// No server is needed: this file defines the libpq functions the header calls. They follow the transaction rules
// in the PostgreSQL manual: an error aborts the transaction; COMMIT of an aborted one rolls back and still
// succeeds, with the tag ROLLBACK; BEGIN inside a transaction only warns.
#include <catch2/catch_test_macros.hpp>
#include <optional>
#include <revet/db/postgres.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

// The table is one integer primary key.
struct pg_conn {
    std::set<std::string> rows;
    std::set<std::string> before; // rows when the transaction began
    PGTransactionStatusType tx = PQTRANS_IDLE;
    std::optional<std::string> param; // the last statement's first argument, as the server would read it
};
struct pg_result {
    ExecStatusType status = PGRES_COMMAND_OK;
    std::string message;
    std::string tag;
};

namespace {
auto server() -> pg_conn& {
    static pg_conn state;
    return state;
}

auto execute(pg_conn& c, std::string_view sql) -> pg_result* {
    constexpr std::string_view k_insert = "INSERT ";
    if (sql == "BEGIN") {
        if (c.tx == PQTRANS_IDLE) {
            c.before = c.rows;
            c.tx = PQTRANS_INTRANS;
        }
        return new pg_result{.message = {}, .tag = "BEGIN"};
    }
    if (sql == "COMMIT" || sql == "ROLLBACK") {
        const bool keep = sql == "COMMIT" && c.tx != PQTRANS_INERROR;
        if (!keep && c.tx != PQTRANS_IDLE) {
            c.rows = c.before;
        }
        c.tx = PQTRANS_IDLE;
        return new pg_result{.message = {}, .tag = keep ? "COMMIT" : "ROLLBACK"};
    }
    if (c.tx == PQTRANS_INERROR) {
        return new pg_result{.status = PGRES_FATAL_ERROR, .message = "current transaction is aborted", .tag = {}};
    }
    if (sql.starts_with(k_insert) && !c.rows.emplace(sql.substr(k_insert.size())).second) {
        c.tx = c.tx == PQTRANS_INTRANS ? PQTRANS_INERROR : c.tx;
        return new pg_result{.status = PGRES_FATAL_ERROR, .message = "duplicate key", .tag = {}};
    }
    return new pg_result{};
}

auto with_param(pg_conn* c, int n, const char* const* values, const int* lengths, const int* formats) -> pg_result* {
    c->param.reset();
    if (n > 0 && values[0] != nullptr) {
        // Text values end at their first NUL and their length is ignored; binary ones carry a length.
        const bool binary = formats != nullptr && formats[0] == 1;
        c->param = binary ? std::string(values[0], static_cast<std::size_t>(lengths[0])) : std::string(values[0]);
    }
    return new pg_result{};
}
} // namespace

extern "C" {
PGconn* PQconnectdb(const char* /*conninfo*/) {
    server() = {};
    return &server();
}
void PQfinish(PGconn* /*conn*/) {}
void PQreset(PGconn* /*conn*/) {}
ConnStatusType PQstatus(const PGconn* /*conn*/) {
    return CONNECTION_OK;
}
PGTransactionStatusType PQtransactionStatus(const PGconn* conn) {
    return conn->tx;
}
char* PQerrorMessage(const PGconn* /*conn*/) {
    static char none = '\0';
    return &none;
}
PGresult* PQexec(PGconn* conn, const char* query) {
    return execute(*conn, query);
}
PGresult* PQprepare(PGconn* /*conn*/, const char* /*name*/, const char* /*query*/, int /*n*/, const Oid* /*types*/) {
    return new pg_result{};
}
PGresult* PQexecPrepared(PGconn* conn, const char* /*name*/, int n, const char* const* values, const int* lengths,
                         const int* formats, int /*result_format*/) {
    return with_param(conn, n, values, lengths, formats);
}
PGresult* PQexecParams(PGconn* conn, const char* /*command*/, int n, const Oid* /*types*/, const char* const* values,
                       const int* lengths, const int* formats, int /*result_format*/) {
    return with_param(conn, n, values, lengths, formats);
}
ExecStatusType PQresultStatus(const PGresult* res) {
    return res->status;
}
char* PQresultErrorMessage(const PGresult* res) {
    return const_cast<char*>(res->message.c_str());
}
char* PQresultErrorField(const PGresult* /*res*/, int /*field*/) {
    return nullptr;
}
char* PQcmdStatus(PGresult* res) {
    return res->tag.data();
}
void PQclear(PGresult* res) {
    delete res;
}
}

using db::Write;
using db::postgres::Handle;
using db::postgres::Pool;
using db::postgres::Transaction;

TEST_CASE("postgres: commit() reports a transaction the server rolled back", "[repro]") {
    Pool pool("postgres://stand-in", 1);
    Handle<Write> h(pool);
    Transaction tx(h);
    h.exec("INSERT 1");
    REQUIRE_THROWS(h.exec("INSERT 1")); // the caller handles this and carries on
    bool reported = false;
    try {
        tx.commit();
    } catch (const std::exception&) {
        reported = true;
    }
    REQUIRE(server().rows.empty());
    CHECK(reported);
}

TEST_CASE("postgres: an inner transaction does not commit the outer one", "[repro]") {
    Pool pool("postgres://stand-in", 1);
    Handle<Write> h(pool);
    try {
        const Transaction outer(h);
        h.exec("INSERT 1");
        {
            Handle<Write> helper(pool); // same request, so the same connection
            Transaction inner(helper);
            helper.exec("INSERT 2");
            inner.commit();
        }
        throw std::runtime_error("the outer work failed");
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): outer rolled back on the way here
    }
    CHECK_FALSE(server().rows.contains("1"));
}

TEST_CASE("postgres: text after a NUL byte is not dropped from a parameter", "[repro]") {
    Pool pool("postgres://stand-in", 1);
    Handle<Write> h(pool);
    try {
        h.exec("UPDATE users SET name = ?", std::string("admin\0x", 7));
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): refusing the value is correct too
    }
    CHECK(server().param != "admin");
}

TEST_CASE("postgres: work in a transaction and a nested one is stored when both commit", "[repro]") {
    Pool pool("postgres://stand-in", 1);
    Handle<Write> h(pool);
    Transaction outer(h);
    h.exec("INSERT 1");
    {
        Transaction inner(h);
        h.exec("INSERT 2");
        inner.commit();
    }
    outer.commit();
    CHECK(server().rows == std::set<std::string>{"1", "2"});
}
