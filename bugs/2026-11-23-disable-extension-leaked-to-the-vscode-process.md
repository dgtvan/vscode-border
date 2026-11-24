# Launching the first window of a session disabled the other assistant's extension for every window

- **Fixed:** 2026-11-23
- **Commit(s):** (this commit)
- **Area:** assistant profiles, VS Code launching

## Symptom

A window opened by the app as a Claude account had Claude Code working. The moment the window
switched folder in place -- a worktree created and opened in it, or **File > Open Folder** -- the
window reloaded and Claude Code was gone from it: no sidebar, no panel, and the Extensions view
reported **"This extension is disabled by the environment."** Reopening the folder through the app
brought it back; the next in-place folder switch lost it again. It happened to two windows in one
session, both running the second Claude account, on folders associated with that account's VS Code
profile.

## Evidence

The VS Code process every window belonged to had been started by this app, for a **Codex** account:

```
"...\Code.exe" -n d:\Work\example-site --profile van3 --disable-extension anthropic.claude-code
```

An affected window's extension host log, in the same VS Code session folder:

```
09:58:28 Extension host with pid 26108 started
09:58:28 ExtensionService#_doActivateExtension Anthropic.claude-code, startup: false, activationEvent: 'onWebviewPanel:claudeVSCodePanel'
10:00:01 Extension host with pid 26108 exiting with code 0
10:00:03 Extension host with pid 14448 started        <- the in-place folder switch
```

After that restart `Anthropic.claude-code` never appears again, while the whole `onStartupFinished`
cohort activates with no errors -- and the extension declares `onStartupFinished`, so an enabled one
would have been in that list. A window the app opened through the CLI while VS Code was already
running (same session, 09:53) activated it normally.

## Root cause

`ProfileExtensionArguments` adds `--disable-extension <the other provider's id>` to every launch, and
`--disable-extension` is, in VS Code's own help, "not persisted and ... effective only when the
command opens a new window". That holds while the CLI hands the request to a VS Code that is already
running: the flag then belongs to the window being opened.

When the CLI call is what *starts* VS Code, the flag is part of the **process** command line instead.
It goes into that process's environment service, where it outlives the window it was meant for and
applies to every window of the process -- so any window that reloads, which switching its folder
does, comes back with the extension disabled, whatever account that window runs. VS Code names this
state exactly as the user saw it: disabled by the environment.

So the first window of a VS Code session decided the rest of the session: because that first window
happened to be a Codex one, every later reload in the same VS Code process lost the Claude
extension.

## Fix

> Superseded the same day: the flags were removed entirely. See **History**. The first fix, as
> written at the time, was:

`ProfileExtensionArguments` now takes `vscodeAlreadyRunning` and returns nothing when it is false, so
the flags are only ever passed to a VS Code that is already up and can apply them per window.
`vscode_cli.cpp` works that out with `AnyVSCodeProcessRunning()` (a Toolhelp scan for `Code.exe` /
`Code - Insiders.exe`) and logs the line when it skips them.

The first window of a session is then pinned only by `--profile`, which is the mechanism that
survives a reload anyway (see README, "One assistant per window"): the VS Code profile carries its
own enabled extensions. The alternative -- keeping the flags and accepting the leak -- would have
left every reload in the session broken, which is the worse of the two, and disabling the extension
for the whole process is not something a per-window flag is allowed to do.

## Verification

Regression suite run: all checks pass, including a new one that `ProfileExtensionArguments` returns
nothing when VS Code is not yet running, for both a configured account and None. The app was rebuilt,
swapped in and restarted, and its log is clean (no `[WARN]`, no `[ERROR]`).

Not verified: the end-to-end case of starting VS Code from a cold machine through the app and then
switching a window's folder -- it needs every VS Code window closed first, which was not done during
the session. The process command line and the extension host logs above are what establish the cause.

## Detection added

A log line on every launch that starts VS Code, saying the other assistant's extension is being left
to the VS Code profile rather than disabled process-wide.

## History

- 2026-11-23: first fix -- `--disable-extension` passed only when VS Code is already running
  (7e97d99).
- 2026-11-23: **the flags were removed altogether**, which is the better fix. The first fix still
  passed them whenever VS Code happened to be up, so the window kept a per-window disable list that
  it lost on its next reload -- and then fell back to whatever the process carried. The recurrence
  that showed this: a window opened from the hub as a Claude account at 16:01:48 was tracked as
  `pid=20432` -- the **same** Electron main process started at 08:15 with the leaked flag, because on
  Windows every VS Code window lives in one main process, so a new window cannot escape the process
  argv. `Anthropic.claude-code` activated normally at 16:01:51 (the per-window list for a Claude
  account names only `openai.chatgpt`), the folder was switched in place to a worktree at 16:06:14,
  and the window came back at 16:06:16 without it while all 19 other extensions activated.

  Checking what the flags were for showed they were never load-bearing: each VS Code profile already
  installs only its own account's assistant (`User\profiles\<id>\extensions.json` -- the two Claude
  profiles have `anthropic.claude-code` and neither OpenAI extension; the Codex profile has
  `openai.chatgpt` + `openai.codex-audio` and no Claude extension), which is what the README already
  tells users to set up and what survives a reload. So the flags only ever disabled extensions that
  were not in the profile to begin with, while creating this bug. `ProfileExtensionArguments` and
  `AnyVSCodeProcessRunning` are gone, and no launch passes `--disable-extension` any more.
