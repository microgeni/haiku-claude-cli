#include <Alert.h>
#include <Application.h>
#include <Button.h>
#include <LayoutBuilder.h>
#include <Message.h>
#include <String.h>
#include <StringView.h>
#include <TextControl.h>
#include <TextView.h>
#include <Window.h>
#include <image.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <climits>
#include <string>
#include <unistd.h>

#include "chat_window.h"
#include "gui_prefs.h"
#include "agents.h"
#include "api.h"
#include "app_identity.h"
#include "build_watch.h"
#include "commands.h"
#include "config.h"
#include "editor_integration.h"
#include "hooks.h"
#include "mcp.h"
#include "oauth.h"
#include "paths.h"
#include "skills.h"

// The application signature is read from this executable's own resources
// (identity::AppSignature): a dev build is "...-claude-gui-dev", so it runs
// as a separate application beside the installed one. The BApplication
// must be constructed with the same signature the file carries.

// Set by File ▸ Restart; main() acts on it once the application is gone.
// Cleared again if the quit it triggers is refused.
static std::atomic<bool> g_restartAfterQuit { false };

// Replace this process with a fresh run of the same executable.
//
// The path comes from the running image, not argv[0], which may be
// relative to a directory the app has since left. It is the PATH that is
// re-run, so after `make install-gui` (a rename over the old file) this
// starts the new build. Only the executable is passed, deliberately not
// the original arguments: a Genio --prompt would be seeded again, and it
// would stop the tabs from being restored — the windows, their projects,
// tabs, scroll and drafts all come back from the saved layout instead.
// Returns only on failure.
static void RestartSelf()
{
	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (info.type != B_APP_IMAGE) continue;
		char* const argv[] = { info.name, nullptr };
		execv(info.name, argv);  // flawfinder: ignore
		fprintf(stderr, "Claude: restart failed: could not exec %s\n",
		        info.name);
		return;
	}
	fprintf(stderr, "Claude: restart failed: executable not found\n");
}

// ---------------------------------------------------------------------------
// AuthWindow — modal sign-in dialog shown when no credentials are found.
//
// Offers two paths, mirroring the CLI:
//   • API key — paste an ANTHROPIC_API_KEY; saved 0600 via SaveApiKey().
//   • OAuth   — "Open browser" runs BuildAuthUrl() + launches the browser;
//               the user pastes the redirect code, which ExchangeCode()
//               trades for tokens (saved to the credentials file).
//
// Runs its own nested loop via a semaphore (the app has no window yet).
// Go() returns true if authentication now resolves.
// ---------------------------------------------------------------------------
class AuthWindow : public BWindow {
public:
	AuthWindow()
		: BWindow(BRect(0, 0, 460, 300), "Sign in to Claude",
		          B_TITLED_WINDOW,
		          B_NOT_RESIZABLE | B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS),
		  fDoneSem(create_sem(0, "auth_modal"))
	{
		BStringView* intro = new BStringView("intro",
			"No Claude credentials found. Sign in to continue.");

		// ── API key section ──────────────────────────────────────────
		fKeyField = new BTextControl("apikey", "API key:", "",
		                             new BMessage(MSG_SAVE_KEY));
		if (BTextView* tv = fKeyField->TextView())
			tv->HideTyping(true);    // mask the key like a password field
		BButton* saveKey = new BButton("savekey", "Save & Continue",
		                               new BMessage(MSG_SAVE_KEY));

		// ── OAuth section ─────────────────────────────────────────────
		BStringView* oauthLbl = new BStringView("oauthlbl",
			"Or sign in with your Claude account (Pro/Max):");
		BButton* openBrowser = new BButton("openbrowser",
			"Open browser to authorize\xE2\x80\xA6",
			new BMessage(MSG_OPEN_BROWSER));
		fCodeField = new BTextControl("code", "Paste code:", "",
		                              new BMessage(MSG_FINISH_OAUTH));
		fFinishBtn = new BButton("finish", "Complete Login",
		                         new BMessage(MSG_FINISH_OAUTH));
		fFinishBtn->SetEnabled(false);   // enabled after the browser opens

		BButton* quit = new BButton("quit", "Quit",
		                            new BMessage(MSG_AUTH_QUIT));

		BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_SMALL_SPACING)
			.SetInsets(B_USE_WINDOW_SPACING)
			.Add(intro)
			.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
				.Add(fKeyField)
				.Add(saveKey)
			.End()
			.AddStrut(B_USE_SMALL_SPACING)
			.Add(oauthLbl)
			.Add(openBrowser)
			.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
				.Add(fCodeField)
				.Add(fFinishBtn)
			.End()
			.AddStrut(B_USE_SMALL_SPACING)
			.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
				.AddGlue()
				.Add(quit)
			.End()
		.End();

		saveKey->MakeDefault(true);
		CenterOnScreen();
	}

	~AuthWindow() override { delete_sem(fDoneSem); }

	void MessageReceived(BMessage* msg) override
	{
		switch (msg->what) {
			case MSG_SAVE_KEY:    _SaveKey();      break;
			case MSG_OPEN_BROWSER:_OpenBrowser();  break;
			case MSG_FINISH_OAUTH:_FinishOAuth();  break;
			case MSG_AUTH_QUIT:   _Finish(false);  break;
			default: BWindow::MessageReceived(msg); break;
		}
	}

	bool QuitRequested() override { _Finish(false); return true; }

	// Show modally; returns true once authentication resolves.
	bool Go()
	{
		Show();
		acquire_sem(fDoneSem);
		const bool ok = fSucceeded;
		if (Lock()) Quit();
		return ok;
	}

private:
	enum {
		MSG_SAVE_KEY     = 'aSky',
		MSG_OPEN_BROWSER = 'aObr',
		MSG_FINISH_OAUTH = 'aFin',
		MSG_AUTH_QUIT    = 'aQit',
	};

	void _Note(const char* title, const char* body, alert_type t = B_INFO_ALERT)
	{
		BAlert* a = new BAlert(title, body, "OK", nullptr, nullptr,
		                       B_WIDTH_AS_USUAL, t);
		a->Go();
	}

	void _SaveKey()
	{
		const char* k = fKeyField->Text();
		if (!k || !k[0]) {
			_Note("API key", "Please paste an API key first.");
			return;
		}
		if (!config::SaveApiKey(k)) {
			_Note("API key", "Could not save the key.", B_WARNING_ALERT);
			return;
		}
		_Finish(true);
	}

	void _OpenBrowser()
	{
		if (!BuildAuthUrl(fAuthUrl, fVerifier, fState) || fAuthUrl.empty()) {
			_Note("Login", "Could not start the login flow.", B_WARNING_ALERT);
			return;
		}
		const std::string cmd = "open " + config::ShellSingleQuote(fAuthUrl) + " >/dev/null 2>&1 &";
		std::system(cmd.c_str());  // flawfinder: ignore
		fFinishBtn->SetEnabled(true);
		fCodeField->MakeFocus(true);
		_Note("Login",
			"Your browser was opened to authorize. After approving, copy the\n"
			"code from the redirect page and paste it into 'Paste code', then\n"
			"click Complete Login.");
	}

	void _FinishOAuth()
	{
		const char* c = fCodeField->Text();
		if (!c || !c[0]) {
			_Note("Login", "Paste the code from the redirect page first.");
			return;
		}
		auto tokens = ExchangeCode(c, fVerifier, fState);
		if (!tokens) {
			_Note("Login",
				"Token exchange failed. Double-check the pasted code "
				"(paste the whole 'code#state' value) and try again.",
				B_WARNING_ALERT);
			return;
		}
		_Finish(true);
	}

	void _Finish(bool ok)
	{
		if (!fFinished) {
			fFinished   = true;
			fSucceeded  = ok;
			release_sem(fDoneSem);
		}
	}

	BTextControl* fKeyField  = nullptr;
	BTextControl* fCodeField = nullptr;
	BButton*      fFinishBtn = nullptr;
	std::string   fAuthUrl, fVerifier, fState;
	sem_id        fDoneSem;
	bool          fFinished  = false;
	bool          fSucceeded = false;
};

class ClaudeGuiApp : public BApplication {
public:
	ClaudeGuiApp() : BApplication(identity::AppSignature().c_str()) {}

	// Called by the app server when the binary is launched with arguments.
	// Stores the directory this launch is about for ReadyToRun().
	//
	// -w, --working-dir and Genio's --project-dir are three spellings of
	// ONE concept, so they share a branch: whichever arrives, ChatWindow
	// adopts it as the window's project directory when the window has none
	// and then drops the per-session override, so the working path follows
	// a later change of project folder instead of staying pinned to the
	// launch path (see chat_window.cpp, just after _SetProjectDir). Keeping
	// them together is deliberate — as separate branches the two paths
	// drift, and the published contract in docs/IPC.md §2 promises they
	// mean the same thing.
	//
	// They differ in exactly one respect. Genio's Tools ▸ Claude launcher
	// passes --project-dir <path>, --file <path> and --line <n>; the first
	// two mean *another tool started us*, so they also mark the editor
	// integration live and Claude's file writes/edits open back in Genio.
	// A bare -w does not: it is what a shell script or `make run-dev`
	// passes, and those must not spawn an editor round-trip.
	void ArgvReceived(int32 argc, char** argv) override
	{
		auto next = [&](int32& i) -> std::string {
			return (i + 1 < argc) ? std::string(argv[++i]) : std::string();
		};

		for (int32 i = 1; i < argc; i++) {
			const std::string arg = argv[i];
			// True when `arg` is `flag` or `flag=<value>`.
			auto is = [&arg](const char* flag) {
				const std::string f(flag);
				return arg == f
					|| (arg.size() > f.size()
						&& arg.compare(0, f.size(), f) == 0
						&& arg[f.size()] == '=');
			};
			// The value of `--flag <value>` or `--flag=<value>`; empty when
			// the flag ends the argument list.
			auto value = [&]() -> std::string {
				const size_t eq = arg.find('=');
				return eq == std::string::npos ? next(i) : arg.substr(eq + 1);
			};

			if (is("-w") || is("--working-dir") || is("--project-dir")) {
				// One concept, three spellings — see the comment above.
				// Guarded on empty so a trailing flag with no path is
				// ignored rather than blanking a directory set earlier.
				const std::string dir = value();
				if (!dir.empty())
					fWorkingDir = dir;
				if (is("--project-dir"))
					fFromGenio = true;
			} else if (is("--file")) {
				// Genio passes the focused file; keep it as provenance and
				// remember it so it can seed the prompt / working dir.
				fFile      = value();
				fFromGenio = true;
			} else if (is("--line")) {
				fLine = value();
			} else if (is("--prompt")) {
				// Initial prompt to seed the input box (e.g. Genio's
				// "Ask Claude to fix this"). Not auto-sent from the CLI so
				// the user can review it first.
				fInitialPrompt = value();
			} else if (arg == "--send") {
				// Auto-submit the seeded --prompt without waiting for Enter.
				fAutoSend = true;
			}
		}

		// Diagnostic: stash the raw argv so ReadyToRun can log it once
		// logging is initialized (LogLine is a no-op before InitLogging,
		// which runs after ArgvReceived).
		fRawArgv.clear();
		for (int32 i = 0; i < argc; i++) {
			if (i) fRawArgv += ' ';
			fRawArgv += argv[i];
		}

		// Apply the flag here as well as in ReadyToRun: on a re-launch into
		// an already-running instance ReadyToRun does not run again, so
		// setting it only there would miss the Genio provenance.
		if (fFromGenio)
			editor::SetLaunchedFromGenio(true);
	}

	void ReadyToRun() override
	{
		// Load config the same way the CLI does — this picks up model,
		// max_tokens, system prompt, hooks, and MCP servers.
		const config::Config cfg = config::Load();
		config::InitLogging(cfg.logging_enabled);
		// Notice a rebuilt or reinstalled executable, so File ▸ Restart
		// can offer to pick it up (build_watch.h). Never restarts itself.
		buildwatch::Start(be_app_messenger);
		config::SetHistoryMessageCap(cfg.history_max_messages);
		api::g_thinking_budget.store(cfg.thinking_budget, std::memory_order_relaxed);
		// Honour allow_destructive_tools the same way the CLI does. This
		// runs before the ChatWindow is constructed, so the Tools menu
		// checkmark and the token-bar indicator both pick the state up
		// from api::g_ludicrous_mode and show it without extra wiring.
		if (config::ApplyToolPolicy(cfg)) {
			config::LogLine("gui: allow_destructive_tools set in config.json "
			                "\xE2\x80\x94 starting in ludicrous mode");
		}
		config::LogLine("gui ReadyToRun fromGenio="
			+ std::string(fFromGenio ? "yes" : "no")
			+ " argv=[" + fRawArgv + "]");
		hooks::Load(cfg.hooks);
		mcp::Init(cfg.mcp_servers);

		// Load custom commands, Agent Skills, and subagents so the GUI
		// has the same /skill-name expansions, model-invocable skills,
		// and Task-delegated subagents as the CLI.
		commands::Load(paths::ConfigDir() + "/commands");
		skills::Load(paths::UserSkillsDir(), paths::ProjectSkillsDir());
		skills::EnsureUsageIndexes();
		// Sweep BEFORE marking, never after: a skill marked garbage by this
		// run is then only removed by a LATER one. That gap is the window in
		// which using the skill revives it, and it means nothing can be
		// created, marked and deleted without the user ever seeing it.
		for (const std::string& gone : skills::CollectGarbage())
			config::LogLine("skills: collected garbage skill '" + gone + "'");
		skills::ApplyLifecycle();
		// The process default covers threads that never install their own
		// registry. Each ChatWindow installs its project's on its own
		// window thread, and each turn installs its session's on the
		// worker — see agents::Current().
		agents::SetProcessDefault(
			agents::Load(paths::UserAgentsDir(), paths::ProjectAgentsDir()));
		// The Ask tool: only the GUI has a team (people in tabs), so only
		// the GUI installs the hooks that make it exist.
		ChatSession::InstallTeamHooks();

		// Resolve authentication (OAuth tokens, ANTHROPIC_API_KEY, or a
		// stored API key). If none is found, show the in-app sign-in
		// dialog and re-resolve once it closes.
		config::Auth auth = config::ResolveAuth();
		if (auth.kind == config::AuthKind::None) {
			AuthWindow* login = new AuthWindow();
			const bool signedIn = login->Go();    // blocks until closed
			if (!signedIn) {
				PostMessage(B_QUIT_REQUESTED);
				return;
			}
			auth = config::ResolveAuth();
			if (auth.kind == config::AuthKind::None) {
				BAlert* alert = new BAlert("Authentication",
				    "Sign-in did not complete. Please try again.",
				    "Quit", nullptr, nullptr, B_WIDTH_AS_USUAL, B_STOP_ALERT);
				alert->Go();
				PostMessage(B_QUIT_REQUESTED);
				return;
			}
		}

		// If no -w flag was given, fall back to the environment variable.
		if (fWorkingDir.empty()) {
			const char* env = std::getenv("CLAUDE_WORKING_DIR");  // flawfinder: ignore (null-checked; used only as a path)
			if (env != nullptr)
				fWorkingDir = env;
		}

		// Activate the Genio round-trip if we were launched from its
		// Tools ▸ Claude menu. From here on, files Claude writes or edits
		// are opened back in the live Genio editor.
		editor::SetLaunchedFromGenio(fFromGenio);

		// Remember the spawn parameters so File ▸ New Session can create
		// additional windows with the same auth/config.
		fAuth      = auth;
		// Model precedence lives in exactly one place (config::ResolveModel).
		// At startup there is no project default and no restored last-used
		// model yet — those tiers are applied later, in _LoadGuiPrefs — so
		// only the config tier can contribute here.
		fModel     = config::ResolveModel(std::string(), std::string(), cfg.model,
		                                  std::string());
		fMaxTokens = cfg.max_tokens;
		fSystemPmt = cfg.system;  // flawfinder: ignore (member read, not the system() call)
		fNotifyMin = static_cast<int>(cfg.notify_min_duration_sec);

		_RestoreWindows();
	}

	// Reopen the windows the last session left open — one per record in
	// the preferences file (docs/TABS_PLAN.md §12.5). A window is a
	// project, so this is what restores a multi-project layout rather than
	// whichever project happened to be saved last.
	//
	// Launching with a prompt (Genio's "Ask Claude to fix this", or
	// --prompt) deliberately opens exactly one fresh window instead: the
	// user asked for a specific thing, and burying it under a restored
	// layout would be an ambush. That is the same reasoning behind
	// fAllowTabRestore inside the window.
	void _RestoreWindows()
	{
		if (!fInitialPrompt.empty()) {
			_SpawnWindow();
			return;
		}

		const BMessage prefs = guiprefs::LoadFile();
		const int32 count    = guiprefs::WindowCount(prefs);

		// No preferences yet, or a file describing nothing: one window, as
		// on a first run.
		if (count <= 0) {
			_SpawnWindow();
			return;
		}

		// A sanity ceiling. A corrupt file should not be able to spawn an
		// unbounded number of windows, each with its own thread.
		constexpr int32 kMaxRestored = 16;
		const int32 wanted = count > kMaxRestored ? kMaxRestored : count;
		for (int32 i = 0; i < wanted; ++i)
			_SpawnWindow(i);
	}

	// Create one chat window with the stored spawn parameters and show it.
	// Each window self-registers as a live remote-control session in its
	// constructor, so the phone can list/switch between them. Used for the
	// initial window and every File ▸ New Session.
	// `projectDir` overrides the app's stored working directory; pass
	// nullptr to inherit it. `prefsSlot` selects which preferences record
	// the window restores from, or -1 for a genuinely fresh window (no
	// saved frame, no restored tabs) — which is what File ▸ New Window
	// wants, since restoring the last layout into a brand-new window
	// would be indistinguishable from it having opened the wrong thing.
	void _SpawnWindow(int32 prefsSlot = 0, const char* projectDir = nullptr)
	{
		const std::string workingDir =
			projectDir != nullptr ? std::string(projectDir) : fWorkingDir;

		ChatWindow* win = new ChatWindow(fAuth, fModel, fMaxTokens, fSystemPmt,
		                                 fNotifyMin, workingDir,
		                                 fInitialPrompt, fAutoSend, prefsSlot);
		win->Show();

		// The initial prompt is one-shot: consume it so a later
		// File ▸ New Session (which also calls _SpawnWindow) opens blank.
		fInitialPrompt.clear();
		fAutoSend = false;
	}

	// Save the layout while every window is still open, then mark the
	// application as quitting so each window's own QuitRequested leaves
	// the file alone. Without the flag the windows would rewrite it one
	// by one as they closed, each omitting itself, and the last to go
	// would leave a file listing no windows at all.
	bool QuitRequested() override
	{
		ChatWindow::SaveAllWindowPrefs(nullptr);
		ChatWindow::SetAppQuitting(true);
		// A window may refuse (a colleague is mid-answer in one of its
		// tabs). The quit is then abandoned and the app lives on, so the
		// flag must drop again or later window closes would stop
		// recording the layout.
		const bool quit = BApplication::QuitRequested();
		if (quit) buildwatch::Stop();
		if (!quit) {
			ChatWindow::SetAppQuitting(false);
			// A refused quit abandons a pending restart too: otherwise the
			// NEXT ordinary quit, maybe hours later, would relaunch the app.
			g_restartAfterQuit = false;
		}
		return quit;
	}

	void MessageReceived(BMessage* msg) override
	{
		switch (msg->what) {
			case gui::MSG_NEW_BUILD:
				// To every chat window: each marks its own File ▸ Restart.
				// Posted, so no window is locked from here.
				for (int32 i = 0; i < CountWindows(); ++i)
					if (ChatWindow* w = dynamic_cast<ChatWindow*>(WindowAt(i)))
						w->PostMessage(msg);
				break;

			case gui::MSG_RESTART: {
				// A restart ends every running turn, exactly as Quit does;
				// say so first rather than silently discard someone's
				// half-finished reply. Never restart without the user.
				if (ChatSession::AnyBusy()) {
					BAlert* busy = new BAlert("Restart",
					    "A conversation is still working. Restarting stops "
					    "it, and the reply in progress is lost.",
					    "Cancel", "Restart anyway", nullptr,
					    B_WIDTH_AS_USUAL, B_WARNING_ALERT);
					busy->SetShortcut(0, B_ESCAPE);
					if (busy->Go() != 1) break;
				}
				g_restartAfterQuit = true;
				PostMessage(B_QUIT_REQUESTED);
				break;
			}

			case gui::MSG_NEW_WINDOW: {
				// Either "open this project in a window" (from Open
				// Project / Open Recent, which name one) or File ▸ New
				// Window, which opens an empty one and then asks.
				const char* project = nullptr;
				if (msg->FindString("project_dir", &project) == B_OK
				    && project != nullptr && project[0] != '\0') {
					_SpawnWindow(-1, project);
					break;
				}
				_SpawnWindow(-1, "");
				// Ask which project it is for. Posted to the new window so
				// the panel belongs to it, and so a cancel simply leaves a
				// project-less window rather than an aborted launch.
				if (be_app->CountWindows() > 0) {
					BWindow* last = be_app->WindowAt(be_app->CountWindows() - 1);
					if (last != nullptr) last->PostMessage(gui::MSG_PROJECT_DIR);
				}
				break;
			}

			// 'ASKP' — programmatic "ask Claude" from another app (e.g.
			// Genio's "Ask Claude to fix this"). Carries optional fields:
			//   "prompt"      the question / instruction (seeds the input box)
			//   "context"     extra text appended below the prompt
			//   "working_dir" project root / working directory
			//   "file"        focused file (provenance)
			//   "line"        1-based caret line
			//   "send"        bool: auto-submit instead of waiting for Enter
			// A new window is opened scoped to working_dir with the prompt
			// prefilled. This is the direct alternative to the clipboard.
			case kMsgAskPrompt:
			{
				const char* prompt = nullptr;
				if (msg->FindString("prompt", &prompt) == B_OK && prompt) {
					fInitialPrompt = prompt;
					const char* ctx = nullptr;
					if (msg->FindString("context", &ctx) == B_OK && ctx
					    && ctx[0] != '\0') {
						fInitialPrompt += "\n\n";
						fInitialPrompt += ctx;
					}
				}
				const char* wd = nullptr;
				if (msg->FindString("working_dir", &wd) == B_OK && wd
				    && wd[0] != '\0') {
					fWorkingDir = wd;
					fFromGenio  = true;
					editor::SetLaunchedFromGenio(true);
				}
				const char* file = nullptr;
				if (msg->FindString("file", &file) == B_OK && file
				    && file[0] != '\0') {
					fFile      = file;
					fFromGenio = true;
					editor::SetLaunchedFromGenio(true);
				}
				bool send = false;
				if (msg->FindBool("send", &send) == B_OK)
					fAutoSend = send;

				_SpawnWindow();
				break;
			}

			default:
				BApplication::MessageReceived(msg);
				break;
		}
	}

	// BMessage 'what' accepted from external apps to open a prompt.
	static constexpr uint32 kMsgAskPrompt = 'ASKP';

private:
	// The directory this launch is about, from -w / --working-dir /
	// --project-dir, the 'ASKP' working_dir field, or CLAUDE_WORKING_DIR.
	// ChatWindow adopts it as the window's project directory.
	std::string    fWorkingDir;
	bool           fFromGenio = false; // launched via Genio Tools ▸ Claude.
	std::string    fRawArgv;    // joined argv, logged once in ReadyToRun.
	std::string    fFile;       // --file: focused file (provenance).
	std::string    fLine;       // --line: 1-based caret line.
	std::string    fInitialPrompt; // --prompt / 'ASKP': seed for input box.
	bool           fAutoSend = false;  // --send / 'ASKP' send=true.
	config::Auth   fAuth;       // spawn parameters captured in ReadyToRun.
	std::string    fModel;
	int            fMaxTokens = 0;
	std::string    fSystemPmt;
	int            fNotifyMin = 0;
};

int main()
{
	api::GlobalInit();
	{
		ClaudeGuiApp app;
		app.Run();
	}
	// File ▸ Restart. Here and nowhere earlier: the BApplication is gone,
	// so the registrar has let go of this team and B_SINGLE_LAUNCH cannot
	// turn the new launch into a message to ourselves, and every window
	// has saved its layout on the ordinary quit path. exec (not Launch)
	// keeps the environment — CLAUDE_CONFIG_DIR in a dev profile — and
	// replaces this team rather than racing a second one.
	if (g_restartAfterQuit)
		RestartSelf();
	return 0;
}
