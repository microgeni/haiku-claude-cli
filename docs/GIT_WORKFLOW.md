# Git Workflow

## Branching Strategy

We use a simplified two-branch workflow:

```
main  ←── stable releases, tagged with version numbers
  │
  └── dev  ←── active development, all feature work lands here
```

### Branch Rules

| Branch | Purpose | Merges from | Merges to |
|--------|---------|-------------|-----------|
| `main` | Releases only | `dev` | — |
| `dev` | Active development | feature branches / direct commits | `main` |

### Workflow

1. **Daily development** happens on `dev`
   - Small changes can be committed directly to `dev`
   - Larger features can use short-lived feature branches merged into `dev`

2. **When ready to release**, merge `dev` into `main`:
   ```bash
   git checkout main
   git merge dev
   git tag -a v1.0.0 -m "Release v1.0.0: description"
   git push origin main --tags
   ```

3. **Continue development** on `dev`:
   ```bash
   git checkout dev
   ```

## Tagging & Releases

We use **semantic versioning** with a `v` prefix:

```
v{MAJOR}.{MINOR}.{PATCH}
```

| Component | When to increment |
|-----------|-------------------|
| MAJOR | Breaking changes to API or on-disk format |
| MINOR | New features, backward compatible |
| PATCH | Bug fixes, security patches |

### Creating a Release

Worked example: `v1.16.0`. Substitute your own version throughout.

```bash
# 1. Ensure dev is clean and tested
git checkout dev
git status --short          # must be empty
bash ci_scripts/test.sh     # functional suite
make test-unit              # doctest binaries

# 2. Bump the version.
#    VERSION is the SINGLE SOURCE OF TRUTH. The Makefile reads it into
#    PKG_VERSION, and passes that to the compiler as -DCCH_VERSION, which
#    src/config.cpp assigns to kVersion. Editing VERSION is the only edit
#    needed — do not hand-edit the Makefile or config.cpp.
echo "1.16.0" > VERSION

# 3. Retitle the changelog's [Unreleased] section to [1.16.0] - YYYY-MM-DD.
#    version-check fails the build if VERSION has no matching section.
$EDITOR CHANGELOG.md
make version-check

# 4. ── Version sync: CLEAN REBUILD, THEN ASK THE BINARY ──────────────────
#    CCH_VERSION reaches the code as a -D compiler flag, so changing
#    VERSION does NOT invalidate any object file. An incremental `make`
#    happily relinks stale objects and produces a binary still reporting
#    the OLD version, while the .hpkg advertises the new one. This is the
#    single easiest way to ship a mismatched release.
#
#    Do not try to verify this by grepping: `grep PKG_VERSION Makefile`
#    prints `$(shell cat VERSION)` and `grep kVersion src/config.cpp`
#    prints `CCH_VERSION`. Neither shows a version number. The only
#    trustworthy check is to rebuild clean and ask the binary.
rm -rf build build-release
make && make gui
./build/claude --version    # MUST print the new version
# ────────────────────────────────────────────────────────────────────────

# 5. Commit the version bump
git add VERSION CHANGELOG.md
git commit -m "docs: changelog for v1.16.0"

# 6. Verify the optimised build, and that IT reports the new version too
make release
./build-release/claude --version

# 7. Push dev first, so CI validates the code before main moves
git push origin dev

# 8. Merge to main and tag (--no-ff keeps the release merge visible)
git checkout main
git merge --no-ff dev -m "Merge dev for v1.16.0"
git tag -a v1.16.0 -m "Release v1.16.0 — <one-line summary>"

# 9. Push. This triggers CI: a push to main builds and tests; the tag
#    push runs the full release build WITH packaging.
git push origin main --tags

# 10. Back to development
git checkout dev
```

**Remotes.** `origin` (Gitea) is the release remote and the one CI watches.
A second `github` remote exists as a mirror and is not part of this
procedure — it drifts behind, and syncing it is a separate, deliberate act.

**Verifying afterwards:**

```bash
git fetch origin
git rev-list --count origin/main..main   # expect 0
git rev-list --count origin/dev..dev     # expect 0
git ls-remote --tags origin | grep v1.16.0
```

### Pre-release Tags (Optional)

For testing releases before they're final:

```
v1.0.0-alpha.1
v1.0.0-beta.1
v1.0.0-rc.1
```

## Commit Messages

Use clear, concise commit messages:

```
<type>: <short description>

<optional body with details>
```

Types:
- `feat:` — New feature
- `fix:` — Bug fix
- `test:` — Adding or updating tests
- `docs:` — Documentation changes
- `refactor:` — Code restructuring without behavior change
- `build:` — Build system or CI changes
- `security:` — Security-related changes

Examples:
```
feat: add AES-256-XTS encryption wrapper
fix: correct tweak calculation for block numbers > 2^32
test: add NIST SP 800-38E test vectors
security: scrub key material on error paths
```

## CI/CD

Automated builds and tests run via Gitea Actions on every push.

- **Push to `dev`**: Build and run all tests
- **Push to `main`**: Build, test, and prepare release artifacts
- **Tag push (`v*`)**: Full release build with packaging

See `.gitea/workflows/build-test.yml` for the workflow definition.
