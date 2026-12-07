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
- After writing a new behavioural test, before citing it as evidence.

## The two kinds, and how to tell them apart

**Structural (source-grep) assertions.** Written with `grep -n` over
`src/*.cpp` and `awk` comparisons on the returned line numbers. They prove
the code is *wired as written* — that a call exists, and sometimes that it
precedes another call. They keep passing if the behaviour is broken, because
no binary runs. Much of `tests/telegram_console_test.sh` and
`tests/async_features_test.sh` is this shape.

A grep test can encode the bug itself: one asserted that `RestoreInput()`
called `rl_stuff_char()` in reverse order, which is exactly why the feature
never worked (libedit discards stuffed text before the next prompt). It
passed for as long as the bug existed.

**Behavioural assertions.** A doctest unit binary under `build/unit/` that
constructs the real type and exercises it, or a shell test that runs a built
binary (or real objects in a probe, e.g. `tests/repl_input_test.sh`,
`tests/mirror_render_test.sh`) and checks its output.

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

5. **Prove a new behavioural test discriminates.** Run it against the
   code from before the fix; it must fail there. Build the old version of
   the file from git into a scratch object, stub anything the new
   interface added, and point the test at it. `HEAD` is the pre-fix code
   only while the fix is uncommitted; once it is committed, use the
   commit before it (`<fix>~1`), or you are testing the fix against
   itself:

   ```sh
   OLD=HEAD    # or <fix-commit>~1 once the fix is committed
   mkdir -p /tmp/old && git show $OLD:src/repl.cpp > /tmp/old/repl.cpp
   g++ -std=c++17 -I src $(pkg-config --cflags libedit) -c -o /tmp/old/repl.o /tmp/old/repl.cpp
   # stub new symbols the probe links against, e.g.
   printf '#include <string>\nnamespace repl { std::string TakePendingInput() { return {}; } }\n' > /tmp/old/shim.cpp
   g++ -std=c++17 -c -o /tmp/old/shim.o /tmp/old/shim.cpp
   sed 's|build/repl.o|/tmp/old/repl.o /tmp/old/shim.o|' tests/repl_input_test.sh > tests/.old_test.sh
   sh tests/.old_test.sh; rm -f tests/.old_test.sh
   ```

   Every assertion about the fixed behaviour should FAIL on the old object.
   One that passes on both is not testing the fix. Report the old/new
   counts — "fails 6 of 8 on HEAD, passes 8 of 8 after" is evidence.

6. **For concurrency, terminal and I/O changes, say what remains
   undemonstrated.** Interleaving bugs, rollback windows and display
   corruption are not reachable by either test kind here. Exercise them
   end to end (`soak-test-cli-tui-in-tmux`) and say which scenarios were
   only covered that way, or not at all.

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
- When you change behaviour a structural test asserts, rewrite that test to
  guard the new contract (or forbid the old implementation) and point it at
  the behavioural test — do not just delete it.
