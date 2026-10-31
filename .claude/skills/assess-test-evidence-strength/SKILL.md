---
name: assess-test-evidence-strength
description: Judge whether a passing test run proves the behaviour
---

# Judge what a passing test run actually proves

This repo's shell suites mix two kinds of assertion that both print `PASS`
and mean very different things. Reporting a green run as "it works" without
separating them overstates the evidence, and the overstatement is invisible
because the output looks identical.

## When to use

- Asked "does it work now?", "is the fix good?", "is this ready to commit?"
- Before claiming a change is verified, in a commit message, a release
  check, or a reply to the user.
- Any time you are about to write the words "all tests pass".

## The two kinds, and how to tell them apart

**Structural (source-grep) assertions.** Written with `grep -n` over
`src/*.cpp` and `awk` comparisons on the returned line numbers. They prove
the code is *wired as written* — that a call exists, and sometimes that it
precedes another call. They keep passing if the behaviour is broken, because
no binary runs. Much of `tests/telegram_console_test.sh` is this shape.

**Behavioural assertions.** A doctest unit binary under `build/unit/` that
constructs the real type and exercises it, or a shell test that runs a built
binary and checks its output.

## Procedure

1. **Run the suites and record the counts.**

   ```sh
   make test-unit
   bash ci_scripts/test.sh
   bash tests/<specific>_test.sh
   ```

2. **Open the body of the tests that cover the change.** Do not infer from
   the test name — names like "X calls Y after a successful turn" read as
   behavioural and are usually grep assertions.

   ```sh
   sed -n '/T36/,/^$/p' tests/telegram_console_test.sh
   ```

   Seeing `grep -n 'Symbol' src/session.cpp` piped into `awk` for a line
   number is the tell: structural.

3. **Classify, then report the classification.** State plainly which
   claims are behaviourally covered and which are only structural. Name
   the test that would close the gap.

4. **Do not let a unit test launder its call sites.** A green unit test
   for a primitive proves the primitive, not its correct use. A lock with
   hundreds of passing assertions over acquire/release/cancel/reset says
   nothing about whether the call sites hold it across the right span —
   if that span is only grep-checked, the invariant is unverified.

5. **For concurrency and I/O changes, say what remains undemonstrated.**
   Interleaving bugs, rollback windows and display corruption are not
   reachable by either test kind here. The honest report is "wired as
   intended; the live round-trip has not been exercised", plus the
   scenario that would exercise it.

## Failure mode this prevents

Saying "builds clean, all tests pass, it works" when the only coverage for
the new behaviour is a `grep` proving the code contains a call. The user
commits on that basis and the bug ships with a green suite behind it.

## Also check before trusting a green run

- `make` printing `Nothing to be done` means the binary is current, not
  that it was rebuilt this session.
- Compiler-flag constants (e.g. `-DCCH_VERSION`) do not invalidate objects;
  an incremental build can relink stale objects. Only a clean rebuild
  settles questions about values baked in at compile time.
