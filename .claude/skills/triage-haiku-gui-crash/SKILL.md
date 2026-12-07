---
name: triage-haiku-gui-crash
description: Find the cause of a Claude GUI crash from syslog
---

# Triage a Haiku GUI crash from syslog

Use when the user reports the GUI (or the whole desktop) "crashed" or
"went to KDL". Most of the time it is a userland crash that debug_server
logged, not a kernel panic.

## 1. Kernel or userland?

```sh
uptime                                    # rebooted since? KDL + reboot resets it
grep -n -i -E "PANIC|vm_page_fault|kernel debugger" /var/log/syslog /var/log/syslog.1
grep -v i2c_hid /var/log/syslog | grep -A8 "debug_server"
```

- No PANIC and no reboot → not KDL. Look at the `debug_server: Thread N
  entered the debugger` blocks; each has a symbolised stack trace.
- A crash in `/boot/system/servers/app_server` takes every window with
  it and *feels* like the machine died. Note its time and what ran just
  before (check `~/config/settings/claude-cli/logs/claude-<date>.log`
  for tool calls at that time, e.g. `make test`).

## 2. Map the frame to code — only if the binary is unchanged

The trace gives `symbol + offset`. The dev build has no `-g`, so
`addr2line` returns only function names. **First check the binary's
mtime is older than the crash**; a rebuild since makes offsets
meaningless.

```sh
base=$(nm build/Claude | grep " <mangled>$" | cut -d' ' -f1)
a=$(printf '%x' $((0x$base + OFFSET)))
objdump -d -C --no-show-raw-insn build/Claude \
    --start-address=0x$(printf '%x' $((0x$a - 0x100))) --stop-address=0x$a
```

Read the instructions just before the faulting PC: a load through a
register loaded from an argument (`mov (%r14),%rsi`) at an early offset
usually means a null/dangling argument from the caller.

## 3. Known trap in this codebase

`ChatWindow::_Session()` is **null whenever the board tab is in front**
(FrontTab() dynamic_casts to ChatTabView). Any handler reachable from a
menu, timer, async reply or another thread must check it. Audit with:

```sh
grep -n "_Session()->" src/chat_window*.cpp
```

Every hit outside construction (`ChatWindow::ChatWindow`, `_BuildLayout`,
`_LoadGuiPrefs`) needs a guard. Fixed once in 5e47e75 — regressions
come from new handlers.

## 4. Before re-running anything

- Rebuilding `build/Claude` under a running instance is safe: `ld` and
  `install` write a new file (measured, docs/DEV_RELOAD_PLAN.md §5). A
  hand `cp` over a running binary is NOT — Haiku does not refuse it and
  rewrites the pages the process is executing from.
- Reproduce GUI bugs with `make run-dev` (own profile via
  `CLAUDE_CONFIG_DIR`), so a crash or quit cannot clobber the real
  `gui_prefs.msg` or sessions.
- Do not loop a test suspected of crashing app_server on the machine
  hosting this session; use a bench box.
- Tool calls time out at 60 s: run long jobs (full `make lint`, builds)
  with `nohup sh -c '... > /tmp/x.log; echo EXIT $? >> /tmp/x.log' &`
  and poll. Haiku has no `setsid`.
