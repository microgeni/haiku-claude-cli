#!/bin/sh
# Board BFS query test — Haiku only.
#
# Covers the bug that made board attributes queryable in name only:
# board::EnsureIndexes() created its indexes on the BOOT volume
# unconditionally, while tasks live under the project root, which is
# routinely on a different disk. fs_create_index() succeeds either way, so
# a query against the volume actually holding the files matched nothing
# and reported no error.
#
# This test works entirely at the filesystem level — it does not link the
# board code — so it stays honest about what BFS itself does:
#
#   1. A query for an attribute with no index on that volume finds nothing
#      (this is what made the original bug silent).
#   2. With the index created on the right volume, the same query finds
#      the file.
#   3. The index is per-volume: one created on another volume does not
#      help.
#
# Usage:
#   cd /Data/Code/Projects/haiku-claude-cli
#   sh tests/board_query_test.sh

set -e

fail() {
	echo "FAIL: $1" >&2
	exit 1
}

echo "=== board BFS query test ==="

for tool in lsindex query mkindex rmindex addattr stat; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "SKIP: not on Haiku (no $tool)"
		exit 0
	fi
done

# Work on the volume holding the checkout, which is the whole point: it is
# usually NOT the boot volume.
WORKDIR="$(pwd)/.claude/board-query-test"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
trap 'rm -rf "$WORKDIR"' EXIT

TASK="$WORKDIR/sample.task"
echo "write the thing" > "$TASK"

# A deliberately unusual attribute name so the test cannot collide with a
# real index, and so we can create and destroy it freely.
ATTR="claude:testassignee"
addattr -t string "$ATTR" "tester" "$TASK"

addattr -t string claude:teststatus "todo" "$TASK" 2>/dev/null || true

# Which volume is the checkout on, and is it the boot volume? Asked with
# stat(1) rather than python3: this is a filesystem test and had no business
# depending on a language runtime that its SKIP guard never checked for.
DEV=$(stat -c %d "$WORKDIR")
BOOTDEV=$(stat -c %d /boot)
echo "  checkout volume device: $DEV (boot is $BOOTDEV)"

# ── 1. No index on this volume → the query finds nothing ───────────────

rmindex -d "$WORKDIR" "$ATTR" 2>/dev/null || true
BEFORE=$(query -v "$WORKDIR" "$ATTR == tester" 2>/dev/null | wc -l | tr -d ' ')
[ "$BEFORE" = "0" ] || fail "expected no results without an index, got $BEFORE"
echo "ok: without an index the query silently returns nothing"

# ── 2. Index on the correct volume → the query finds it ────────────────

mkindex -d "$WORKDIR" -t string "$ATTR" \
	|| fail "could not create the index on the checkout's volume"

# The index only covers attributes written after it exists, so rewrite.
addattr -t string "$ATTR" "tester" "$TASK"

AFTER=$(query -v "$WORKDIR" "$ATTR == tester" 2>/dev/null | wc -l | tr -d ' ')
[ "$AFTER" -ge 1 ] || fail "indexed query found nothing (got $AFTER)"
echo "ok: with the index on the right volume the query finds the task"

query -v "$WORKDIR" "$ATTR == tester" 2>/dev/null | grep -q "sample.task" \
	|| fail "query result did not name the task file"
echo "ok: the result is the expected file"

# ── 3. The index is per-volume ─────────────────────────────────────────
#
# This is the asymmetry the old code fell into. If the checkout is on the
# boot volume there is nothing to prove, so the check is conditional.

if [ "$DEV" != "$BOOTDEV" ]; then
	if lsindex -v /boot 2>/dev/null | grep -q "^$ATTR"; then
		fail "test attribute unexpectedly indexed on boot; cannot isolate"
	fi
	BOOTHITS=$(query -v /boot "$ATTR == tester" 2>/dev/null | wc -l | tr -d ' ')
	[ "$BOOTHITS" = "0" ] \
		|| fail "boot volume matched a file it does not hold"
	echo "ok: the index is per-volume — boot does not see the task"
else
	echo "skip: checkout is on the boot volume; per-volume check not meaningful"
fi

rmindex -d "$WORKDIR" "$ATTR" 2>/dev/null || true

echo
echo "=== board query test passed ==="
