#!/bin/bash
# Updates ~/.revet/src from GitHub and rebuilds/installs ~/.revet/current.
#   ~/.revet/update.sh [--force] [--ref <branch|tag>]
set -euo pipefail

REPO="${REVET_REPO:-https://github.com/joedzado/revet.git}"
REVET_HOME="$HOME/.revet"
SRC_DIR="$REVET_HOME/src"
PREFIX="$REVET_HOME/current"
REF="main"
FORCE=0

info() { printf "\033[36m%s\033[0m\n" "$*"; }
ok()   { printf "\033[32m✔ %s\033[0m\n" "$*"; }
err()  { printf "\033[31m✗ %s\033[0m\n" "$*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        -f|--force)
            FORCE=1
            shift
            ;;
        --ref)
            [ $# -ge 2 ] || err "--ref requires a branch or tag name"
            REF="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: ~/.revet/update.sh [--force] [--ref <branch|tag>]"
            exit 0
            ;;
        *)
            err "Unknown option: $1"
            ;;
    esac
done

command -v git >/dev/null 2>&1 || err "git is required."

mkdir -p "$REVET_HOME"

if [ -d "$SRC_DIR/.git" ]; then
    if [ -n "$(git -C "$SRC_DIR" status --porcelain)" ]; then
        err "$SRC_DIR has uncommitted changes. Commit, stash, or remove them before updating."
    fi
    info "Fetching revet ($REF)..."
    git -C "$SRC_DIR" fetch --depth 1 origin "$REF"
    git -C "$SRC_DIR" checkout -q FETCH_HEAD
else
    info "Cloning revet ($REF)..."
    git clone --depth 1 --branch "$REF" "$REPO" "$SRC_DIR"
fi

TARGET_SHA="$(git -C "$SRC_DIR" rev-parse HEAD)"
INSTALLED_SHA=""
if [ -f "$PREFIX/.commit" ]; then
    INSTALLED_SHA="$(cat "$PREFIX/.commit")"
fi

if [ "$FORCE" -eq 0 ] && [ -x "$PREFIX/revet" ] && [ -n "$INSTALLED_SHA" ] && [ "$INSTALLED_SHA" = "$TARGET_SHA" ]; then
    ok "revet $(cat "$SRC_DIR/VERSION") (${TARGET_SHA:0:7}) is already up to date."
    exit 0
fi

exec bash "$SRC_DIR/scripts/install_local.sh"
