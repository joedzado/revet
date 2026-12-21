#!/bin/bash
# The generated urls:: helpers compile and give the right address. Exits 1 and prints "BUG:" when not.
#   route_names.sh <codegen tool> <framework> <scratch dir> <c++ compiler> hyphen|keyword
set -u
TOOL=$1 FRAMEWORK=$2 WORK=$3 CXX=$4 CASE=$5
rm -rf "$WORK" && mkdir -p "$WORK/app/routes/users"
printf 'name = "x"\n' >"$WORK/revet.toml"
route() { printf '#include <revet/web.hpp>\nnamespace { auto render_get(const web::Request&) -> web::Response { return {}; } }\n' >"$WORK/app/routes/$1"; }
case $CASE in
hyphen) route 'users/[user-id].cpp' ;;
keyword) route register.cpp ;;
esac
if ! "$TOOL" gen_routes "$WORK" "$FRAMEWORK" >"$WORK/log" 2>&1; then
    cat "$WORK/log"
    [ "$CASE" = keyword ] && { echo "refused with a message"; exit 0; }
    exit 2
fi
{
    printf '#include <cstdio>\n#include <format>\n#include <string>\n#include <string_view>\n'
    printf 'namespace sanitize { inline std::string url_encode(std::string_view s) { return std::string(s); } }\n'
    sed -n '/^namespace urls {/,/^}/p' "$WORK/build/generated/routes.hpp"
    if [ "$CASE" = hyphen ]; then
        name=$(sed -n 's/.*auto \(users_[a-z_]*\)(.*/\1/p' "$WORK/build/generated/routes.hpp" | head -1)
        printf 'int main() { std::puts(urls::%s("42").c_str()); }\n' "$name"
    else
        printf 'int main() {}\n'
    fi
} >"$WORK/urls.cpp"
grep -A3 '^namespace urls' "$WORK/urls.cpp"
"$CXX" -std=c++23 "$WORK/urls.cpp" -o "$WORK/urls" 2>"$WORK/cc.log" || { grep error: "$WORK/cc.log" | head -3; [ "$CASE" = keyword ] && echo "BUG: the generated code does not compile"; exit 1; }
[ "$CASE" = hyphen ] || exit 0
got=$("$WORK/urls")
[ "$got" = /users/42 ] || { echo "BUG: the address for user 42 is $got"; exit 1; }
