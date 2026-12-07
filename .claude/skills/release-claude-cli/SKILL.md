---
name: release-claude-cli
description: Cut a haiku-claude-cli release (VERSION, changelog, tag)
---

# Cut a haiku-claude-cli release

## When to use

The user asks for a release, version bump or tag of this project. The
authoritative checklist is "Release checklist" in `CLAUDE.md`; this skill
adds what that list leaves out. Follow both, in the checklist's order.

## Steps

1. **Pick the version from the commits since the last tag.**

   ```sh
   cat VERSION; git describe --tags --abbrev=0
   git log --format=%s $(git describe --tags --abbrev=0)..dev | sed -E 's/^([a-z]+).*/\1/' | sort | uniq -c
   git log --format=%s $(git describe --tags --abbrev=0)..dev | grep -E '!:|BREAKING'
   ```

   Any `feat` means a minor bump; a breaking marker means a major one.

2. **Normalise `[Unreleased]` before retitling it.** Merges leave duplicate
   `### Added` / `### Changed` / `### Fixed` blocks. List the headings
   between `## [Unreleased]` and the previous release:

   ```sh
   grep -n -E '^## |^### ' CHANGELOG.md | head -12
   ```

   If a heading repeats, fold each repeat into the first block of that
   name, keeping entry order. Count `^- ` lines in the section before and
   after; the counts must match, or an entry was lost.

3. **Bump and retitle.** Write the new version to `VERSION` only, rename
   `## [Unreleased]` to `## [x.y.z] - YYYY-MM-DD` (today's date from
   `date +%F`), then `make version-check`.

4. **Clean rebuild AND the package, run detached.** A from-scratch CLI + GUI
   build plus the suites takes several minutes, longer than a tool call's
   time limit, and a build started inline is killed with the call
   (`Termination requested` in the log). Run it detached and poll the log.

   Include `ci_scripts/package_on_haiku.sh`: it is exactly what the tag
   job's "Build HPKG" step runs, and nothing else exercises `make package`.
   A packaging break otherwise surfaces only after the tag is public.

   ```sh
   rm -rf build build-release
   cat > /tmp/rel_build.sh <<'EOF'
   cd /Data/Code/Projects/haiku-claude-cli
   { make -j4 && ./build/claude --version && make gui -j4 && make test-unit \
     && bash ci_scripts/test.sh \
     && VERSION=vX.Y.Z BUILD_NUMBER=1 bash ci_scripts/package_on_haiku.sh; \
     echo "exit=$?"; } > /tmp/rel_build.log 2>&1
   EOF
   (nohup sh /tmp/rel_build.sh >/dev/null 2>&1 &)
   sleep 55; grep -E 'haiku-claude-cli [0-9]|tests passed|PKG_NAME|FAIL|exit=' /tmp/rel_build.log
   ```

   `BUILD_NUMBER` is the package revision and must be 1 or more; `0` fails
   with "expected revision number". CI passes its run number.

   The `--version` line must show the new version, a `PKG_NAME=` line must
   appear, and the log must end `exit=0`. Do not grep the log for `error`:
   test names contain the word. Check the package with
   `package list build/claude_cli-*.hpkg | grep -E 'CHANGELOG|claude.1'`.

5. **Commit `VERSION` and `CHANGELOG.md` only** (`docs: changelog for vx.y.z`).
   Leave unrelated working-tree edits out. Then `make release` (detached the
   same way) and check `./build-release/claude --version`.

6. **Push `dev`. If the push is rejected**, run `git fetch origin`, then
   inspect what arrived and which files overlap, before integrating:

   ```sh
   git log --oneline dev..origin/dev
   comm -12 <(git diff --name-only origin/dev...dev | sort) \
            <(git diff --name-only dev...origin/dev | sort)
   git rebase --autostash origin/dev
   ```

   Then rebuild the rebased tip in a worktree (`git worktree add /tmp/v HEAD`,
   detached as in step 4) before pushing again. Rebasing changes the commit
   hashes, so report the new ones.

7. **Confirm CI passed on the pushed `dev` before moving `main`.** CI is
   `.gitea/workflows/ci.yml` on a self-hosted `runs-on: haiku` act_runner.
   It does **not** run on Taurus; it runs on the host `asus` (Haiku,
   reachable as `ssh asus`). The Gitea API needs a token we do not have,
   so read the runner's own log:

   ```sh
   ssh asus 'grep -a -E "^$(date -u +%F).*(Starting task|step|completed:)" \
       /boot/home/config/settings/act_runner/daemon.log | grep -a -v Poller | tail -20'
   ```

   The log carries no commit hash and the job workspace is deleted after
   the run, so match tasks to pushes **by time**. Get push times from
   `git reflog show --date=iso origin/dev`, and measure the clock skew
   first — asus has run about 45 s behind Taurus, which makes a task
   appear to start *before* its push:

   ```sh
   a=$(date -u +%s); r=$(ssh asus 'date -u +%s'); echo "skew $((r-a))s"
   ```

   A CI task has 6 steps (Checkout … Build, Check (lint + security), Test,
   Summary) and must end `completed: SUCCESS`. If no task lines up with
   the push, stop and ask the user — do not move `main`.

8. **Merge, tag, push.** Stash any unrelated working-tree edits first: the
   branch switch carries them across, and they must not ride into a merge.

   ```sh
   git stash push -m 'unrelated' -- <paths>
   git checkout main && git merge --no-ff dev -m "Merge dev for vX.Y.Z"
   git tag -a vX.Y.Z -m "Release vX.Y.Z — <summary>"
   git push origin main --tags
   git checkout dev && git stash pop
   ```

9. **Watch the release job to the end.** The `main` push queues a CI task
   first; the tag's `release.yml` task follows it and has 5 steps:
   Checkout, Mirror to GitHub, Build HPKG, Upload release to Gitea,
   Upload release to GitHub. Poll the same log until the task shows
   `completed:`. Report it as released only on `completed: SUCCESS`.

   The daemon log records only step results, not output. If a step fails,
   reproduce it locally from the tag: `git worktree add /tmp/relpkg vX.Y.Z`
   and run the step's command from `release.yml` there. Note that "Mirror
   to GitHub" runs before "Build HPKG", so a failed release has already
   published the tag to GitHub.

   A failed tag job is fixed forward: fix on `dev`, verify with step 4, and
   cut a patch release. Do not move or re-push a published tag without the
   user's say-so.

10. **Publish to the package repos.** A tag puts packages on Gitea/GitHub
    only. Two repos are published by hand from Taurus with
    `/Data/Code/Repos/haiku/.gitea/scripts/publish-hpkg.sh`, which must
    print `== PUBLISH OK`. It takes over a minute: run it in tmux.

    **x86_64 → `microgeni`** (vendor `Microgeni AB`, LAN only). Publish the
    CI-built package itself, checked against the release's checksum:

    ```sh
    U=https://github.com/microgeni/haiku-claude-cli/releases/download/vX.Y.Z
    curl -fsSLO $U/claude_cli-X.Y.Z-<run>-x86_64.hpkg; curl -fsSLO $U/SHA256SUMS
    sha256sum -c --ignore-missing SHA256SUMS
    ./publish-hpkg.sh microgeni claude_cli-X.Y.Z-<run>-x86_64.hpkg
    pkgman refresh && pkgman search -a -D claude_cli   # Microgeni row, new version
    ```

    **arm64 → `haikuportspi`** (vendor `Haiku Pi Project`, public). No CI
    builds arm64; cross-build on Taurus. The revision must be above any
    `claude_cli-X.Y.Z-*` file already on the server (not just the index):

    ```sh
    ssh pi@rpi5-server.microgeni.synology.me \
      'ls /srv/haiku-repo/haikuportspi/arm64/current/packages/ | grep ^claude_cli-'
    tmux new-session -d -s arm64 "make ARCH=arm64 -j4 && make ARCH=arm64 package \
      PKG_VERSION=X.Y.Z PKG_BUILD=<rev> PKG_VENDOR='Haiku Pi Project' > /tmp/arm64.log 2>&1"
    ```

    Check before publishing — linking is not evidence it runs:

    ```sh
    R=/Data/Code/Repos/haiku/generated.arm64/cross-tools-arm64/bin/aarch64-unknown-haiku-readelf
    $R -d build-arm64/Claude | grep libstdc++      # must be NEEDED (dynamic runtime)
    package list -i build-arm64/claude_cli-*-arm64.hpkg | grep -E 'vendor|requires'
    # run it on real arm64 without installing (rpi500p; the Pi has no tar):
    cat build-arm64/claude_cli-*-arm64.hpkg | ssh rpi500p 'mkdir -p /boot/home/t/x && cd /boot/home/t \
      && cat > c.hpkg && package extract -C x c.hpkg && x/bin/claude --version; rm -rf /boot/home/t'
    ./publish-hpkg.sh haikuportspi build-arm64/claude_cli-X.Y.Z-<rev>-arm64.hpkg
    curl -fsS https://ports.haikupi.org/arm64/current/packages/<file> | sha256sum   # = local
    ```

    A device that got claude_cli by hand-dropping an hpkg (vendor
    `Microgeni AB`) is not updated by the repo: it needs
    `pkgman uninstall claude_cli && pkgman install claude_cli`.
