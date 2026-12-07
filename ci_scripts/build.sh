#!/usr/bin/env bash
# Build the CLI. Runs on Haiku, invoked from the project root.

set -euo pipefail

echo "=== gcc ==="
gcc --version | head -1

echo "=== ensure build dependencies ==="
install_if_missing() {
    local pkg="$1"
    local pc="$2"
    if ! pkg-config --exists "$pc" 2>/dev/null; then
        echo "  $pc headers missing, installing $pkg..."
        pkgman install -y "$pkg"
    else
        echo "  $pc already present."
    fi
}
install_if_missing libedit_devel       libedit
install_if_missing curl_devel          libcurl
install_if_missing openssl3_devel      openssl
install_if_missing nlohmann_json       nlohmann_json
install_if_missing yaml_cpp0.8_devel   yaml-cpp

# Tools the test step shells out to. Not pkg-config libraries, so they are
# probed by command name. jq is a hard dependency of
# tests/session_state_test.sh, which asserts on history.json structure:
# without it that file died at "jq: command not found" (exit 127) and took
# the whole suite with it under set -e. This went unnoticed because the
# Test step never ran in CI until the lint gate was fixed, and because a
# developer box tends to have jq already.
install_cmd_if_missing() {
    local pkg="$1"
    local cmd="$2"
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "  $cmd missing, installing $pkg..."
        pkgman install -y "$pkg"
    else
        echo "  $cmd already present."
    fi
}
install_cmd_if_missing jq jq

echo "=== make clean ==="
make clean || true

echo "=== make ==="
make -j$(nproc)

echo "=== artifact ==="
ls -la build/claude
file build/claude 2>/dev/null || true

# The GUI is Haiku-only and was previously never built in CI, so breakage
# in the ~20k lines under the gui_* objects reached users unnoticed. Build
# it here too; tests/gui_resources_test.sh then has something to check.
echo "=== make gui ==="
make gui -j$(nproc)

echo "=== gui artifact ==="
ls -la build/Claude
listres build/Claude 2>/dev/null || true
