// Auto-generated — do not edit
#pragma once
#include <revet/db.hpp>

namespace paths {
    constexpr auto public_dir = "app/public";
} // namespace paths

namespace resources {
namespace _pools {

inline db::sqlite::UserPools& _user_pools_notes() {
    static db::sqlite::UserPools p{db::sqlite::UserPoolOptions{
        .base_path = "app/data/notes.db",
        .pool_size = 2,
        .max_open_pools = 16,
        .owner = "env:APP_OWNER",
    }};
    return p;
}

inline db::sqlite::UserPools& _user_pools_scratch() {
    static db::sqlite::UserPools p{db::sqlite::UserPoolOptions{
        .base_path = "app/data/scratch.db",
        .pool_size = 3,
        .max_open_pools = 32,
        .owner = "",
    }};
    return p;
}

inline db::sqlite::Pool& _pool_shared() {
    static db::sqlite::Pool p{"app/data/shared.db", 8};
    return p;
}

} // namespace _pools

inline db::sqlite::UserPools& notes_pools() { return _pools::_user_pools_notes(); }
template<typename Fn>
inline void notes_init(Fn&& fn) { _pools::_user_pools_notes().set_init(std::forward<Fn>(fn)); }
template<typename Intent = db::Read>
inline db::sqlite::Handle<Intent> notes_for(std::string_view user) { return _pools::_user_pools_notes().template handle_for<Intent>(user); }
template<typename Intent = db::Read>
inline db::sqlite::Handle<Intent> notes() { return _pools::_user_pools_notes().template current<Intent>(); }
inline db::sqlite::UserPools& scratch_pools() { return _pools::_user_pools_scratch(); }
template<typename Fn>
inline void scratch_init(Fn&& fn) { _pools::_user_pools_scratch().set_init(std::forward<Fn>(fn)); }
template<typename Intent = db::Read>
inline db::sqlite::Handle<Intent> scratch_for(std::string_view user) { return _pools::_user_pools_scratch().template handle_for<Intent>(user); }
template<typename Intent = db::Read>
inline db::sqlite::Handle<Intent> scratch() { return _pools::_user_pools_scratch().template current<Intent>(); }
template<typename Intent = db::Read>
inline db::sqlite::Handle<Intent> shared() { return db::sqlite::Handle<Intent>{_pools::_pool_shared()}; }

inline db::sqlite::UserPools& db_pools() { return notes_pools(); }
template<typename Fn>
inline void db_init(Fn&& fn) { notes_init(std::forward<Fn>(fn)); }
template<typename Intent = db::Read>
inline db::sqlite::Handle<Intent> db_for(std::string_view user) { return notes_for<Intent>(user); }
template<typename Intent = db::Read>
inline db::sqlite::Handle<Intent> db() { return notes<Intent>(); }

} // namespace resources
