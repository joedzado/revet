#pragma once
// libcurl's process-wide setup, done once for every caller (HTTP client and mail).

#include <curl/curl.h>

namespace web::detail {

// False if curl_global_init failed; callers report that instead of using curl.
inline auto curl_ready() -> bool {
    static const bool ok = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    return ok;
}

} // namespace web::detail
