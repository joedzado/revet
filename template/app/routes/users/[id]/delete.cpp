#include "resources.hpp"

#include "queries.hpp"

#include <revet/log.hpp>
#include <revet/web.hpp>

#include "json_models.hpp"

namespace {
const log::TuTag LOG(log::tags::ROUTES);

// revet keeps req alive until the handler finishes.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-reference-coroutine-parameters)
auto render_post(const web::Request& req) -> web::Task<web::Response> {
    // as<int> rejects "abc", "1x" and out-of-range ids; std::stoi threw on the first and read "1x" as 1.
    const auto iid = req.params.as<int>("id");
    if (!iid) {
        co_return web::not_found(req);
    }
    auto db = resources::users_db<db::Write>();

    const auto rows = co_await queries::users::find_by_id(db, {.id = *iid});
    if (rows.empty()) {
        co_return web::redirect(urls::users).flash(Toast{.message = "User not found.", .kind = "error"});
    }

    co_await queries::users::delete_by_id(db, {.id = *iid});
    log::info("Deleted user id={}", *iid);

    co_return web::redirect(urls::users).flash(Toast{.message = "User deleted.", .kind = "success"});
}
} // namespace
