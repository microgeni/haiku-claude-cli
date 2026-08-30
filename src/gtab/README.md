# `src/gtab` — vendored tab widget

The tab strip used by `claude-gui` for tabbed sessions. This is **vendored
third-party code**: prefer fixing things upstream and re-syncing over
patching here.

## Provenance

| | |
|---|---|
| Author | Andrea Anzani (`GTab`/`GTabView`/`TabsContainer`), plus Rene Gollent and Stephan Aßmus for the original `TabButtons.h` |
| Licence | MIT |
| Upstream project | [Genio](https://github.com/Genio-The-Haiku-IDE/Genio) — `src/helpers/gtab/` |
| Copied from | `/Data/Code/Projects/Webpositive2` @ `feb814d1` (2026-08-10) |
| Date vendored | 2026-08-30 |

The copy was taken from the **WebPositive2** tree rather than Genio,
because WP2's copy is newer: it adds `button_width` support, `TabWidth()`
and `EnsureSelectedIsDisplayed()`, plus HiDPI fixes to the close button.
The Genio checkout at `/Data/Code/Others/Genio` was at `07986292`
(2025-07-07) when this was vendored, and lacks those.

## Files

```
GTab.cpp / GTab.h            a single tab: drag source + drop zone
GTabView.cpp / GTabView.h    tab strip + BCardView content stack   [PATCHED]
TabsContainer.cpp / .h       tab ordering, selection, scrolling
TabButtons.h                 scroll / menu buttons, TabViewTools
Draggable.h                  drag helper base class
```

Only three translation units compile (`GTab.cpp`, `GTabView.cpp`,
`TabsContainer.cpp`); the rest are headers.

## Local patches

**Two patches, both in `GTabView` only.** The full diff is kept alongside
this file as `local-patch.diff` (regenerate with the command below) and
every hunk is marked in the source with `[claude-cli local patch]`.

### `SetTabBarVisible(bool)` / `IsTabBarVisible()`

Lets the host hide the entire tab strip while leaving the card view
alone, so the bar can auto-hide when only one tab is open — matching
Haiku's Terminal (`SmartTabView`, which hides its bar at one tab) and
WebPositive's *"Show tabs if only one page is open"* preference.

Implementation is three small changes:

1. New member `BLayoutItem* fTabStripItem`, initialised to `nullptr`.
2. In `_Init()`, capture the tab strip's layout via the layout builder's
   `.GetLayout(&tabStripLayout)`. `BLayout` derives from `BLayoutItem`,
   so the nested group layout *is* the layout item held by the outer
   vertical group — deliberately **not** `GroupLayout()->ItemAt(0)`,
   which would silently break if upstream ever reorders the builder.
3. `SetTabBarVisible()` calls `SetVisible()` on that item; the
   `BGroupLayout` collapses it and the card view expands. No geometry
   maths and no window resizing.

Nothing else is touched, and the patch is additive — existing behaviour
is unchanged when the method is never called.

### Why patch instead of subclassing

The tab strip is built inline in `_Init()` and the members are private,
so a subclass cannot reach it. The only patch-free alternative was
`GroupLayout()->ItemAt(0)->SetVisible()` from the host, which hard-codes
the strip's position in the builder and fails *silently* if that ever
changes. Ten legible lines here were judged safer.

This patch is intended to be **offered upstream** — Genio and WP2 would
both benefit, and if accepted the local diff disappears at the next sync.

### 2. Elided parameter names in the empty `OnTab*` hooks

`OnTabRemoved`, `OnTabAdded` and `OnTabSelected` have empty inline
default bodies in the header, with named parameters. Because they are
**in the header**, every translation unit that includes `GTabView.h`
emits `-Wunused-parameter` under our `-Wextra` build — four warnings per
file, in *our* code, which `-Wno-unused-parameter` on the vendored `.cpp`
rule cannot suppress.

The fix is to comment out the parameter names:

```cpp
virtual void OnTabRemoved(GTab* /*tab*/) {};
```

Purely cosmetic, no behaviour change, and subclasses that override these
still name their parameters normally. Also upstreamable.

## Build integration

Wired into the GUI build only (see `Makefile`):

* `GTAB_SRCS` is appended to `GUI_SRCS`.
* `-I$(SRCDIR)/gtab` is added to `GUI_CXXFLAGS`.
* A dedicated `$(BUILDDIR)/gui_gtab/%.o` rule compiles these files with
  `-Wno-unused-parameter`. Upstream does not build with `-Wextra` and
  emits 41 such warnings, which would otherwise bury warnings from our
  own code. The rule wins over the generic `gui_%.o` rule because GNU
  make prefers the pattern with the shorter stem.

The CLI is unaffected: its source list is `$(wildcard $(SRCDIR)/*.cpp)`,
which does not descend into subdirectories, so no BeAPI code can leak
into the terminal build.

## Re-syncing with upstream

```sh
# 1. Check what we changed.
cd /Data/Code/Projects/haiku-claude-cli
diff -u <upstream>/GTabView.h  src/gtab/GTabView.h
diff -u <upstream>/GTabView.cpp src/gtab/GTabView.cpp

# 2. Regenerate the recorded diff after any change.
{ diff -u --label "GTabView.h (upstream)"   --label "GTabView.h (local)" \
      <upstream>/GTabView.h   src/gtab/GTabView.h
  diff -u --label "GTabView.cpp (upstream)" --label "GTabView.cpp (local)" \
      <upstream>/GTabView.cpp src/gtab/GTabView.cpp
} > src/gtab/local-patch.diff
```

If `SetTabBarVisible()` is ever accepted upstream, drop the patch and
this section with it.
