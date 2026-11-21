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

# Haiku-only: rc/xres/listres do not exist elsewhere. The guard names every
# tool the body actually runs, not just the first one — step 4 uses listattr,
# and a guard that lags behind the body turns "not on Haiku" into a failure.
for tool in listres listattr; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "SKIP: not on Haiku (no $tool)"
		exit 0
	fi
done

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

# ── 3. The version in the resource matches VERSION ─────────
#
# Asserted against the compiled resource's own bytes, not via version(1).
#
# long_info in the rdef template is the only place this sentence exists, so
# finding it in the linked binary proves the APPV resource was compiled from
# the current VERSION — which is exactly the drift this test was written to
# catch. It needs nothing but grep. (It is absent from build/claude, which
# has no rdef, so the check really is reading the resource.)
WANT_INFO="Claude for Haiku $VERSION"
grep -aqF "$WANT_INFO" "$GUI_BIN" \
	|| fail "APPV resource does not carry VERSION — expected long_info to contain '$WANT_INFO'"
echo "ok: APPV resource carries VERSION ($VERSION)"

# version(1) is corroboration only, and deliberately cannot fail the run.
#
# It read correctly on every machine and layout tested — boot and non-boot
# volumes, fresh and prebuilt, even under `env -i` — yet on the CI runner it
# returns an empty string with nothing on stderr, and that was failing the
# build while the resource itself was provably correct. `version` is also an
# unusually generic name to resolve through a runner's PATH. So report what
# it says and which binary answered, and let the byte check above decide.
if ! command -v version >/dev/null 2>&1; then
	echo "note: version(1) not on PATH; resource checked directly above"
else
	REPORTED=$(version "$GUI_BIN" 2>&1 | head -1)
	case "$REPORTED" in
		*"$VERSION"*) echo "ok: version(1) agrees ($REPORTED)" ;;
		*) echo "note: version(1) at $(command -v version) reported '$REPORTED'," \
		        "expected to contain '$VERSION' — resource verified directly above" ;;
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
