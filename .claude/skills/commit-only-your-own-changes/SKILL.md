---
name: commit-only-your-own-changes
description: "Commit someone else's WIP, or a changeset mixing themes"
---

# Commit only your own changes

## When to use

Before committing in this repo when `git status` shows modified files
you did not touch, or when one uncommitted changeset turns out to cover
more than one theme. The working tree here often carries unfinished work
from earlier sessions, and `git add <file>` takes the **whole file**, not
your hunks — so a file you edited that was *already* modified will sweep
the other work into your commit.

The failure is quiet: the commit looks right, tests pass against the
working tree, and the breakage only appears for whoever checks out that
commit alone, without the rest of the WIP to satisfy it.

## Steps

1. **List what changed and subtract what you touched.** Keep your own
   edit list as you work; everything else is suspect.

   ```sh
   git status --short
   ```

   If you touched nothing (e.g. you only wrote a BFS attribute, which is
   not git content), then *none* of it is yours — go to step 2 and treat
   the whole changeset as inherited.

2. **Diff every file you intend to stage** — including ones you are sure
   about. Reading the `+`/`-` lines is the only way to spot a foreign
   hunk in a file you also edited.

   ```sh
   for f in <files you plan to stage>; do
     echo "######## $f ########"
     git diff "$f" | grep -E '^[+-]' | grep -vE '^(\+\+\+|---)'
   done
   ```

   A hunk on a theme unrelated to your task is not yours, however
   plausible it looks next to your own changes.

3. **Group the hunks by theme before staging anything.** Do not assume
   one changeset is one feature. Name each theme from what its hunks
   actually do, and note which files carry more than one — a build file
   is the usual offender, since every feature adds a line to it.

   A real example: what looked like one "turn lock" change was three —
   a concurrency fix, an unrelated invalid-UTF-8 serialization fix in
   `api.cpp`/`config.cpp`, and a one-line build-list fix. Conventional
   commits cannot honestly describe three themes in one message, which
   is the tell that you must split.

4. **Back up every modified file first.** You are about to move the tree
   backwards; this is what makes it reversible.

   ```sh
   mkdir -p /tmp/wip_backup
   for f in $(git diff --name-only); do
     cp "$f" "/tmp/wip_backup/$(echo $f | tr / _)"
   done
   ```

5. **For a file whose hunks belong to different commits, reset it and
   re-apply one theme at a time.** This is how you split within a single
   hunk, which `git add -p` cannot always do when the lines are adjacent:

   ```sh
   git checkout HEAD -- Makefile      # back to clean
   # re-apply ONLY theme A's lines (edit the file)
   git diff Makefile                  # confirm: only theme A
   git add Makefile && git commit -m "build: ..."
   cp /tmp/wip_backup/Makefile Makefile   # restore the full version
   git diff Makefile                  # now shows only the themes left
   ```

   Commit the smallest, most independent theme first (a build or link
   fix), so later commits build on a tree that already works.

6. **Stage explicitly, never `git add -A` or `git add .`**, then confirm
   the split before each commit:

   ```sh
   git add <files for this theme>
   git diff --cached --stat   # must be only this theme
   git diff --stat            # must be only the remaining themes
   ```

7. **Prove the result stands alone in a worktree.** This is the step
   that catches what review misses — the commits are built with none of
   the surrounding WIP present. Build *both* front-ends: a source file
   missing from one build list still links fine in the other.

   ```sh
   git worktree add -q /tmp/verify HEAD
   cd /tmp/verify && make -j4 && make gui -j4 \
     && make test-unit && bash ci_scripts/test.sh
   cd - && git worktree remove --force /tmp/verify
   ```

   A missing-symbol or undeclared-identifier error here means you
   committed a caller without its declaration — i.e. half of someone
   else's change. Go back to step 5.

8. **Confirm nothing was lost, then clear the backup.** The tree must
   end up byte-identical to what you started with:

   ```sh
   for f in $(ls /tmp/wip_backup); do
     orig=$(echo "$f" | tr _ /)   # check by hand; mapping is lossy
   done
   git status --short              # only genuinely untracked files left
   rm -rf /tmp/wip_backup
   ```

   Keep the backup until this passes. Deleting it early is how the
   other work gets silently lost.

## What failure looks like

- `'X' is not a member of 'Y'` in the worktree build, where `Y`'s header
  is untouched in your commit: you took a `.cpp` caller but left the
  `.h` declaration behind in the WIP.
- Link errors naming symbols you never heard of: you committed a source
  file whose new dependency is not in the build list. Note this can
  appear in `make gui` while `make` succeeds, or the reverse.
- `git diff --cached --stat` showing a file you cannot account for.
- A commit message needing the word "and" to list unrelated changes:
  you skipped step 3.
