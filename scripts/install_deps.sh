#!/bin/bash
# Install revet dependencies. Auto-detects OS.

set -euo pipefail

OS=$(uname -s)

info() { printf "\033[36m%s\033[0m\n" "$*"; }
ok() { printf "\033[32m✔ %s\033[0m\n" "$*"; }
err() { printf "\033[31m✗ %s\033[0m\n" "$*" >&2; exit 1; }
warn() { printf "\033[33m⚠ %s\033[0m\n" "$*" >&2; }

install_conan() {
  if command -v conan >/dev/null 2>&1; then
    return 0
  fi
  info "Installing Conan via pip3..."
  if pip3 install --user conan; then
    return 0
  fi
  err "pip3 install conan failed (on PEP 668 systems like Debian 12+/Ubuntu 23.04+, install with: pipx install conan, or pip3 install --break-system-packages --user conan)"
}

case "$OS" in
  Darwin)
    info "macOS detected"

    # Check if Homebrew installed
    if ! command -v brew &> /dev/null; then
      err "Homebrew not found. Install from https://brew.sh"
    fi

    info "Installing critical dependencies..."
    brew install cmake conan || err "Failed to install cmake and conan via Homebrew"

    # Check for Xcode CLI tools
    if ! xcode-select -p &>/dev/null; then
      info "Installing Xcode Command Line Tools..."
      xcode-select --install || warn "Please install Xcode CLI tools manually"
    fi

    if ! command -v clang++ &> /dev/null; then
      err "clang++ not found. Install Xcode CLI tools with: xcode-select --install"
    fi

    info "Installing optional dependencies..."
    brew install ninja sqlite ccache samply lldb clang-tools || warn "Some optional dependencies could not be installed"

    info "Initializing Conan profile..."
    conan profile path default >/dev/null 2>&1 || conan profile detect || warn "conan profile detect failed"

    ok "Dependencies installed"
    ;;

  Linux)
    info "Linux detected"

    if command -v apt-get &> /dev/null; then
      info "Debian/Ubuntu detected"
      sudo apt-get update
      sudo apt-get install -y cmake python3 build-essential python3-pip
      install_conan
      info "Installing optional dependencies..."
      sudo apt-get install -y ninja-build sqlite3 libsqlite3-dev ccache clang-tools lldb || warn "Some optional dependencies could not be installed"

    elif command -v dnf &> /dev/null; then
      info "Fedora/RHEL detected"
      sudo dnf install -y cmake python3 gcc-c++ python3-pip
      install_conan
      info "Installing optional dependencies..."
      sudo dnf install -y ninja-build sqlite sqlite-devel ccache clang-tools-extra lldb || warn "Some optional dependencies could not be installed"

    elif command -v pacman &> /dev/null; then
      info "Arch Linux detected"
      sudo pacman -S --noconfirm cmake python base-devel python-pip
      install_conan
      info "Installing optional dependencies..."
      sudo pacman -S --noconfirm ninja sqlite ccache clang lldb || warn "Some optional dependencies could not be installed"

    else
      warn "Unsupported package manager. Install manually:"
      echo "  - cmake 3.20+"
      echo "  - C++ compiler with C++23 support"
      echo "  - conan (pip3 install conan or pipx install conan)"
      echo "  - Optional: ninja, sqlite3, ccache, clang-tidy, lldb"
      exit 1
    fi

    if ! command -v conan >/dev/null 2>&1; then
      warn "conan was installed but is not on PATH (add ~/.local/bin to PATH)"
    else
      info "Initializing Conan profile..."
      conan profile path default >/dev/null 2>&1 || conan profile detect || warn "conan profile detect failed"
    fi

    ok "Dependencies installed"
    ;;

  *)
    err "Unsupported OS: $OS"
    ;;
esac
