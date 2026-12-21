#!/bin/bash
# Template end to end: stage this checkout as a framework, `revet new` an app, build it, serve it,
# and check routes over HTTP. Needs conan and the app's packages in the conan cache (exit 77 = skip).
#   tests/template/run.sh <repo root> <framework build dir> <scratch dir>
set -uo pipefail
SRC=$1 BUILD=$2 WORK=$3
command -v conan >/dev/null || { echo "conan not found"; exit 77; }
command -v curl >/dev/null || { echo "curl not found"; exit 77; }

rm -rf "$WORK" && mkdir -p "$WORK/fw"
for d in cmake cli src static template include vendor scripts CMakeLists.txt conanfile.txt VERSION; do
    [ -e "$SRC/$d" ] && cp -R "$SRC/$d" "$WORK/fw/"
done
cmake --install "$BUILD" --prefix "$WORK/fw/prebuilt" >/dev/null || exit 1
export REVET_FRAMEWORK="$WORK/fw"
REVET="$WORK/fw/prebuilt/bin/revet"
cd "$WORK" && "$REVET" new tapp >/dev/null || { echo "revet new failed"; exit 1; }
cd tapp && "$REVET" build >"$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; exit 1; }

PORT=$((20000 + RANDOM % 20000))
build/revet --port "$PORT" >"$WORK/server.log" 2>&1 &
SERVER=$!
trap 'kill $SERVER 2>/dev/null' EXIT
for _ in $(seq 50); do curl -s -o /dev/null "localhost:$PORT/" && break; sleep 0.1; done

fails=0
check() { # name want got
    if [ "$2" != "$3" ]; then echo "FAIL $1: want $2, got $3"; fails=$((fails + 1)); else echo "ok   $1"; fi
}
code() { curl -s -o /dev/null -w '%{http_code}' -b "$WORK/cj" -c "$WORK/cj" "$@"; }
TOKEN=$(curl -s -c "$WORK/cj" "localhost:$PORT/" | grep -o 'x-csrf-token&quot;:&quot;[0-9a-f]*' | sed 's/.*;//')
post() { code -X POST -H "x-csrf-token: $TOKEN" "localhost:$PORT$1"; }

# Route ids: std::stoi threw on "abc" (500) and read "1x" as 1, deleting user 1.
check "GET /users/abc is 404" 404 "$(code "localhost:$PORT/users/abc")"
check "GET /users/99999999999 is 404" 404 "$(code "localhost:$PORT/users/99999999999")"
check "POST /users/abc/delete is 404" 404 "$(post /users/abc/delete)"
check "POST /users/1x/delete is 404" 404 "$(post /users/1x/delete)"
check "user 1 survives /users/1x/delete" 200 "$(code "localhost:$PORT/users/1")"

# Nav: the active section came from the page title, so a user's page lit up Dashboard.
current() { curl -s -b "$WORK/cj" "localhost:$PORT$1" | grep -o '<a[^>]*aria-current="page"[^>]*>[^<]*' | sed 's/.*>//'; }
check "nav on /users/1" "Users" "$(current /users/1)"
check "nav on /users" "Users" "$(current /users)"
check "nav on /about" "About" "$(current /about)"
check "nav on /" "Dashboard" "$(current /)"
check "nav on /login lights nothing" "" "$(current /login)"
check "nav links are htmx-boosted (no full page loads)" 1 "$(curl -s "localhost:$PORT/" | grep -c '<nav[^>]*hx-boost="true"')"

# Search echoed the literal text "+ q +" instead of the query.
check "search shows the query" 1 "$(curl -s "localhost:$PORT/users/search?q=zzqx" | grep -c 'No users match “zzqx”')"

# Signed-out guards (web::states::require): pages redirect to sign-in, fragments answer 401.
check "GET /account/passkeys signed out redirects" 303 "$(code "localhost:$PORT/account/passkeys")"
check "GET /account/passkeys/list signed out is 401" 401 "$(code "localhost:$PORT/account/passkeys/list")"

# Known bug: the first render of the form has no field names, so what is typed is never sent.
# Once this fails, the bug is fixed: turn it into a check.
known_bug() { # name want got
    if [ "$2" = "$3" ]; then echo "FAIL $1: fixed, make it a check"; fails=$((fails + 1)); else echo "bug  $1: want $2, got $3"; fi
}
known_bug "new user form names its fields" 2 "$(curl -s "localhost:$PORT/users/new" | grep -oE 'name="(name|email)"' | wc -l | tr -d ' ')"

# The generated .gitignore keeps the app's database and build output out of git.
check "data/ is ignored" "data/app.db" "$(git check-ignore data/app.db)"
check "build/ is ignored" "build/revet" "$(git check-ignore build/revet)"

[ "$fails" -eq 0 ] || { echo "--- server log"; tail -20 "$WORK/server.log"; exit 1; }
