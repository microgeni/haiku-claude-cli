#!/bin/sh
# GUI application resources test — Haiku only.
#
# Regression guard for the bug where assets/claude-gui.rdef existed and
# documented itself as being compiled by "rc + xres in the Makefile", but
# nothing in the Makefile ever referenced it. The app therefore shipped with
# its signature, flags and version present only as BFS attributes (or not at
# all), so a copy that did not preserve attributes lost its icon entirely and
# the roster reported a version eight releases stale.
#
# What is checked:
#   1. The rdef template is referenced by the Makefile at all.
#   2. The linked binary carries APP_SIG / APPF / APPV / VICN as *resources*.
#   3. The version in the resource matches the VERSION file.
#   4. The resources survive a copy that strips every BFS attribute.
#
# Usage:
#   cd /Data/Code/Projects/haiku-claude-cli
#   sh tests/gui_resources_test.sh

set -e

GUI_BIN="build/Claude"
RDEF_IN="assets/claude-gui.rdef.in"
VERSION=$(cat VERSION)

fail() {
	echo "FAIL: $1" >&2
	exit 1
}

echo "=== GUI application resources test ==="

# Haiku-only: rc/xres/listres do not exist elsewhere.
if ! command -v listres >/dev/null 2>&1; then
	echo "SKIP: not on Haiku (no listres)"
	exit 0
fi

# ── 1. The template is wired into the build ────────────────

[ -f "$RDEF_IN" ] || fail "$RDEF_IN is missing"
grep -q 'claude-gui.rdef.in' Makefile \
	|| fail "Makefile never references $RDEF_IN — resources are not built"
echo "ok: Makefile references $RDEF_IN"

# The old hand-versioned file must not come back; it drifts silently.
if [ -f assets/claude-gui.rdef ]; then
	fail "assets/claude-gui.rdef reintroduced — it duplicates the template"
fi
echo "ok: no stale hand-versioned rdef"

# ── 2. The binary carries real resources ───────────────────

[ -f "$GUI_BIN" ] || {
	echo "SKIP: $GUI_BIN not built (run 'make gui' to exercise this test)"
	exit 0
}

RES=$(listres "$GUI_BIN")
for want in "BEOS:APP_SIG" "BEOS:APP_FLAGS" "BEOS:APP_VERSION" "BEOS:ICON"; do
	echo "$RES" | grep -q "$want" \
		|| fail "$GUI_BIN has no $want resource"
done
echo "ok: APP_SIG, APP_FLAGS, APP_VERSION and ICON are resources"

# ── 3. The version matches VERSION ─────────────────────────
#
# version(1) is probed before use: the Haiku-only guard above only checks
# listres, so on a machine without it this assertion failed rather than
# skipped. Step 2 has already proved APPV is present as a real resource.
#
# Its stderr is folded into the captured output rather than discarded.
# With 2>/dev/null a tool that could not run at all produced exactly the
# same empty string as a tool that ran and found no version, and the
# failure read "resource version is ''" — which says nothing about why.
if ! command -v version >/dev/null 2>&1; then
	echo "SKIP: version(1) not available — APPV resource presence checked above"
else
	REPORTED=$(version "$GUI_BIN" 2>&1 | head -1)
	case "$REPORTED" in
		*"$VERSION"*) echo "ok: resource version matches VERSION ($VERSION)" ;;
		*) fail "resource version is '$REPORTED', expected to contain '$VERSION' (cwd $(pwd), bin $GUI_BIN)" ;;
	esac
fi

# ── 4. Resources survive an attribute-stripping copy ───────
#
# `cat` through a pipe is the cheapest way to produce a byte-identical file
# with no BFS attributes at all — the same thing a download or an unzip does.

TMP=$(mktemp -t claude-res-XXXXXX)
trap 'rm -f "$TMP"' EXIT
cat "$GUI_BIN" > "$TMP"

ATTRS=$(listattr "$TMP" | grep -c 'BEOS:' || true)
[ "$ATTRS" = "0" ] || fail "copy unexpectedly retained $ATTRS BEOS attributes"

COPY_RES=$(listres "$TMP")
for want in "BEOS:APP_SIG" "BEOS:APP_VERSION" "BEOS:ICON"; do
	echo "$COPY_RES" | grep -q "$want" \
		|| fail "$want lost when attributes were stripped — not a real resource"
done
echo "ok: resources survive an attribute-stripping copy"

echo
echo "=== GUI resources test passed ==="
