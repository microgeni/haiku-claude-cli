#ifndef HAIKU_CLAUDE_CLI_GUI_MESSAGES_H
#define HAIKU_CLAUDE_CLI_GUI_MESSAGES_H

#include <cstdint>

// gui_messages — BMessage `what` codes shared across the GUI front-end.
//
// These were originally defined in chat_window.h, but they form a shared
// vocabulary used by ChatWindow, the helper widgets (gui_widgets), the app
// delegate (app_main_gui), and the tool bar — not ChatWindow internals.
// Keeping them in a small standalone header lets those translation units
// depend on the message IDs without pulling in the whole ChatWindow
// declaration. (Codes in gui_sink.h are separate and stay there.)

namespace gui {

constexpr uint32_t MSG_NEW_CHAT     = 'NCVT'; // clear conversation + display
constexpr uint32_t MSG_CLEAR_OUTPUT = 'CLRO'; // clear display only (keep ctx)
constexpr uint32_t MSG_CANCEL       = 'CNCL'; // cancel in-flight turn
constexpr uint32_t MSG_MODEL_PICK   = 'MPCK'; // model menu item selected
constexpr uint32_t MSG_SETTINGS     = 'STNG'; // toggle settings panel
constexpr uint32_t MSG_TOKENS       = 'TOKN'; // int32 "input","output","max"
constexpr uint32_t MSG_JUMP_BOTTOM  = 'JBOT'; // jump-to-bottom button
constexpr uint32_t MSG_TICK         = 'TICK'; // 80-ms spinner tick
// MSG_SESSIONS / MSG_SESSION_LOAD reserved for future project.
constexpr uint32_t MSG_MODELS_READY = 'MDLS'; // background model fetch complete
constexpr uint32_t MSG_ABOUT        = 'ABUT'; // Help > About Claude
constexpr uint32_t MSG_DIAGNOSTICS  = 'DIAG'; // Help > Diagnostics…
constexpr uint32_t MSG_HELP_DOCS    = 'HDOC'; // Help > Documentation
constexpr uint32_t MSG_DEMO_MARKDOWN = 'DMMD'; // Help > Show Markdown Demo
constexpr uint32_t MSG_LUDICROUS     = 'LUDC'; // Tools > Ludicrous Mode toggle
constexpr uint32_t MSG_PLAN_MODE     = 'PLAN'; // Tools > Plan Mode toggle
constexpr uint32_t MSG_LEARN_SKILL   = 'LRNS'; // Tools > Learn a Skill…
constexpr uint32_t MSG_RUN_SKILL     = 'RSKL'; // Tools > Skills > <name>; "skill" string
// Pin or unpin a skill: string "skill", bool "pinned". Pinning exempts a
// skill from every automatic lifecycle transition, so it is the way out
// of the garbage collector for something used rarely but worth keeping.
constexpr uint32_t MSG_PIN_SKILL     = 'PSKL';
constexpr uint32_t MSG_REMOTE_CONTROL = 'RMTC'; // Tools > Remote Control toggle
constexpr uint32_t MSG_REMOTE_APPEND  = 'RMAP'; // remote turn finished: append to history
constexpr uint32_t MSG_BROWSE_WORKDIR = 'BRWD'; // Settings: browse for working dir
constexpr uint32_t MSG_EXPORT         = 'EXPT'; // File > Export Transcript…
constexpr uint32_t MSG_EXPORT_SAVE    = 'EXPS'; // B_SAVE_REQUESTED from export panel
constexpr uint32_t MSG_FIND           = 'FIND'; // Cmd-F: toggle the find bar
constexpr uint32_t MSG_FIND_NEXT      = 'FNXT'; // find bar: next match / Enter
constexpr uint32_t MSG_FIND_PREV      = 'FPRV'; // find bar: previous match
constexpr uint32_t MSG_FIND_CLOSE     = 'FCLO'; // find bar: close / Esc
constexpr uint32_t MSG_FIND_LIVE      = 'FLIV'; // find bar: query text changed
constexpr uint32_t MSG_ZOOM_IN        = 'ZMIN'; // Cmd-+ : larger chat font
constexpr uint32_t MSG_ZOOM_OUT       = 'ZMOT'; // Cmd-- : smaller chat font
constexpr uint32_t MSG_ZOOM_RESET     = 'ZMRS'; // Cmd-0 : reset chat font
constexpr uint32_t MSG_TOGGLE_SESSIONS = 'TSES'; // View: toggle session sidebar
constexpr uint32_t MSG_TOGGLE_INPUT    = 'TINP'; // View: toggle the input bar
constexpr uint32_t MSG_FULLSCREEN      = 'FSCR'; // Cmd-Enter: fullscreen toggle
constexpr uint32_t MSG_SESSION_SELECT  = 'SSEL'; // sidebar: load selected session
constexpr uint32_t MSG_SESSION_DELETE  = 'SDEL'; // sidebar: delete selected session
constexpr uint32_t MSG_SESSION_NEW     = 'SNEW'; // sidebar: start a new chat
constexpr uint32_t MSG_SESSION_RENAME  = 'SRNM'; // sidebar: rename selected session
constexpr uint32_t MSG_NEW_ROLE_SESSION = 'NRLS'; // sidebar: new person in role; string "role"
constexpr uint32_t MSG_ROLE_NEW        = 'RLNW'; // sidebar: open Role dialog, blank
constexpr uint32_t MSG_ROLE_EDIT       = 'RLED'; // sidebar: open Role dialog; string "role"
constexpr uint32_t MSG_ROLE_DELETE     = 'RLDL'; // sidebar: delete role file; string "role"
constexpr uint32_t MSG_ROLE_SAVE       = 'RLSV'; // Role dialog -> window: fields as strings
constexpr uint32_t MSG_PERSON_RENAME   = 'PRNM'; // sidebar: rename selected person
constexpr uint32_t MSG_PERSON_PICTURE  = 'PPIC'; // sidebar: choose picture for selected person
constexpr uint32_t MSG_PERSON_PICTURE_PICKED = 'PPKD'; // reply from its file panel
constexpr uint32_t MSG_PERSON_CLEAR_PICTURE = 'PCLR'; // sidebar: back to initials
constexpr uint32_t MSG_PERSON_PICTURE_FILE = 'PPFL'; // picker: open a file panel; string "session"
constexpr uint32_t MSG_AVATAR_PICKED   = 'AVPK'; // picker -> window: "session" + pool/file/clear
constexpr uint32_t MSG_OPEN_PERSON     = 'OPRS'; // Ask: open a person's tab in the background; string "path"
constexpr uint32_t MSG_BOARD_CHANGED   = 'BDCH'; // a task was posted/changed: refresh the tree
constexpr uint32_t MSG_TASK_RUN        = 'TKRN'; // tree: run selected task(s)
constexpr uint32_t MSG_TASK_DONE       = 'TKDN'; // tree: mark selected task done (no run)
constexpr uint32_t MSG_TASK_REOPEN     = 'TKRO'; // tree: back to To do
constexpr uint32_t MSG_TASK_DELETE     = 'TKDL'; // tree: delete selected task(s)
constexpr uint32_t MSG_TASK_PAUSE    = 'TKPS'; // stop the turn; card returns to To do
constexpr uint32_t MSG_TASK_NEW        = 'TKNW'; // tree: new task for a person; string "person"
constexpr uint32_t MSG_TASK_FINISHED   = 'TKFN'; // run thread -> window: "path", "result", bool "ok"
// Delegated turn -> the assignee's tab: the turn started (true) or ended
// (false). Drives that tab's spinner, which nothing else starts for a turn
// the user did not type: DelegateSink mutes every streaming callback, so
// without this the tab sits visibly idle for the whole turn.
constexpr uint32_t MSG_DELEGATE_BUSY   = 'DLGB'; // bool "busy"
// Delegated turn -> window: progress inside a running task, for the card's
// "running" pill. string "path", int32 "tools".
constexpr uint32_t MSG_TASK_PROGRESS   = 'TKPR';
// Board window: a card was dragged into a column. string "path",
// int32 "status" (board::Status).
constexpr uint32_t MSG_TASK_SET_STATUS = 'TKSS';
constexpr uint32_t MSG_BOARD_SELECT    = 'BDSL'; // a card was selected
constexpr uint32_t MSG_SHOW_BOARD      = 'BDSH'; // View: toggle the board tab
constexpr uint32_t MSG_SHOW_BOARD_WIN  = 'BDWN'; // View: the board in its own window
constexpr uint32_t MSG_RAISE_CHAT      = 'BDRC'; // board: bring the chat window forward
constexpr uint32_t MSG_SHOW_ACTIVITY   = 'ACSH'; // View: toggle the activity tab
constexpr uint32_t MSG_SHOW_ACTIVITY_WIN = 'ACWN'; // View: the feed in its own window
constexpr uint32_t MSG_ACTIVITY_JUMP   = 'ACJP'; // feed: scroll to the newest message
constexpr uint32_t MSG_ACTIVITY_SELECT = 'ACSL'; // a feed row was selected
constexpr uint32_t MSG_ACTIVITY_READ_ALL = 'ACRA'; // feed: mark every message read
constexpr uint32_t MSG_ACTIVITY_CLEAR_OLD = 'ACCO'; // feed: archive old finished messages
constexpr uint32_t MSG_SHOW_REPORTS    = 'RPSH'; // View: toggle the reports tab
constexpr uint32_t MSG_SHOW_REPORTS_WIN = 'RPWN'; // View: reports in their own window
// The Docs view — the project's documentation, read in place. NOT a team
// view: a README exists whenever the project does, so these work in
// Simple mode too.
constexpr uint32_t MSG_SHOW_TECH_LEAD  = 'TLSH'; // View: open the tech lead's chat
constexpr uint32_t MSG_SHOW_DOCS       = 'DCSH'; // View: toggle the docs tab
constexpr uint32_t MSG_SHOW_DOCS_WIN   = 'DCWN'; // Windows: docs in their own window
constexpr uint32_t MSG_DOCS_SELECT     = 'DCSL'; // a docs row was selected
constexpr uint32_t MSG_DOCS_OPEN       = 'DCOP'; // docs row double-clicked: edit
// The Usage view — the account's consumption against Anthropic's rate
// limits. NOT a team view, for the same reason as Docs: an account has an
// allowance whether or not a team is in play, so these work in Simple mode.
constexpr uint32_t MSG_SHOW_USAGE      = 'USSH'; // View: toggle the usage tab
constexpr uint32_t MSG_SHOW_USAGE_WIN  = 'USWN'; // Windows: usage in its own window
// The project timer, once a minute. Roles whose frontmatter carries a
// `schedule:` are woken from it; everyone else ignores it.
constexpr uint32_t MSG_SCHEDULE_TICK   = 'SCTK';
// ── Scheduled jobs (schedule.h) ─────────────────────────────────────────
// View: the schedule, as a tab or in its own window — the same pair as the
// board, the feed and the reports. The tab is the default; the window is
// for keeping the schedule open beside a conversation.
constexpr uint32_t MSG_SHOW_SCHEDULE     = 'SJSH';
constexpr uint32_t MSG_SHOW_SCHEDULE_WIN = 'SJWN';
// A job was created, edited, enabled or deleted, so the view must re-read
// the directory. Posted by the Schedule tool's handler, by the view's own
// edits, and by the node monitor.
constexpr uint32_t MSG_SCHEDULE_CHANGED  = 'SJCH';
// A row was selected in the schedule view.
constexpr uint32_t MSG_SCHEDULE_SELECT   = 'SJSL';
// Run one job once, right now, without touching its interval. Carries
// string "path". Posted by the view's Run Now button and by the Schedule
// tool's run_now action — both of which reach the dispatcher this way
// because only the window can claim an assignee's session.
constexpr uint32_t MSG_SCHEDULE_RUN_NOW  = 'SJRN';
// The view's own edit commands, each carrying string "path".
constexpr uint32_t MSG_SCHEDULE_TOGGLE   = 'SJTG'; // enable / disable
constexpr uint32_t MSG_SCHEDULE_DELETE   = 'SJDL';
constexpr uint32_t MSG_SCHEDULE_EDIT     = 'SJED'; // open the editor dialog
constexpr uint32_t MSG_SCHEDULE_NEW      = 'SJNW'; // create a job from the view
constexpr uint32_t MSG_REPORTS_READ_ALL = 'RPRA'; // reports: mark every one read
// A report was filed or removed on disk, so the view must re-read the
// directory. Posted by the Report tool's handler and by the node monitor.
constexpr uint32_t MSG_REPORTS_CHANGED = 'RPCH';
// A message was read. Deliberately NOT MSG_BOARD_CHANGED: reading does
// not change the board, and a full refresh would rebuild the very feed
// the user is clicking in. Recounts unread for the tree and tabs only.
constexpr uint32_t MSG_UNREAD_CHANGED  = 'UNRD';
constexpr uint32_t MSG_BUSY_SESSIONS  = 'BSYS'; // strip beat: "path" per busy session
constexpr uint32_t MSG_NEW_WINDOW      = 'NWIN'; // File > New Session: spawn a window
constexpr uint32_t MSG_COMPACT         = 'CMPT'; // Edit: compact conversation context
// Posted by a tab to itself after a turn, so the follow-up starts once the
// finished turn's idle restore is done. AUTO_COMPACT carries string
// "reason"; RETRY_TURN resends the message a too-long rejection held back.
constexpr uint32_t MSG_AUTO_COMPACT    = 'ACMP';
constexpr uint32_t MSG_RETRY_TURN      = 'RTRY';
constexpr uint32_t MSG_CLEAR_HISTORY   = 'CLRH'; // Edit: clear saved prompt history

constexpr uint32_t MSG_CLOSE_TAB       = 'XTAB'; // Cmd-W: close the front tab
// Tab strip context menu (right-click on a tab). Both carry int32 "index":
// the tab that was CLICKED, which is not necessarily the front one — a
// right-click does not select, so these cannot be folded into
// MSG_CLOSE_TAB.
constexpr uint32_t MSG_TAB_CLOSE_AT       = 'TBCA';
constexpr uint32_t MSG_TAB_CLOSE_INACTIVE = 'TBCI';
constexpr uint32_t MSG_SELECT_TAB      = 'STAB'; // Cmd-1..9; int32 "index", -1 = last
constexpr uint32_t MSG_TOGGLE_TAB_BAR  = 'TTBR'; // View: always show the tab bar
constexpr uint32_t MSG_NEW_TAB         = 'NTAB'; // File: new tab in this window
constexpr uint32_t MSG_PROJECT_DIR     = 'PRJD'; // File: set project directory
constexpr uint32_t MSG_PROJECT_DIR_PICKED = 'PRJP'; // reply from its file panel

// Open a project in a NEW window (a window is one project, §12.1), as
// distinct from MSG_PROJECT_DIR which re-points THIS window.
constexpr uint32_t MSG_OPEN_PROJECT        = 'OPRJ';
constexpr uint32_t MSG_OPEN_PROJECT_PICKED = 'OPRP'; // reply from its file panel
constexpr uint32_t MSG_OPEN_RECENT         = 'ORCT'; // string "path"

// ── Tabs do not move between windows ───────────────────────────────────────
// There is no MSG_MOVE_TAB_TO / MSG_ADOPT_TAB. A window IS a project
// (docs/TABS_PLAN.md §12.1), so handing a tab to another window means
// re-filing a conversation under a different project, which this app
// does not do (user directive). Tabs are reordered within their window
// and never leave it.

// ── Tab → window notifications (docs/TABS_PLAN.md §3) ──────────────────────
// A ChatTabView never holds a ChatWindow*: everything window-scoped is
// requested by posting one of these to Window(). That keeps the tab
// independent of which window it is in.
constexpr uint32_t MSG_TAB_STATE     = 'TBST'; // session state changed: resync chrome
constexpr uint32_t MSG_TAB_SAVE      = 'TBSV'; // persist this tab's session now
constexpr uint32_t MSG_TAB_TURN_DONE = 'TBTD'; // turn finished; int32 "tools",
                                               // "seconds", bool "learn",
                                               // string "preview"

// ── Window → tab ──────────────────────────────────────────────────────────
// Present a prompt that was deferred while the tab was in the background
// (docs/TABS_PLAN.md §13.4a). Posted to the tab rather than called on it so
// the alert opens *after* the chrome resync that selected the tab has
// finished, instead of blocking partway through it.
constexpr uint32_t MSG_PRESENT_PROMPT = 'PRPT';

// ── Live filesystem refresh (node monitor) ────────────────────────────────
// Posted to a window by its own debounce timer after the session store,
// the role directories or the board changed on disk. Not posted directly
// from the B_NODE_MONITOR handler: a single save can produce a burst of
// node-monitor messages, and rebuilding the tree once per message would
// make an external edit visibly stutter the UI.
constexpr uint32_t MSG_TREE_REFRESH = 'TRFR';

// ── Transcript clipboard ──────────────────────────────────────────────────
// Right-click in the transcript: the text view reports the click and its
// offset, and ChatTabView builds the menu (it is the only one that knows
// where the code blocks are). The menu's own items come back as the
// MSG_COPY_* codes.
constexpr uint32_t MSG_TRANSCRIPT_MENU = 'TRMN'; // int32 "offset", BPoint "where"
constexpr uint32_t MSG_COPY_SELECTION  = 'CPSL';
constexpr uint32_t MSG_COPY_CODE       = 'CPCD'; // int32 "index" into the blocks
constexpr uint32_t MSG_COPY_MARKDOWN   = 'CPMD'; // whole transcript as Markdown
constexpr uint32_t MSG_SELECT_ALL      = 'SLAL';

// ── Restart fidelity ──────────────────────────────────────────────────────
// Posted by ChatTabView::RestoreScroll to itself, a moment after a restored
// window is shown: a scroll position is only meaningful once the text has
// been laid out at the window's real width.
constexpr uint32_t MSG_APPLY_SCROLL    = 'APSC';

// File ▸ Restart, handled by the application: quit normally (every window
// saves its layout), then exec the executable again once the BApplication
// is gone — so a rebuilt binary is picked up with tabs, scroll and drafts
// intact. See main() in app_main_gui.cpp.
constexpr uint32_t MSG_RESTART         = 'RSTR';
// A different build of the running executable has settled on disk
// (build_watch.cpp). Sent to the application, which forwards it to every
// chat window; string "path".
constexpr uint32_t MSG_NEW_BUILD       = 'NBLD';

// ── Benches (bench.h) ─────────────────────────────────────────────────────
// A probe round finished on the bench monitor's thread; the window reads
// the results with Monitor::Snapshot(). And "check now", from the tree.
constexpr uint32_t MSG_BENCH_STATUS    = 'BNST';
constexpr uint32_t MSG_BENCH_REFRESH   = 'BNRF';

} // namespace gui

#endif // HAIKU_CLAUDE_CLI_GUI_MESSAGES_H
