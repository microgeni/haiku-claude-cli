CXXSTD   ?= -std=c++17
WARN     ?= -Wall -Wextra -Wpedantic

# ── Target architecture ─────────────────────────────────────────────────────
# ARCH selects the target. The default is the host architecture, i.e. a
# normal native build. `make ARCH=arm64` cross-compiles for Haiku/aarch64
# (Raspberry Pi 5) using the cross-tools from a Haiku arm64 build tree plus
# a staged dependency prefix built by ci_scripts/bootstrap_arm64_deps.sh.
#
# There is no arm64 HaikuPorts repository, so anything the target image does
# not already ship (libcurl, libedit, OpenSSL, yaml-cpp) is linked statically.
# That leaves only ncurses and zlib as runtime dependencies, both of which
# are part of the Haiku arm64 image.
ARCH ?= $(shell uname -m 2>/dev/null || echo x86_64)

ifeq ($(ARCH),arm64)
    HAIKU_ARM64_TREE ?= /Data/Code/Repos/haiku/generated.arm64
    HAIKU_SRC        ?= /Data/Code/Repos/haiku
    CROSS_TOOLS   ?= $(HAIKU_ARM64_TREE)/cross-tools-arm64
    CROSS_SYSROOT ?= $(CROSS_TOOLS)/sysroot/boot/system
    ARM64_DEPS    ?= /Data/Code/cross/haiku-arm64-deps
    ARM64_KITS    ?= $(HAIKU_ARM64_TREE)/objects/haiku/arm64/release/kits
    CXX           := $(CROSS_TOOLS)/bin/aarch64-unknown-haiku-g++
    BUILD_GUI     ?= yes
    # The C++ runtime must be linked dynamically, from the gcc_syslibs
    # *runtime* package. The sysroot's develop/lib carries only a broken
    # libstdc++.so symlink, so without this the linker silently falls back
    # to libstdc++.a and bakes a second copy of the C++ ABI runtime into
    # the binary, beside the one libbe.so uses (operator new, exceptions,
    # RTTI). Check with: readelf -d build-arm64/Claude | grep libstdc++
    # Pinned to the gcc_syslibs the arm64 image ships (see
    # build/jam/repositories/HaikuPorts/arm64 in the Haiku tree); the tree
    # holds more than one, so a glob would pick by sort order.
    GCC_SYSLIBS_PKG ?= gcc_syslibs-13.3.0_2026_03_29_bootstrap-1-arm64
    GCC_SYSLIBS   ?= $(HAIKU_ARM64_TREE)/build_packages/$(GCC_SYSLIBS_PKG)/lib
else
    CXX      ?= c++
    BUILD_GUI ?= yes
endif

# ── Parallel build ──────────────────────────────────────────────────────────
# Default to one compile job per CPU so a plain `make` uses all cores. The
# user can still override with an explicit `-jN` on the command line (that
# wins because command-line flags take precedence) or pin the count with
# `make JOBS=8`. NPROCS is detected on Haiku/Linux (nproc), macOS/BSD
# (sysctl), then getconf, falling back to 1.
NPROCS ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
JOBS   ?= $(NPROCS)
# Only inject -j when the invoking make wasn't already given a job count
# (avoids the "-jN forced in submake" warning and respects an explicit -j).
ifeq ($(filter -j%,$(MAKEFLAGS)),)
    MAKEFLAGS += -j$(JOBS)
endif

# Build mode. `make` is a fast unoptimized-ish dev build; `make release` is
# a separate target below that reinvokes make with MODE=release. Each mode
# gets its own BUILDDIR so switching between them doesn't force a rebuild.
MODE     ?= dev

ifeq ($(MODE),release)
    OPT       ?= -O3 -DNDEBUG
    LTO_FLAGS ?= -flto
    # -Wl,-s strips symbols at link time. Skipped when --no-strip is useful
    # for profiling; set STRIP= to disable.
    STRIP     ?= -Wl,-s
    BUILDDIR  := build-release
else
    OPT       ?= -O2
    LTO_FLAGS :=
    STRIP     :=
    BUILDDIR  := build
endif

# Cross builds get their own tree so a native build isn't invalidated.
ifneq ($(ARCH),$(shell uname -m 2>/dev/null || echo x86_64))
    BUILDDIR := $(BUILDDIR)-$(ARCH)
endif

CXXFLAGS ?= $(CXXSTD) $(WARN) $(OPT) $(LTO_FLAGS)
LDFLAGS  ?= $(LTO_FLAGS) $(STRIP)
ifeq ($(ARCH),arm64)
LDFLAGS  += -L$(GCC_SYSLIBS)
endif

PKG_CONFIG ?= pkg-config

ifeq ($(ARCH),arm64)

# Cross build: no target pkg-config exists, so point at the staged prefix
# directly. libcurl, libedit and OpenSSL are the static archives; ncurses,
# zlib and the Haiku kits come from the cross sysroot and stay dynamic.
CURL_CFLAGS    := -I$(ARM64_DEPS)/include
CURL_LIBS      := $(ARM64_DEPS)/lib/libcurl.a
JSON_CFLAGS    := -I$(ARM64_DEPS)/include
OPENSSL_CFLAGS :=
OPENSSL_LIBS   := $(CROSS_SYSROOT)/develop/lib/libssl.a \
                  $(CROSS_SYSROOT)/develop/lib/libcrypto.a
LIBEDIT_CFLAGS := -I$(ARM64_DEPS)/include
LIBEDIT_LIBS   := $(ARM64_DEPS)/lib/libedit.a
HAIKU_LIBS     := -L$(CROSS_SYSROOT)/develop/lib -lncursesw -lz -lnetwork -lbe

else

CURL_CFLAGS    := $(shell $(PKG_CONFIG) --cflags libcurl     2>/dev/null)
CURL_LIBS      := $(shell $(PKG_CONFIG) --libs   libcurl     2>/dev/null || echo -lcurl)
JSON_CFLAGS    := $(shell $(PKG_CONFIG) --cflags nlohmann_json 2>/dev/null)
OPENSSL_CFLAGS := $(shell $(PKG_CONFIG) --cflags openssl     2>/dev/null)
OPENSSL_LIBS   := $(shell $(PKG_CONFIG) --libs   openssl     2>/dev/null || \
                   (ls /boot/system/lib/libssl.so.3 >/dev/null 2>&1 && \
                    echo /boot/system/lib/libssl.so.3 /boot/system/lib/libcrypto.so.3) || \
                   echo -lssl -lcrypto)
LIBEDIT_CFLAGS := $(shell $(PKG_CONFIG) --cflags libedit     2>/dev/null)
LIBEDIT_LIBS   := $(shell $(PKG_CONFIG) --libs   libedit     2>/dev/null || echo -ledit)
HAIKU_LIBS     := $(shell uname -s 2>/dev/null | grep -q Haiku && echo "-lbe" || echo "")

endif

CXXFLAGS += $(CURL_CFLAGS) $(JSON_CFLAGS) $(OPENSSL_CFLAGS) $(LIBEDIT_CFLAGS) -pthread -D_DEFAULT_SOURCE
LIBS     := $(CURL_LIBS) $(OPENSSL_LIBS) $(LIBEDIT_LIBS) -pthread $(HAIKU_LIBS)

SRCDIR   := src
BIN      := $(BUILDDIR)/claude

# GUI-only sources must be excluded from the CLI wildcard so BeAPI
# headers and symbols don't bleed into the terminal build.
GUI_ONLY_SRCS := \
    $(SRCDIR)/gui_sink.cpp          \
    $(SRCDIR)/gui_stubs.cpp         \
    $(SRCDIR)/chat_session.cpp      \
    $(SRCDIR)/chat_tab_view.cpp     \
    $(SRCDIR)/code_styler.cpp       \
    $(SRCDIR)/md_renderer.cpp       \
    $(SRCDIR)/syntax_highlight.cpp  \
    $(SRCDIR)/tool_bar.cpp          \
    $(SRCDIR)/gui_scale.cpp         \
    $(SRCDIR)/gui_widgets.cpp       \
    $(SRCDIR)/project_tree.cpp      \
    $(SRCDIR)/dir_watch.cpp         \
    $(SRCDIR)/build_watch.cpp       \
    $(SRCDIR)/app_identity.cpp      \
    $(SRCDIR)/bench.cpp             \
    $(SRCDIR)/gui_prefs.cpp         \
    $(SRCDIR)/board_window.cpp      \
    $(SRCDIR)/activity_window.cpp   \
    $(SRCDIR)/reports_window.cpp    \
    $(SRCDIR)/docs_catalog.cpp      \
    $(SRCDIR)/docs_view.cpp         \
    $(SRCDIR)/usage_view.cpp        \
    $(SRCDIR)/schedule_window.cpp   \
    $(SRCDIR)/role_dialog.cpp       \
    $(SRCDIR)/avatar.cpp            \
    $(SRCDIR)/avatar_picker.cpp     \
    $(SRCDIR)/name_gen.cpp          \
    $(SRCDIR)/gui_views.cpp         \
    $(SRCDIR)/settings_dialog.cpp   \
    $(SRCDIR)/chat_window.cpp       \
    $(SRCDIR)/chat_tab_find.cpp  \
    $(SRCDIR)/chat_window_sessions.cpp \
    $(SRCDIR)/chat_window_prefs.cpp \
    $(SRCDIR)/app_main_gui.cpp

# NOTE: reports.cpp is deliberately NOT here. Like board.cpp it is pure
# model code behind #ifdef __HAIKU__, so the CLI links it too and the
# Report tool works in the terminal build.
_ALL_SRCS := $(wildcard $(SRCDIR)/*.cpp)
SRCS := $(filter-out $(GUI_ONLY_SRCS), $(_ALL_SRCS))
OBJS := $(patsubst $(SRCDIR)/%.cpp,$(BUILDDIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

PREFIX  ?= /boot/system/non-packaged
BINDIR  ?= $(PREFIX)/bin
APPSDIR ?= $(PREFIX)/apps
MANDIR  ?= $(PREFIX)/documentation/man/man1
DATADIR ?= $(PREFIX)/data/claude-cli
# The GUI reads syntax-highlight styles/languages from here at runtime
# (see code_styler.cpp FindDefaultTheme / FindLanguagesDir).
GUI_DATADIR ?= $(PREFIX)/data/claude-gui

# Haiku vector icon stamped onto the installed binary via
# `addattr … BEOS:ICON`. Optional: if the file is missing or
# we're not on Haiku (no addattr), the stamp step is skipped
# with a dim note. Generated from assets/claude-icon.svg via
# Icon-O-Matic — see the comment block in the SVG.
ICON_HVIF ?= assets/claude-icon.hvif
APP_SIG   ?= application/x-vnd.Microgeni-claude-cli

PKG_NAME    ?= claude_cli
# Single source of truth for the marketing version: the top-level VERSION
# file. CI overrides PKG_VERSION with the git tag (leading "v" stripped);
# locally it defaults to VERSION so the Makefile, the .hpkg, and the compiled
# binary's config::kVersion can never drift apart.
PKG_VERSION ?= $(strip $(shell cat VERSION 2>/dev/null))
PKG_BUILD   ?= 1
PKG_ARCH    ?= $(ARCH)
# The vendor is a property of the repository the package is published to:
# package_repo refuses a package whose vendor differs from the repo's own.
# Microgeni AB for our own repo and direct installs; HaikuPortsPi (arm64)
# needs PKG_VENDOR="Haiku Pi Project".
PKG_VENDOR  ?= Microgeni AB
PKG_STAGE   := $(BUILDDIR)/pkg

# .PackageInfo token expansion.
#
# The dependency set is a property of the *architecture*, not of the GUI:
# the native build links everything dynamically against HaikuPorts packages,
# while the arm64 cross build statically links libcurl/libedit/OpenSSL/
# yaml-cpp (no arm64 HaikuPorts repo exists) and so needs only ncurses and
# zlib. libtracker/libbe/libnetwork come from the haiku package itself.
#
# ca_root_certificates is required explicitly on arm64: the CA bundle is a
# hard runtime requirement for TLS (libcurl has the path compiled in), and
# the arm64 Haiku image does not ship it. On x86_64 it arrives transitively
# via HaikuPorts' curl, but static linking severs that chain.
#
# lib:libstdc++ is required on arm64 because the C++ runtime is linked
# dynamically (GCC_SYSLIBS); 6.0.32 is what the image's gcc_syslibs provides.
ifeq ($(ARCH),arm64)
PKG_REQUIRES := haiku >= r1~beta5\n\tca_root_certificates\n\tlib:libncursesw\n\tlib:libz\n\tlib:libstdc++ >= 6.0.32
else
PKG_REQUIRES := haiku >= r1~beta5\n\tca_root_certificates\n\tlib:libcurl\n\tlib:libcrypto >= 3\n\tlib:libssl >= 3\n\tlib:libedit\n\tlib:libyaml_cpp
endif

# Whether the GUI ships is independent of the above.
ifeq ($(BUILD_GUI),no)
PKG_SUMMARY        := Native Claude client for Haiku OS (CLI)
PKG_PROVIDES_EXTRA :=
else
PKG_SUMMARY        := Native Claude client for Haiku OS (CLI + GUI)
PKG_PROVIDES_EXTRA := \tapp:Claude = $(PKG_VERSION)-$(PKG_BUILD)
endif

# Compile the marketing version into the binary from the same PKG_VERSION,
# so config::kVersion always matches the package that shipped it.
CXXFLAGS += -DCCH_VERSION='"$(PKG_VERSION)"'

PKG_FILE    := $(BUILDDIR)/$(PKG_NAME)-$(PKG_VERSION)-$(PKG_BUILD)-$(PKG_ARCH).hpkg

.PHONY: all gui clean install install-gui package release lint security check test test-unit version-check

all: $(BIN)

# GUI target (Haiku only — links libbe) ────────────────────────────────────
# The GUI reuses all the core logic modules from src/ but substitutes the
# terminal-specific files (main, session, repl, tui, commands, stats,
# terminal_sink, telegram) for the BeAPI front-end files.
#
# The binary is named "Claude" (capitalized, no hyphen) to follow Haiku's
# application naming convention (StyledEdit, Terminal, Tracker). The CLI
# binary stays lowercase "claude". The app signature is an internal MIME
# identifier and is intentionally left stable across the rename.
GUI_BIN     := $(BUILDDIR)/Claude
GUI_APP_SIG ?= application/x-vnd.Microgeni-claude-gui
# The identity a BUILT binary carries. The dev build (build/) is a separate
# application so it can run beside the installed one without being
# mistaken for it (docs/DEV_RELOAD_PLAN.md item 10); a release build is the
# product. Whatever is installed or packaged is re-stamped with
# GUI_APP_SIG regardless — see install-gui and package.
GUI_DEV_APP_SIG ?= $(GUI_APP_SIG)-dev
ifeq ($(MODE),release)
GUI_BUILD_SIG  := $(GUI_APP_SIG)
GUI_BUILD_NAME := Claude
else
GUI_BUILD_SIG  := $(GUI_DEV_APP_SIG)
GUI_BUILD_NAME := Claude (dev)
endif

# Modules shared between CLI and GUI (core logic, no terminal UI).
GUI_CORE_SRCS := \
    $(SRCDIR)/api.cpp         \
    $(SRCDIR)/agents.cpp      \
    $(SRCDIR)/commands.cpp    \
    $(SRCDIR)/config.cpp      \
    $(SRCDIR)/diagnostics.cpp \
    $(SRCDIR)/draft_editor.cpp \
    $(SRCDIR)/editor_integration.cpp \
    $(SRCDIR)/hooks.cpp       \
    $(SRCDIR)/history_util.cpp \
    $(SRCDIR)/image_util.cpp  \
    $(SRCDIR)/learn.cpp       \
    $(SRCDIR)/mcp.cpp         \
    $(SRCDIR)/md_text.cpp     \
    $(SRCDIR)/models.cpp      \
    $(SRCDIR)/notify.cpp      \
    $(SRCDIR)/oauth.cpp       \
    $(SRCDIR)/paths.cpp       \
    $(SRCDIR)/skill_review.cpp \
    $(SRCDIR)/skills.cpp      \
    $(SRCDIR)/sse_parser.cpp  \
    $(SRCDIR)/stats.cpp       \
    $(SRCDIR)/subagent.cpp    \
    $(SRCDIR)/telegram_text.cpp \
    $(SRCDIR)/transcript_export.cpp \
    $(SRCDIR)/turn_queue.cpp  \
    $(SRCDIR)/turn_lock.cpp   \
    $(SRCDIR)/tools.cpp       \
    $(SRCDIR)/usage.cpp

# Vendored tab widget (Genio / WebPositive2 lineage — see src/gtab/README.md).
# GUI-only, and in a subdirectory so the CLI wildcard ($(SRCDIR)/*.cpp)
# cannot pick it up.
GTAB_SRCS := \
    $(SRCDIR)/gtab/GTab.cpp         \
    $(SRCDIR)/gtab/GTabView.cpp     \
    $(SRCDIR)/gtab/TabsContainer.cpp

# GUI-specific front-end files.
GUI_FRONT_SRCS := \
    $(SRCDIR)/tui.cpp               \
    $(SRCDIR)/code_styler.cpp       \
    $(SRCDIR)/md_renderer.cpp       \
    $(SRCDIR)/syntax_highlight.cpp  \
    $(SRCDIR)/gui_stubs.cpp         \
    $(SRCDIR)/gui_sink.cpp          \
    $(SRCDIR)/gui_scale.cpp         \
    $(SRCDIR)/gui_widgets.cpp       \
    $(SRCDIR)/project_tree.cpp      \
    $(SRCDIR)/dir_watch.cpp         \
    $(SRCDIR)/build_watch.cpp       \
    $(SRCDIR)/app_identity.cpp      \
    $(SRCDIR)/bench.cpp             \
    $(SRCDIR)/gui_prefs.cpp         \
    $(SRCDIR)/board_window.cpp      \
    $(SRCDIR)/activity_window.cpp   \
    $(SRCDIR)/role_dialog.cpp       \
    $(SRCDIR)/avatar.cpp            \
    $(SRCDIR)/avatar_picker.cpp     \
    $(SRCDIR)/name_gen.cpp          \
    $(SRCDIR)/gui_views.cpp         \
    $(SRCDIR)/settings_dialog.cpp   \
    $(SRCDIR)/session_store.cpp     \
    $(SRCDIR)/team.cpp              \
    $(SRCDIR)/board.cpp             \
    $(SRCDIR)/schedule.cpp          \
    $(SRCDIR)/reports.cpp           \
    $(SRCDIR)/reports_window.cpp    \
    $(SRCDIR)/docs_catalog.cpp      \
    $(SRCDIR)/docs_view.cpp         \
    $(SRCDIR)/usage_view.cpp        \
    $(SRCDIR)/schedule_window.cpp   \
    $(SRCDIR)/chat_session.cpp      \
    $(SRCDIR)/chat_tab_view.cpp     \
    $(SRCDIR)/telegram.cpp          \
    $(SRCDIR)/tool_bar.cpp          \
    $(SRCDIR)/chat_window.cpp       \
    $(SRCDIR)/chat_tab_find.cpp  \
    $(SRCDIR)/chat_window_sessions.cpp \
    $(SRCDIR)/chat_window_prefs.cpp \
    $(SRCDIR)/app_main_gui.cpp

GUI_SRCS := $(GUI_CORE_SRCS) $(GUI_FRONT_SRCS) $(GTAB_SRCS)
GUI_OBJS := $(patsubst $(SRCDIR)/%.cpp,$(BUILDDIR)/gui_%.o,$(GUI_SRCS))
GUI_DEPS := $(GUI_OBJS:.o=.d)

ifeq ($(ARCH),arm64)

# Cross build. yaml-cpp comes from the staged prefix as a static archive.
# The private Haiku headers must come from the *source tree* — `findpaths`
# would return the host's x86_64 headers and silently poison the build.
# libshared.a / libtracker.so aren't in the cross sysroot, so point the
# linker at the kits directory of the arm64 build tree.
YAMLCPP_CFLAGS := -I$(ARM64_DEPS)/include
YAMLCPP_LIBS   := $(ARM64_DEPS)/lib/libyaml-cpp.a
GUI_PRIVATE_INCLUDES := -I$(HAIKU_SRC)/headers/private/shared \
                        -I$(HAIKU_SRC)/headers/private/interface
GUI_EXTRA_LIBS := -L$(CROSS_SYSROOT)/develop/lib \
                  -L$(ARM64_KITS)/shared -L$(ARM64_KITS)/tracker \
                  -lncursesw -lz

else

YAMLCPP_CFLAGS := $(shell $(PKG_CONFIG) --cflags yaml-cpp 2>/dev/null)
YAMLCPP_LIBS   := $(shell $(PKG_CONFIG) --libs   yaml-cpp 2>/dev/null || echo -lyaml-cpp)
GUI_PRIVATE_INCLUDES := $(shell findpaths -e B_FIND_PATH_HEADERS_DIRECTORY private/shared 2>/dev/null | sed 's/^/-I/') \
                        $(shell findpaths -e B_FIND_PATH_HEADERS_DIRECTORY private/interface 2>/dev/null | sed 's/^/-I/')
GUI_EXTRA_LIBS :=

endif

# Same compile flags as the CLI + libbe headers + yaml-cpp.
# Private Haiku headers (BPrivate::BToolBar lives in private/shared) are
# added so the Genio-style ToolBar compiles; libshared provides the symbol.
GUI_CXXFLAGS := $(CXXFLAGS) $(YAMLCPP_CFLAGS) $(GUI_PRIVATE_INCLUDES) \
                -I$(SRCDIR)/gtab
GUI_LIBS     := $(CURL_LIBS) $(OPENSSL_LIBS) $(YAMLCPP_LIBS) \
                -pthread -lbe -lshared -lcolumnlistview -lnetwork -ltracker -ltranslation $(GUI_EXTRA_LIBS)

# ---------------------------------------------------------------------------
# Application resources (Haiku)
# ---------------------------------------------------------------------------
# The signature, flags, version and icon must live in the binary as real
# resources, not only as BFS attributes: BAppFileInfo reads resources, and
# attributes are lost the moment the file is copied by anything that does
# not preserve them (install(1), zip, git, an HTTP download). We therefore
# do both — xres for resources, addattr for the attributes Tracker uses to
# render the file in place.
GUI_RDEF_IN := assets/claude-gui.rdef.in
GUI_RDEF    := $(BUILDDIR)/claude-gui.rdef
GUI_RSRC    := $(BUILDDIR)/claude-gui.rsrc

# VERSION ("1.16.0") split for the rdef's app_version block. Missing
# components default to 0, so a two-part "1.17" still compiles.
VER_MAJOR  := $(or $(word 1,$(subst ., ,$(PKG_VERSION))),0)
VER_MIDDLE := $(or $(word 2,$(subst ., ,$(PKG_VERSION))),0)
VER_MINOR  := $(or $(word 3,$(subst ., ,$(PKG_VERSION))),0)

# $(call stamp-gui-resources,<binary>,<signature>,<name>) — compile the rdef
# (with that app_signature and short_info name) and merge it, plus
# the HVIF icon, into <binary>. Silently skipped where rc/xres do not exist
# (i.e. the macOS prototype build), since the GUI is Haiku-only anyway.
#
# NOTE: `xres -o` *replaces* the output file's entire resource section with
# whatever that single invocation accumulates — it does not read what is
# already there. The rdef resources and the icon therefore have to be added
# in one command; two calls would leave only the second one's resources.
define stamp-gui-resources
	@if command -v rc >/dev/null 2>&1 && command -v xres >/dev/null 2>&1; then \
	    echo "  generating $(GUI_RDEF) (version $(PKG_VERSION))"; \
	    sed -e 's/@MAJOR@/$(VER_MAJOR)/g'   \
	        -e 's/@MIDDLE@/$(VER_MIDDLE)/g' \
	        -e 's/@MINOR@/$(VER_MINOR)/g'   \
	        -e 's/@VERSION@/$(PKG_VERSION)/g' \
	        -e 's|@APP_SIG@|$(2)|g' \
	        -e 's|@APP_NAME@|$(3)|g' \
	        $(GUI_RDEF_IN) > $(GUI_RDEF); \
	    rc -o $(GUI_RSRC) $(GUI_RDEF); \
	    echo "  merging resources into $(1)"; \
	    if [ -f "$(ICON_HVIF)" ]; then \
	        xres -o "$(1)" $(GUI_RSRC) -a 'VICN:101:BEOS:ICON' "$(ICON_HVIF)"; \
	    else \
	        xres -o "$(1)" $(GUI_RSRC); \
	    fi; \
	    command -v mimeset >/dev/null 2>&1 && mimeset -f "$(1)" || true; \
	else \
	    echo "  (skipping resource merge — no rc/xres)"; \
	fi
endef

# $(call stamp-gui-attributes,<binary>,<signature>) — the BFS attributes Tracker reads
# to draw the file. Resources cover the copied-binary case; these cover the
# in-place case and cost nothing.
define stamp-gui-attributes
	@if command -v addattr >/dev/null 2>&1; then \
	    if [ -f "$(ICON_HVIF)" ]; then \
	        echo "  stamping BEOS:ICON on $(1)"; \
	        addattr -t "'VICN'" -f "$(ICON_HVIF)" BEOS:ICON "$(1)"; \
	    fi; \
	    echo "  stamping BEOS:APP_SIG = $(2)"; \
	    addattr -t mime BEOS:APP_SIG "$(2)" "$(1)"; \
	fi
endef

$(BUILDDIR)/gui_%.o: $(SRCDIR)/%.cpp | $(BUILDDIR)
	@mkdir -p $(@D)
	$(CXX) $(GUI_CXXFLAGS) -MMD -MP -MF $(@:.o=.d) -c -o $@ $<

# Vendored tab widget: compiled with -Wunused-parameter suppressed.
# Upstream (Genio/WP2) does not build with -Wextra, and its 41 unused-parameter
# warnings would otherwise drown out warnings from our own code. This rule wins
# over the generic gui_%.o rule above because GNU make prefers the pattern with
# the shorter stem ("GTab" beats "gtab/GTab").
$(BUILDDIR)/gui_gtab/%.o: $(SRCDIR)/gtab/%.cpp | $(BUILDDIR)
	@mkdir -p $(@D)
	$(CXX) $(GUI_CXXFLAGS) -Wno-unused-parameter -MMD -MP -MF $(@:.o=.d) -c -o $@ $<

$(GUI_BIN): $(GUI_OBJS) $(GUI_RDEF_IN) | $(BUILDDIR)
	$(CXX) $(LDFLAGS) -o $@ $(GUI_OBJS) $(GUI_LIBS)
	$(call stamp-gui-resources,$@,$(GUI_BUILD_SIG),$(GUI_BUILD_NAME))
	$(call stamp-gui-attributes,$@,$(GUI_BUILD_SIG))

-include $(GUI_DEPS)

.PHONY: gui
gui: $(GUI_BIN)

# Install the GUI as a native Haiku application. The binary goes into
# the apps directory (so the Deskbar's app menu and Tracker pick it up),
# and the syntax-highlight style/language data is copied to the runtime
# location code_styler.cpp looks for. Haiku-only — the GUI itself only
# builds there. Run `make gui` first (or it builds via the dependency).
install-gui: $(GUI_BIN)
	install -d "$(DESTDIR)$(APPSDIR)"
	@# Install beside the target under a temporary name, finish it there,
	@# then rename it into place. rename() swaps the directory entry in one
	@# step, so the path is never missing or half-written, and the new file
	@# already carries its icon, signature and MIME type when Deskbar or
	@# Tracker first sees it. A running Claude keeps its own (old) file.
	@# Measured on Haiku (docs/DEV_RELOAD_PLAN.md §5): writing a running
	@# executable in place is NOT refused, so never `cp` over it.
	install -m 755 "$(GUI_BIN)" "$(DESTDIR)$(APPSDIR)/.Claude.new"
	@# The installed app is the product whatever build it came from: give
	@# the copy the real signature and name (resources AND attributes).
	$(call stamp-gui-resources,$(DESTDIR)$(APPSDIR)/.Claude.new,$(GUI_APP_SIG),Claude)
	$(call stamp-gui-attributes,$(DESTDIR)$(APPSDIR)/.Claude.new,$(GUI_APP_SIG))
	@if command -v mimeset >/dev/null 2>&1; then \
	    mimeset -f "$(DESTDIR)$(APPSDIR)/.Claude.new"; \
	fi
	mv -f "$(DESTDIR)$(APPSDIR)/.Claude.new" "$(DESTDIR)$(APPSDIR)/Claude"
	@echo "  installing GUI style data to $(GUI_DATADIR)"
	install -d "$(DESTDIR)$(GUI_DATADIR)/styles"
	install -d "$(DESTDIR)$(GUI_DATADIR)/languages"
	@if [ -d assets/data/styles ]; then \
	    install -m 644 assets/data/styles/* "$(DESTDIR)$(GUI_DATADIR)/styles/" 2>/dev/null || true; \
	fi
	@if [ -d assets/data/languages ]; then \
	    install -m 644 assets/data/languages/* "$(DESTDIR)$(GUI_DATADIR)/languages/" 2>/dev/null || true; \
	fi
	@# The team template, from which a project with no team gets one when
	@# the user switches it to Team mode. Under DATADIR (claude-cli), not
	@# GUI_DATADIR: paths::TemplateDir resolves it for whichever front end
	@# asks, and the user's own copy in the config directory wins over it.
	@echo "  installing team template to $(DATADIR)/templates/team"
	install -d "$(DESTDIR)$(DATADIR)/templates/team/agents"
	install -m 644 templates/team/roster "$(DESTDIR)$(DATADIR)/templates/team/roster"
	install -m 644 templates/team/agents/*.md "$(DESTDIR)$(DATADIR)/templates/team/agents/"
	@echo "  installed: $(APPSDIR)/Claude"

# Run the dev GUI in a profile of its own, so it cannot rewrite the
# installed app's window layout (gui_prefs.msg), sessions or credentials.
# paths::ConfigDir() honours CLAUDE_CONFIG_DIR, and so does everything
# built on it. Both apps may run at once: B_SINGLE_LAUNCH is per file.
#
# The profile starts empty and logs in on its own. Copying
# credentials.json across would leave two apps holding one refresh token,
# and the first to refresh would sign the other out.
DEV_CONFIG_DIR ?= $(HOME)/config/settings/claude-cli-dev

.PHONY: run-dev
run-dev: $(GUI_BIN) $(BIN)
	@# B_SINGLE_LAUNCH is per executable file: launching build/Claude while
	@# one is already running hands our argv to THAT instance and exits —
	@# and it may be running on the real profile. Refuse rather than
	@# silently not isolating anything (measured 2026-09-29).
	@if ps | grep -q "^[^ ]*$(GUI_BIN) \|^[^ ]*$(GUI_BIN)$$"; then \
	    echo "run-dev: $(GUI_BIN) is already running; a second launch would"; \
	    echo "         join it, ignoring the dev profile. Quit it first."; \
	    exit 1; \
	fi
	@mkdir -p "$(DEV_CONFIG_DIR)"
	@if [ ! -f "$(DEV_CONFIG_DIR)/credentials.json" ] && [ -z "$$ANTHROPIC_API_KEY" ]; then \
	    echo "run-dev: the dev profile has no credentials yet. Once:"; \
	    echo "    CLAUDE_CONFIG_DIR=$(DEV_CONFIG_DIR) $(BIN) login"; \
	fi
	@echo "run-dev: profile $(DEV_CONFIG_DIR)"
	CLAUDE_CONFIG_DIR="$(DEV_CONFIG_DIR)" "$(GUI_BIN)"

# Optimized build in a separate directory so it doesn't invalidate
# incremental dev builds. Reinvokes make with MODE=release.
release:
	@$(MAKE) --no-print-directory MODE=release all

$(BIN): $(OBJS) | $(BUILDDIR)
	$(CXX) $(LDFLAGS) -o $@ $^ $(LIBS)
	@if command -v addattr >/dev/null 2>&1; then \
	    if [ -f "$(ICON_HVIF)" ]; then \
	        echo "  stamping BEOS:ICON from $(ICON_HVIF)"; \
	        addattr -t "'VICN'" -f "$(ICON_HVIF)" BEOS:ICON "$@"; \
	    fi; \
	    echo "  stamping BEOS:APP_SIG = $(APP_SIG)"; \
	    addattr -t mime BEOS:APP_SIG "$(APP_SIG)" "$@"; \
	fi

$(BUILDDIR)/%.o: $(SRCDIR)/%.cpp | $(BUILDDIR)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -MMD -MP -c -o $@ $<

$(BUILDDIR):
	mkdir -p $@

clean:
	rm -rf build build-release build-arm64 build-release-arm64

install: $(BIN)
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 $(BIN) $(DESTDIR)$(BINDIR)/claude
	install -d $(DESTDIR)$(MANDIR)
	install -m 644 docs/claude.1 $(DESTDIR)$(MANDIR)/claude.1
	@if [ -f "$(ICON_HVIF)" ]; then \
	    echo "  installing icon to $(DATADIR)/icon.hvif"; \
	    install -d "$(DESTDIR)$(DATADIR)"; \
	    install -m 644 "$(ICON_HVIF)" "$(DESTDIR)$(DATADIR)/icon.hvif"; \
	fi
	@if command -v addattr >/dev/null 2>&1; then \
	    if [ -f "$(ICON_HVIF)" ]; then \
	        echo "  stamping BEOS:ICON from $(ICON_HVIF)"; \
	        addattr -t "'VICN'" -f "$(ICON_HVIF)" BEOS:ICON "$(DESTDIR)$(BINDIR)/claude"; \
	    fi; \
	    echo "  stamping BEOS:APP_SIG = $(APP_SIG)"; \
	    addattr -t mime BEOS:APP_SIG "$(APP_SIG)" "$(DESTDIR)$(BINDIR)/claude"; \
	else \
	    echo "  (skipping icon/sig stamp — no addattr)"; \
	fi

# Build a Haiku HPKG. Requires Haiku's `package` tool.
package: $(PKG_FILE)

# One HPKG normally ships both front-ends: the CLI binary (bin/claude) and
# the GUI app (apps/Claude) plus the GUI's syntax-highlight data. On cross
# builds where the GUI can't be built (BUILD_GUI=no) the package is CLI-only.
ifeq ($(BUILD_GUI),no)
PKG_BIN_DEPS := $(BIN)
else
PKG_BIN_DEPS := $(BIN) $(GUI_BIN)
endif

$(PKG_FILE): $(PKG_BIN_DEPS) .PackageInfo.in docs/claude.1 | $(BUILDDIR)
	@command -v package >/dev/null 2>&1 || { \
	    echo "error: 'package' command not found — HPKG build requires Haiku."; \
	    exit 1; \
	}
	rm -rf "$(PKG_STAGE)"
	mkdir -p "$(PKG_STAGE)/bin" \
	         "$(PKG_STAGE)/documentation/man/man1" \
	         "$(PKG_STAGE)/documentation/packages/claude-cli"
	@if [ "$(BUILD_GUI)" != "no" ]; then \
	    mkdir -p "$(PKG_STAGE)/apps" \
	             "$(PKG_STAGE)/data/claude-gui/styles" \
	             "$(PKG_STAGE)/data/claude-gui/languages"; \
	fi
	cp "$(BIN)"      "$(PKG_STAGE)/bin/claude"
	@if [ -f "$(GUI_BIN)" ]; then cp "$(GUI_BIN)" "$(PKG_STAGE)/apps/Claude"; \
	 else echo "  (GUI not built for $(ARCH) — packaging CLI only)"; fi
ifneq ($(BUILD_GUI),no)
	@# A dev-mode build carries the dev identity; the package ships the
	@# product, so its copy is re-stamped (item 10, DEV_RELOAD_PLAN.md).
	$(call stamp-gui-resources,$(PKG_STAGE)/apps/Claude,$(GUI_APP_SIG),Claude)
endif
	cp docs/claude.1  "$(PKG_STAGE)/documentation/man/man1/claude.1"
	@# The team template ships with the package, so a fresh install can
	@# give a project a team (paths::TemplateDir).
	mkdir -p "$(PKG_STAGE)/data/claude-cli/templates/team/agents"
	cp templates/team/roster "$(PKG_STAGE)/data/claude-cli/templates/team/roster"
	cp templates/team/agents/*.md "$(PKG_STAGE)/data/claude-cli/templates/team/agents/"
	cp CHANGELOG.md   "$(PKG_STAGE)/documentation/packages/claude-cli/CHANGELOG.md"
	cp README.md      "$(PKG_STAGE)/documentation/packages/claude-cli/ReadMe.md"
	@# GUI syntax-highlight data (styles + languages).
	@if [ -d assets/data/styles ]; then \
	    cp assets/data/styles/*    "$(PKG_STAGE)/data/claude-gui/styles/"    2>/dev/null || true; \
	fi
	@if [ -d assets/data/languages ]; then \
	    cp assets/data/languages/* "$(PKG_STAGE)/data/claude-gui/languages/" 2>/dev/null || true; \
	fi
	@if [ -f "$(ICON_HVIF)" ]; then \
	    echo "  staging icon to data/claude-cli/icon.hvif"; \
	    mkdir -p "$(PKG_STAGE)/data/claude-cli"; \
	    cp "$(ICON_HVIF)" "$(PKG_STAGE)/data/claude-cli/icon.hvif"; \
	fi
	@if command -v addattr >/dev/null 2>&1; then \
	    if [ -f "$(ICON_HVIF)" ]; then \
	        echo "  stamping BEOS:ICON onto staged binaries"; \
	        addattr -t "'VICN'" -f "$(ICON_HVIF)" BEOS:ICON "$(PKG_STAGE)/bin/claude"; \
	        [ -f "$(PKG_STAGE)/apps/Claude" ] && \
	            addattr -t "'VICN'" -f "$(ICON_HVIF)" BEOS:ICON "$(PKG_STAGE)/apps/Claude" || true; \
	    fi; \
	    echo "  stamping BEOS:APP_SIG (cli=$(APP_SIG), gui=$(GUI_APP_SIG))"; \
	    addattr -t mime BEOS:APP_SIG "$(APP_SIG)"     "$(PKG_STAGE)/bin/claude"; \
	    [ -f "$(PKG_STAGE)/apps/Claude" ] && \
	        addattr -t mime BEOS:APP_SIG "$(GUI_APP_SIG)" "$(PKG_STAGE)/apps/Claude" || true; \
	fi
	sed -e 's/@VERSION@/$(PKG_VERSION)/g' \
	    -e 's/@BUILD@/$(PKG_BUILD)/g' \
	    -e 's/@ARCH@/$(PKG_ARCH)/g' \
	    -e 's|@VENDOR@|$(PKG_VENDOR)|g' \
	    -e 's|@SUMMARY@|$(PKG_SUMMARY)|g' \
	    -e 's|@PROVIDES_EXTRA@|$(PKG_PROVIDES_EXTRA)|g' \
	    -e 's|@REQUIRES@|\t$(PKG_REQUIRES)|g' \
	    .PackageInfo.in > "$(PKG_STAGE)/.PackageInfo"
	rm -f "$(PKG_FILE)"
	package create -C "$(PKG_STAGE)" "$(PKG_FILE)"
	@echo
	@echo "Created: $(PKG_FILE)"
	@ls -l "$(PKG_FILE)"

-include $(DEPS)

# ---------------------------------------------------------------------------
# Static analysis
# ---------------------------------------------------------------------------

# cppcheck — fast, low-noise static analysis.
# Checks warning + performance + portability categories.
# Suppressed:
#   missingIncludeSystem  — system headers not available to cppcheck
#   unusedFunction        — public API called across translation units
#   knownConditionTrueFalse — defensive guards cppcheck proves redundant
#   variableScope         — lambda-capture variables flagged incorrectly
#   useStlAlgorithm       — style preference, not a bug
#   unmatchedSuppression  — fired when a suppression is never triggered
#                           (happens on non-Haiku builds missing BFS code)
# ── Tests ───────────────────────────────────────────────────────────────────
# `make test-unit` compiles and runs the doctest-based unit tests in
# tests/unit/. These cover the pure-logic modules (no BeAPI, no network) so
# they build and run on every target, including the macOS/nix dev shell.
#
# `make test` runs the unit tests and then the functional suite in
# ci_scripts/test.sh against the freshly built CLI binary. This is the target
# CLAUDE.md and the release checklist refer to.
UNIT_BUILDDIR := $(BUILDDIR)/unit
UNIT_CXXFLAGS := $(CXXSTD) $(WARN) -O1 -Itests/unit

$(UNIT_BUILDDIR):
	mkdir -p $(UNIT_BUILDDIR)

# Visual harness for the terminal transcript grammar. Not part of
# `make test` — it has no assertions; it exists so the glyph rows,
# rules and emoji widths can be eyeballed in a real terminal without
# spending an API call. Links src/cli_layout.cpp alone, which is only
# possible because that module has no dependency on the TUI layer.
.PHONY: layout-demo
layout-demo: $(BUILDDIR)/layout-demo
	@echo "built $(BUILDDIR)/layout-demo — run it in a real Terminal"

$(BUILDDIR)/layout-demo: tests/visual/cli_layout_demo.cpp src/cli_layout.cpp \
        src/cli_layout.h src/md_text.cpp | $(BUILDDIR)
	$(CXX) $(CXXSTD) $(WARN) -O1 -o $@ \
	    tests/visual/cli_layout_demo.cpp src/cli_layout.cpp src/md_text.cpp

# Does streamed output from a worker thread disturb a line being edited
# by libedit? This is the question that decides whether the async-turn
# refactor is viable - it already defeated one implementation (e502699).
# Links the real CLI objects minus main.o so it exercises the actual
# frame, ReadMessage() and OutputLock rather than a mock-up.
.PHONY: race-probe
race-probe: $(BUILDDIR)/race-probe
	@echo "built $(BUILDDIR)/race-probe - run it in a real Terminal"
	@echo "  ./build/race-probe            # with OutputLock"
	@echo "  ./build/race-probe --no-lock  # control"
	@echo "  ./build/race-probe --quiet    # baseline, no streaming"

$(BUILDDIR)/race-probe: tests/visual/libedit_race_probe.cpp \
        $(filter-out $(BUILDDIR)/main.o,$(OBJS)) | $(BUILDDIR)
	$(CXX) $(CXXFLAGS) -o $@ tests/visual/libedit_race_probe.cpp \
	    $(filter-out $(BUILDDIR)/main.o,$(OBJS)) $(LIBS)

# Measures each tool glyph's real column advance by querying the cursor# position, and diffs that against md::DisplayCols(). Needs a real
# terminal; see the file header. Links the pure md_text.cpp only.
.PHONY: glyph-probe
glyph-probe: $(BUILDDIR)/glyph-probe
	@echo "built $(BUILDDIR)/glyph-probe — run it in a real Terminal"

$(BUILDDIR)/glyph-probe: tests/visual/glyph_width_probe.cpp src/md_text.cpp \
        src/md_text.h | $(BUILDDIR)
	$(CXX) $(CXXSTD) $(WARN) -O1 -o $@ \
	    tests/visual/glyph_width_probe.cpp src/md_text.cpp

# md_text unit test — links only the pure md_text.cpp translation unit.
$(UNIT_BUILDDIR)/md_text_test: tests/unit/md_text_test.cpp src/md_text.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ tests/unit/md_text_test.cpp src/md_text.cpp

# Telegram message-splitting rules (UTF-8 boundaries, length budget, code
# fences). telegram_text.cpp has no dependencies, which is why the logic
# lives there rather than inside the libcurl-bound telegram.cpp.
$(UNIT_BUILDDIR)/telegram_text_test: tests/unit/telegram_text_test.cpp \
        src/telegram_text.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/telegram_text_test.cpp src/telegram_text.cpp

# Prepared-compaction band policy and splice boundary. Pure json/string
# logic, deliberately kept out of session.cpp so it can be tested without
# a network client or a background thread.
$(UNIT_BUILDDIR)/prepared_compaction_test: \
        tests/unit/prepared_compaction_test.cpp \
        src/prepared_compaction.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -o $@ \
	    tests/unit/prepared_compaction_test.cpp src/prepared_compaction.cpp

# The prepared-compaction state machine: pass gating, stale-result
# handling, failure recovery and abandonment. api::SendConversation is
# stubbed inside the test, which keeps the API client and libcurl out of
# the link while still exercising the real thread and mutex.
$(UNIT_BUILDDIR)/compaction_pass_test: tests/unit/compaction_pass_test.cpp \
        src/compaction_pass.cpp src/prepared_compaction.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -I$(SRCDIR) -pthread -o $@ \
	    tests/unit/compaction_pass_test.cpp src/compaction_pass.cpp \
	    src/prepared_compaction.cpp

# sse_parser unit test — links the pure sse_parser.cpp translation unit.
# nlohmann/json headers come from pkg-config (JSON_CFLAGS).
$(UNIT_BUILDDIR)/sse_parser_test: tests/unit/sse_parser_test.cpp src/sse_parser.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -o $@ \
	    tests/unit/sse_parser_test.cpp src/sse_parser.cpp

# history_util unit test — links the pure history_util.cpp translation unit.
$(UNIT_BUILDDIR)/history_util_test: tests/unit/history_util_test.cpp src/history_util.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -o $@ \
	    tests/unit/history_util_test.cpp src/history_util.cpp

# transcript_export unit test — links the pure transcript_export.cpp TU.
$(UNIT_BUILDDIR)/transcript_export_test: tests/unit/transcript_export_test.cpp \
        src/transcript_export.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -o $@ \
	    tests/unit/transcript_export_test.cpp src/transcript_export.cpp

# image_util unit test — links the pure image_util.cpp TU.
$(UNIT_BUILDDIR)/image_util_test: tests/unit/image_util_test.cpp \
        src/image_util.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -o $@ \
	    tests/unit/image_util_test.cpp src/image_util.cpp

# paths::SameProject — links the pure paths.cpp TU.
$(UNIT_BUILDDIR)/paths_project_test: tests/unit/paths_project_test.cpp \
        src/paths.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/paths_project_test.cpp src/paths.cpp

# The tech lead's default input (the doorway role speaks unless told
# not to). Pure TU + paths.cpp.
$(UNIT_BUILDDIR)/agents_input_test: tests/unit/agents_input_test.cpp \
        src/agents.cpp src/paths.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/agents_input_test.cpp src/agents.cpp src/paths.cpp

# The docs catalog — the Docs view's reading order. Pure TU, no BeAPI.
$(UNIT_BUILDDIR)/docs_catalog_test: tests/unit/docs_catalog_test.cpp \
        src/docs_catalog.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/docs_catalog_test.cpp src/docs_catalog.cpp

# team:: — <project>/.claude/team parsing and editing; pure TU + paths.cpp.
$(UNIT_BUILDDIR)/team_test: tests/unit/team_test.cpp src/team.cpp \
        src/paths.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/team_test.cpp src/team.cpp src/paths.cpp

# tools context / sandbox test — tools.cpp is not a pure TU (curl, mcp,
# skills, tui), so this links against the CLI object set minus main.o.
TOOLS_TEST_OBJS := $(filter-out $(BUILDDIR)/main.o,$(OBJS))
$(UNIT_BUILDDIR)/tools_context_test: tests/unit/tools_context_test.cpp \
        $(TOOLS_TEST_OBJS) tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/tools_context_test.cpp $(TOOLS_TEST_OBJS) $(LIBS)

$(UNIT_BUILDDIR)/bench_test: tests/unit/bench_test.cpp src/bench.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -pthread -I$(SRCDIR) -o $@ \
	    tests/unit/bench_test.cpp src/bench.cpp

# Links the real subagent.cpp the same way (it reaches api:: and tools::).
$(UNIT_BUILDDIR)/subagent_system_test: tests/unit/subagent_system_test.cpp \
        $(TOOLS_TEST_OBJS) tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/subagent_system_test.cpp $(TOOLS_TEST_OBJS) $(LIBS)

# cli_layout unit test — links src/cli_layout.cpp (dependency-free by
# design: no tui.h, no BeAPI) plus the pure md_text.cpp, whose
# DisplayCols() is the oracle the glyph-width invariant is checked
# against.
$(UNIT_BUILDDIR)/cli_layout_test: tests/unit/cli_layout_test.cpp src/cli_layout.cpp src/md_text.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/cli_layout_test.cpp src/cli_layout.cpp src/md_text.cpp

# path_drop unit test — the file-existence predicate is injected, so
# these assert the splitting logic against a fake filesystem.
$(UNIT_BUILDDIR)/path_drop_test: tests/unit/path_drop_test.cpp \
        src/path_drop.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/path_drop_test.cpp src/path_drop.cpp

# draft_editor unit test - pure state, so the escape-sequence handling
# is testable rather than only exercisable by hand.
$(UNIT_BUILDDIR)/draft_editor_test: tests/unit/draft_editor_test.cpp \
        src/draft_editor.cpp src/md_text.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/draft_editor_test.cpp src/draft_editor.cpp src/md_text.cpp

# owner_relay unit test — exercises the cross-thread hand-off, so it
# needs pthreads.
$(UNIT_BUILDDIR)/owner_relay_test: tests/unit/owner_relay_test.cpp \
        src/owner_relay.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -pthread -o $@ \
	    tests/unit/owner_relay_test.cpp src/owner_relay.cpp

# turn_queue unit test — pure state module, no tty.
$(UNIT_BUILDDIR)/turn_queue_test: tests/unit/turn_queue_test.cpp \
        src/turn_queue.cpp src/draft_editor.cpp src/md_text.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/turn_queue_test.cpp src/turn_queue.cpp \
	    src/draft_editor.cpp src/md_text.cpp

# input_sanitize unit test — pure string module, no libedit.
$(UNIT_BUILDDIR)/input_sanitize_test: tests/unit/input_sanitize_test.cpp \
        src/input_sanitize.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/input_sanitize_test.cpp src/input_sanitize.cpp

# utf8_input unit test — pure state, no libedit. Decides where one typed
# character ends, which is the off-by-one-prone half of the getc layer.
$(UNIT_BUILDDIR)/utf8_input_test: tests/unit/utf8_input_test.cpp \
        src/utf8_input.cpp src/utf8_input.h tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -o $@ \
	    tests/unit/utf8_input_test.cpp src/utf8_input.cpp

# TeeSink event fan-out and AsTerminalSink() forwarding. Header-only:
# TerminalSink is referenced but never constructed, so neither
# terminal_sink.cpp nor tui.cpp is needed in the link.
$(UNIT_BUILDDIR)/tee_sink_test: tests/unit/tee_sink_test.cpp \
        src/tee_sink.h src/terminal_sink.h src/output_sink.h \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/tee_sink_test.cpp

# TurnLock owns the session's history critical section. It depends on
# nothing but <mutex>/<condition_variable>, so the test links just the one
# translation unit — but it does spawn threads, hence -pthread.
$(UNIT_BUILDDIR)/turn_lock_test: tests/unit/turn_lock_test.cpp \
        src/turn_lock.cpp src/turn_lock.h tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -pthread -I$(SRCDIR) -o $@ \
	    tests/unit/turn_lock_test.cpp src/turn_lock.cpp

UNIT_BINS := $(UNIT_BUILDDIR)/md_text_test $(UNIT_BUILDDIR)/sse_parser_test \
             $(UNIT_BUILDDIR)/subagent_system_test \
             $(UNIT_BUILDDIR)/bench_test \
             $(UNIT_BUILDDIR)/cli_layout_test \
             $(UNIT_BUILDDIR)/input_sanitize_test \
             $(UNIT_BUILDDIR)/utf8_input_test \
             $(UNIT_BUILDDIR)/path_drop_test \
             $(UNIT_BUILDDIR)/turn_queue_test \
             $(UNIT_BUILDDIR)/owner_relay_test \
             $(UNIT_BUILDDIR)/draft_editor_test \
             $(UNIT_BUILDDIR)/history_util_test \
             $(UNIT_BUILDDIR)/transcript_export_test \
             $(UNIT_BUILDDIR)/image_util_test \
             $(UNIT_BUILDDIR)/paths_project_test \
             $(UNIT_BUILDDIR)/team_test \
             $(UNIT_BUILDDIR)/docs_catalog_test \
             $(UNIT_BUILDDIR)/agents_input_test \
             $(UNIT_BUILDDIR)/tools_context_test \
             $(UNIT_BUILDDIR)/telegram_text_test \
             $(UNIT_BUILDDIR)/tee_sink_test \
             $(UNIT_BUILDDIR)/turn_lock_test \
             $(UNIT_BUILDDIR)/prepared_compaction_test \
             $(UNIT_BUILDDIR)/compaction_pass_test

# GuiSink prompt/reply semaphore discipline (docs/TABS_PLAN.md §13.4a).
# Haiku-only: GuiSink uses BMessenger, so this needs libbe. The four
# api::/tools:: symbols it references are stubbed inside the test, which
# keeps the API client and tool registry out of the link.
ON_HAIKU := $(shell uname -s 2>/dev/null | grep -q Haiku && echo yes)
ifeq ($(ON_HAIKU),yes)
$(UNIT_BUILDDIR)/gui_sink_test: tests/unit/gui_sink_test.cpp src/gui_sink.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -I$(SRCDIR) -pthread -o $@ \
	    tests/unit/gui_sink_test.cpp src/gui_sink.cpp -lbe

UNIT_BINS += $(UNIT_BUILDDIR)/gui_sink_test

# Node monitoring. Exercises the real kernel node monitor against real
# files in /tmp — a mock would not prove the watch flags are right, which
# is the only part that is easy to get wrong.
$(UNIT_BUILDDIR)/dir_watch_test: tests/unit/dir_watch_test.cpp src/dir_watch.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -I$(SRCDIR) -pthread -o $@ \
	    tests/unit/dir_watch_test.cpp src/dir_watch.cpp -lbe

UNIT_BINS += $(UNIT_BUILDDIR)/dir_watch_test

# Clipboard contract. Asserts the round trip under the field name and type
# other Haiku applications read, since getting those wrong still commits
# successfully and simply cannot be pasted anywhere.
$(UNIT_BUILDDIR)/clipboard_test: tests/unit/clipboard_test.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/clipboard_test.cpp -lbe

UNIT_BINS += $(UNIT_BUILDDIR)/clipboard_test

# GUI preferences file format, including reading the pre-§12.5 flat layout.
$(UNIT_BUILDDIR)/gui_prefs_test: tests/unit/gui_prefs_test.cpp src/gui_prefs.cpp \
        src/paths.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/gui_prefs_test.cpp src/gui_prefs.cpp src/paths.cpp -lbe

UNIT_BINS += $(UNIT_BUILDDIR)/gui_prefs_test

# The scheduled-job clock: schedule::NextDue with a time of day, and the
# interval vocabulary it shares with agents::ParseSchedule. Every case
# builds a Job in memory and nothing touches disk, so the logic under
# test is portable — but schedule.cpp's attribute helpers need libbe to
# link, which is why it is gated here with the other Haiku-only ones.
$(UNIT_BUILDDIR)/schedule_at_test: tests/unit/schedule_at_test.cpp \
        src/schedule.cpp src/agents.cpp src/paths.cpp \
        tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/schedule_at_test.cpp src/schedule.cpp src/agents.cpp \
	    src/paths.cpp -lbe

UNIT_BINS += $(UNIT_BUILDDIR)/schedule_at_test

# The rendered geometry of a markdown table with non-ASCII cells, through
# the REAL MdRenderer into a REAL BTextView. Haiku-only: BTextView needs
# app_server, as tab_move_test's premise did.
$(UNIT_BUILDDIR)/md_renderer_table_test: tests/unit/md_renderer_table_test.cpp \
        src/md_renderer.cpp src/md_text.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/md_renderer_table_test.cpp src/md_renderer.cpp \
	    src/md_text.cpp -lbe

UNIT_BINS += $(UNIT_BUILDDIR)/md_renderer_table_test

# Role-scoped skills and the garbage lifecycle. Uses real files and real
# BFS attributes: the lifecycle IS the attributes, so a mock would test
# nothing that matters.
$(UNIT_BUILDDIR)/skills_role_test: tests/unit/skills_role_test.cpp \
        src/skills.cpp src/paths.cpp tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(JSON_CFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/skills_role_test.cpp src/skills.cpp src/paths.cpp -lbe

UNIT_BINS += $(UNIT_BUILDDIR)/skills_role_test

# The board card behind a handed-over task (StartTask with `person`).
# Links the real board.cpp and subagent.cpp through the CLI object set:
# the card lifecycle is files plus BFS attributes, so there is nothing
# worth testing against a mock. Haiku-only — board.cpp is a no-op stub
# everywhere else, so every assertion here would be vacuous.
$(UNIT_BUILDDIR)/board_handover_test: tests/unit/board_handover_test.cpp \
        $(TOOLS_TEST_OBJS) tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/board_handover_test.cpp $(TOOLS_TEST_OBJS) $(LIBS)

UNIT_BINS += $(UNIT_BUILDDIR)/board_handover_test

# The task id on a handed-over task's card, and its uniqueness across
# processes. Has its own main(): one test re-runs the binary as a child to
# get a genuine restart. Haiku-only for the same reason as the test above.
$(UNIT_BUILDDIR)/board_task_id_test: tests/unit/board_task_id_test.cpp \
        $(TOOLS_TEST_OBJS) tests/unit/doctest.h | $(UNIT_BUILDDIR)
	$(CXX) $(UNIT_CXXFLAGS) $(CXXFLAGS) -I$(SRCDIR) -o $@ \
	    tests/unit/board_task_id_test.cpp $(TOOLS_TEST_OBJS) $(LIBS)

UNIT_BINS += $(UNIT_BUILDDIR)/board_task_id_test
endif

test-unit: $(UNIT_BINS)
	@echo "=== unit tests ==="
	@fail=0; for t in $(UNIT_BINS); do \
	    echo "--- $$t ---"; \
	    "$$t" || fail=1; \
	done; \
	if [ "$$fail" != "0" ]; then echo "unit tests FAILED"; exit 1; fi; \
	echo "unit tests passed."

test: test-unit $(BIN)
	@echo "=== functional tests ==="
	bash ci_scripts/test.sh
	@echo "=== all tests passed ==="

# clang-tidy — the fallback analyser.
#
# The Haiku cppcheck package is broken at source (its bin/cppcheck links
# against libcli.so / libcppcheck-core.so, which no package ships), so
# `make lint` has been silently skipping on every machine that has it.
# clang-tidy is packaged, works, and covers the same ground — notably
# clang-analyzer-*, the path-sensitive checks that find null dereferences
# and use-after-free, which is the part worth gating on.
#
# The check list is deliberately narrow: defect-shaped checks only, the
# same philosophy as the cppcheck invocation's "fast, low-noise". The
# broad bugprone-*/performance-* categories were measured against this
# tree and produced 181 findings, of which 116 were
# bugprone-reserved-identifier firing on the project's own _MethodName
# convention (Haiku style, not changing) and most of the rest were style
# debt — enum base types, by-value parameters. A gate nobody can pass is
# a gate nobody runs.
#
# What is kept is what finds bugs: clang-analyzer-* is the
# path-sensitive engine (null dereference, use-after-free, leaks) and it
# has already earned its place here by catching a real inconsistency in
# chat_tab_view.cpp. optin.performance.Padding is excluded as layout
# advice rather than a defect.
TIDY_CHECKS := -*,clang-analyzer-*,-clang-analyzer-optin.*,\
bugprone-use-after-move,\
bugprone-dangling-handle,\
bugprone-unhandled-self-assignment,\
bugprone-infinite-loop,\
bugprone-integer-division,\
bugprone-suspicious-memory-comparison,\
bugprone-string-constructor,\
bugprone-macro-parentheses,\
bugprone-signed-char-misuse,\
bugprone-multiple-statement-macro

# Everything a TU might need to parse: the union of the CLI and GUI
# include sets, so one invocation covers both without per-file rules.
TIDY_CFLAGS := -std=c++17 -I$(SRCDIR) -I$(SRCDIR)/gtab \
               $(CURL_CFLAGS) $(JSON_CFLAGS) $(OPENSSL_CFLAGS) \
               $(LIBEDIT_CFLAGS) $(YAMLCPP_CFLAGS) $(GUI_PRIVATE_INCLUDES)

.PHONY: lint-tidy
lint-tidy:
	@echo "=== clang-tidy: static analysis ==="
	@command -v clang-tidy >/dev/null 2>&1 || { \
	    echo "clang-tidy not found — install llvm to run lint"; exit 1; }
	@rm -f $(BUILDDIR)/tidy.log
	@mkdir -p $(BUILDDIR)
	@ls $(SRCDIR)/*.cpp | xargs -P $$(nproc) -I{} \
	    clang-tidy --quiet --checks='$(TIDY_CHECKS)' \
	        --header-filter='$(SRCDIR)/.*' {} -- $(TIDY_CFLAGS) \
	        >> $(BUILDDIR)/tidy.log 2>/dev/null || true
	@# Report only findings in our own sources. Haiku's own headers
	@# (LayoutBuilder.h in particular) produce analyser noise we can
	@# neither fix nor suppress from here.
	@grep "warning:" $(BUILDDIR)/tidy.log \
	    | grep "$(SRCDIR)/" | sort -u > $(BUILDDIR)/tidy.warnings || true
	@if [ -s $(BUILDDIR)/tidy.warnings ]; then \
	    echo; cat $(BUILDDIR)/tidy.warnings; echo; \
	    echo "clang-tidy: $$(wc -l < $(BUILDDIR)/tidy.warnings) finding(s)."; \
	    exit 1; \
	fi
	@echo "clang-tidy passed."

lint:
	@# One shell for the whole decision: each recipe line is its own
	@# shell, so an `exit` in a guard line does NOT stop the lines after
	@# it — the first version of this fell straight through into cppcheck.
	@#
	@# cppcheck being installed is not enough either: the Haiku package is
	@# currently unrunnable (missing libcli.so), so it is probed by actually
	@# running it, and we fall back to clang-tidy rather than skipping
	@# static analysis altogether, which is what used to happen.
	@#
	@# src/gtab is vendored third-party code (Genio/WP2 tab widget) and is
	@# excluded: it is not written to our lint settings, and cppcheck reports
	@# Haiku's own B_PRIi32 as an [unknownMacro] error there because it has
	@# not been given the platform headers. Excluding the directory rather
	@# than suppressing unknownMacro keeps that check live in our own sources.
	@if command -v cppcheck >/dev/null 2>&1 && cppcheck --version >/dev/null 2>&1; then \
	    echo "=== cppcheck: static analysis ==="; \
	    cppcheck --enable=warning,performance,portability \
	        --error-exitcode=1 \
	        --suppress=missingIncludeSystem \
	        --suppress=unusedFunction \
	        --suppress=knownConditionTrueFalse \
	        --suppress=variableScope \
	        --suppress=useStlAlgorithm \
	        --suppress=unmatchedSuppression \
	        --suppress=normalCheckLevelMaxBranches \
	        --inline-suppr \
	        --quiet \
	        -i $(SRCDIR)/gtab \
	        $(SRCDIR)/ && echo "cppcheck passed."; \
	else \
	    echo "cppcheck unusable (known HaikuPorts packaging bug) — using clang-tidy"; \
	    $(MAKE) --no-print-directory lint-tidy; \
	fi

# flawfinder — security audit for dangerous function patterns (CWE).
# Minimum level 3 surfaces real concerns only:
#   level 5  TOCTOU races (chmod/open)   — fixed at source
#   level 4  shell execution             — annotated // flawfinder: ignore
#            where intentional (Bash tool, hooks, MCP, editor launch)
#   level 3  format-string / crypto APIs — reviewed
#   level 2  generic buffer / char       — mostly false positives; use
#            `make security-full` (--minlevel=2) for a complete scan.
security:
	@echo "=== flawfinder: security audit (level 3+) ==="
	@command -v flawfinder >/dev/null 2>&1 || { \
	    echo "flawfinder not found — install flawfinder to run security audit"; exit 1; }
	flawfinder --minlevel=3 --quiet $(SRCDIR)/
	@echo "flawfinder complete."

# Full security scan including level-2 buffer/char warnings.
security-full:
	@echo "=== flawfinder: full security audit (level 2+) ==="
	flawfinder --minlevel=2 --quiet $(SRCDIR)/

# version-check — fail if VERSION has no matching CHANGELOG.md section.
# Guards against shipping a binary whose version has no release notes. A
# '-dev'/pre-release suffix in VERSION is exempt. Cheap; wired into check.
version-check:
	@bash ci_scripts/version_check.sh

# check — run all analysis tools in sequence (useful for CI and pre-release).
check: version-check lint security
	@echo "=== all checks passed ==="

