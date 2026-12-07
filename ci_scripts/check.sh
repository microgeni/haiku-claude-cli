#!/usr/bin/env bash
# Static analysis and security audit. Runs on Haiku, invoked from the
# project root.
#
# cppcheck is treated as a BEST-EFFORT gate. The Haiku cppcheck-2.21.1-1
# package is currently broken at the source: its bin/cppcheck is linked
# against libcli.so / libcppcheck-core.so / libsimplecpp.so, but those
# libraries are shipped by no package and exist nowhere on the system, so
# `cppcheck --version` fails with a runtime-loader error. That is an
# upstream HaikuPorts packaging bug, not a defect in this codebase.
#
# We verify cppcheck actually runs; if it cannot (even after a reinstall
# attempt) `make lint` falls back to clang-tidy, which is packaged and
# works. Analysis is therefore always performed, never skipped.
# flawfinder is optional and skipped when absent.

set -euo pipefail

# Return 0 only if cppcheck exists AND actually executes (a corrupt
# package fails here with a runtime-loader error and a non-zero exit).
cppcheck_works() {
    command -v cppcheck >/dev/null 2>&1 || return 1
    cppcheck --version >/dev/null 2>&1 || return 1
    return 0
}

echo "=== ensure a working cppcheck ==="
if ! cppcheck_works; then
    echo "cppcheck missing or broken — attempting install..."
    pkgman install -y cppcheck || true
fi

# If still broken, try one clean reinstall in case it is a corrupt
# activation rather than the known upstream packaging bug.
if ! cppcheck_works && command -v cppcheck >/dev/null 2>&1; then
    echo "cppcheck present but not runnable — attempting repair..."
    pkgman refresh               || true
    pkgman uninstall -y cppcheck || true
    pkgman install   -y cppcheck || true
fi

if ! cppcheck_works; then
    echo "cppcheck is unusable here (missing libcli.so / libcppcheck-core.so —"
    echo "an upstream HaikuPorts packaging bug, not a code defect)."
    echo "Falling back to clang-tidy, which covers the checks worth gating on."
    # `make lint` does the same probe and dispatches to lint-tidy, so this
    # is now a real gate rather than a skip. Static analysis was silently
    # absent on every machine with the broken package until this changed.
    make lint
    if command -v flawfinder >/dev/null 2>&1; then
        echo "=== flawfinder: security audit ==="
        make security
    fi
    exit $?
fi

echo "=== cppcheck version ==="
cppcheck --version

echo "=== make check (lint + security) ==="
if command -v flawfinder >/dev/null 2>&1; then
    make check
else
    echo "flawfinder not found — running cppcheck only"
    make lint
fi
