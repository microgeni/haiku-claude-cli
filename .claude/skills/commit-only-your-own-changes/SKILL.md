---
name: commit-only-your-own-changes
description: Commit your work when the tree holds someone else's WIP
---

# Commit only your own changes

## When to use

Before committing in this repo when `git status` shows modified files
you did not touch. The working tree here often carries unfinished work
(live prompt, glyph transcript, `/skill-` prefix), and `git add <file>`
takes the **whole file**, not your hunks — so a file you edited that was
*already* modified will sweep the other work into your commit.

The failure is quiet: the commit looks right, tests pass against the
working tree, and the breakage only appears for whoever checks out that
commit alone, without the rest of the WIP to satisfy it.

## Steps

1. **List what changed and subtract what you touched.** Keep your own
   edit list as you work; everything else is suspect.

   ```sh
   git status --short
   ```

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

3. **For a file holding both, rebuild it from HEAD plus your hunks.**
   Save the mixed version first so the other work can be put back.

   ```sh
   cp src/foo.cpp /tmp/foo_full.cpp   # mine + theirs
   git checkout HEAD -- src/foo.cpp   # back to clean
   # re-apply only your edits to src/foo.cpp
   ```

4. **Stage explicitly, never `git add -A` or `git add .`**, then confirm
   the split before committing:

   ```sh
   git add <your files>
   git diff --cached --stat   # must be only yours
   git diff --stat            # must be only theirs
   ```

5. **Commit, then prove it stands alone in a worktree.** This is the
   step that catches what review misses — the commit is built with none
   of the surrounding WIP present.

   ```sh
   git worktree add /tmp/verify <sha>
   cd /tmp/verify && make && make gui && bash tests/learning_loop_test.sh
   cd - && git worktree remove --force /tmp/verify
   ```

   A missing-symbol or undeclared-identifier error here means you
   committed a caller without its declaration — i.e. half of someone
   else's change. Go back to step 3.

6. **Restore the other work to the tree** so it is not silently lost:

   ```sh
   cp /tmp/foo_full.cpp src/foo.cpp
   git diff src/foo.cpp   # should now show only their hunks
   ```

## What failure looks like

- `'X' is not a member of 'Y'` in the worktree build, where `Y`'s header
  is untouched in your commit: you took a `.cpp` caller but left the
  `.h` declaration behind in the WIP.
- Link errors naming symbols you never heard of: you committed a source
  file whose new dependency is not in the build list.
- `git diff --cached --stat` showing a file you cannot account for.
