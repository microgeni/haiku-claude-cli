#ifndef HAIKU_CLAUDE_CLI_PATHS_H
#define HAIKU_CLAUDE_CLI_PATHS_H

#include <string>

// Filesystem path helpers. Every on-disk artifact the CLI touches
// (config, history, REPL line history, logs, user-level CLAUDE.md)
// lives under a single per-user directory returned by ConfigDir().
//
// On Haiku we follow the platform convention and use
//   $HOME/config/settings/claude-cli
// On Linux/macOS we honor $XDG_CONFIG_HOME, falling back to
//   $HOME/.config/claude-cli
// On every platform $CLAUDE_CONFIG_DIR, when set and non-empty, replaces
// all of the above — a separate profile for a development build.
//
// The functions here are pure — they only read environment
// variables and build strings. MkdirP() is the one exception:
// it creates the directory tree on disk (mode 0700), which is
// the single mutating primitive every other module needs.
namespace paths {

std::string ConfigDir();
std::string ConfigPath();               // <ConfigDir>/config.json
std::string HistoryPath();              // <ConfigDir>/history.json
std::string NamedHistoryPath(         // <ConfigDir>/history-<name>.json
	const std::string& name);
std::string ReplHistoryPath();         // <ConfigDir>/repl_history
std::string LogDir();                  // <ConfigDir>/logs
std::string UserMemoryPath();          // <ConfigDir>/CLAUDE.md
// Project memory. The no-argument form is cwd-relative, which is right for
// the CLI (it chdir()s into the project at startup). The GUI has no single
// cwd — each tab can be on a different project — so it passes the session's
// resolved working directory and gets that project's CLAUDE.md.
// An empty root reproduces the cwd-relative behaviour exactly.
std::string ProjectMemoryPath();       // ./CLAUDE.md (cwd-relative)
std::string ProjectMemoryPath(const std::string& root);
// The trailing component of a directory path — what identifies a project
// in a title, menu or tree, where the full path is too wide. Tolerates a
// trailing slash; empty in, empty out.
std::string Leaf(const std::string& dir);
// True when a and b name the same project root. The same project reaches
// us spelled more than one way — `-w /x/Proj/` keeps the slash, Open
// Project (BPath) never has one — so compare the resolved path (realpath
// when the directory exists, trailing slashes dropped otherwise), never
// the string. Empty matches nothing: a session filed under no project
// belongs to none, it is not a wildcard.
bool SameProject(const std::string& a, const std::string& b);
std::string SessionsDir();             // <ConfigDir>/sessions  (GUI)
std::string GuiPrefsPath();            // <ConfigDir>/gui_prefs.msg  (GUI)
std::string GuiHistoryPath();          // <ConfigDir>/gui_history    (GUI prompt history)
std::string UserSkillsDir();           // <ConfigDir>/skills
std::string ProjectSkillsDir();        // ./.claude/skills (cwd-relative)
std::string UserAgentsDir();           // <ConfigDir>/agents
std::string ProjectAgentsDir();        // ./.claude/agents (cwd-relative)
// The GUI form: a project window has an explicit root, not a cwd. Empty
// root reproduces the cwd-relative behaviour, as ProjectMemoryPath does.
std::string ProjectAgentsDir(const std::string& root);

// A shipped template directory, e.g. TemplateDir("team") for the default
// team a new project is given. Returns the first of these that exists, or
// "" when none does:
//
//   <config dir>/templates/<name>              the user's own override
//   /boot/system/non-packaged/data/claude-cli/templates/<name>   make install
//   /boot/system/data/claude-cli/templates/<name>                the package
//   ./templates/<name>                         running from the source tree
//
// The user's copy is searched first so a team can be tailored once and
// then used by every project, without editing anything the next package
// upgrade will replace. Returning "" rather than a guess is deliberate:
// the caller must be able to say "the template is not installed" instead
// of silently creating something empty.
std::string TemplateDir(const std::string& name);// Create `path` and any missing parent directories with mode 0700.
// Returns false only if a mkdir(2) call fails for a reason other
// than EEXIST. Existing directories are not an error.
bool MkdirP(const std::string& path);

// Create all parent directories required for `filePath` to be
// written. Equivalent to `mkdir -p $(dirname filePath)`.
// Returns false only if a mkdir(2) call fails for a reason other
// than EEXIST. A no-op when the parent directory already exists.
bool EnsureParentDir(const std::string& filePath);

} // namespace paths

#endif
