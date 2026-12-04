# `vscb.exe` -- integrating another application with vscode-border

`vscb.exe` is a console program that drives the running vscode-border app.
It exists for one flow: an application that has a task to do asks which
assistant accounts are configured and what each is for, chooses the one that
suits the task, and asks for a working directory to be opened as that
account -- in a VS Code window, in a terminal AI CLI session, or both.

```
vscb profiles list --json                                   # what accounts exist, and what for
vscb open D:\Work\example-service --profile work --json     # open a working directory as one
```

`vscb describe --json` returns both halves plus its own documentation --
every command, option, field meaning and exit code -- in one call, so an
application (or an agent choosing an account for a task) needs no other
source at run time. **This document is the reference; `describe` is the
machine-readable form of it.**

---

# Part 1 -- Integrating

## Invoking it

| | |
|---|---|
| Location | `<repo>\bin\vscb.exe`, next to `vscode_border.exe`. Call it by full path unless `bin\` is on `PATH`. |
| Arguments | See the command reference below. Order of options doesn't matter. |
| `--json` | Always pass it from a program. Without it the output is a human-readable table whose layout is not a contract. |
| stdout | The answer. With `--json`, exactly one JSON object followed by a newline. |
| stderr | With `--json`, nothing. Without it, the error message on failure. |
| Encoding | UTF-8 when stdout is a pipe or a file (what a program sees). UTF-16 via the console API when it is a console. Never the machine's ANSI code page. |
| Exit code | The app's own verdict -- see the table below. Check it; don't parse the output to decide whether a call worked. |
| Concurrency | Requests are served one at a time. A second caller waits (up to its `--timeout`) rather than failing. Don't rely on parallelism. |
| Timeout | `--timeout <secs>`, 1-600, default 15. |

With `--json`, a program only ever needs to look at two things: the exit
code, and the single JSON object on stdout.

## Exit codes

| Code | Meaning | What an integrator should do |
|---|---|---|
| `0` | Done. | Read the JSON on stdout. |
| `2` | The command line is wrong. | A bug in the caller. Don't retry. |
| `3` | The app isn't running. | Nothing will work until it is. Tell the user, or start `vscode_border.exe`; don't retry in a loop. |
| `4` | No such account, or it is switched off. | Re-read `profiles list`; the user's configuration changed. |
| `5` | No such folder. | Check the path you sent. |
| `6` | The app tried to launch and couldn't. | Report it; the app's log says why (its tray menu > Open Log Folder). |
| `7` | The app was busy, timed out, or speaks another protocol version. | Safe to retry once after a moment. Busy means a dialog or menu is open in the app. |

## Preconditions

**Every command needs the app running.** There is no fallback that reads its
`config.ini` directly -- deliberately, so there is one source of truth for
what the accounts are and one place that decides whether an account may be
used. When the app is not running, every command exits `3` with:

```json
{"error": {"code": 3, "message": "vscode_border.exe isn't running (no CLI pipe). Start it and try again."}}
```

`vscb ping --json` is the cheapest way to check first.

**The user must have described their accounts** for a program to choose
between them intelligently -- see [Part 3](#part-3----what-the-user-has-to-set-up).
An account with no `purpose` and no `tags` still works; it just says nothing
about itself.

## Errors

Every failure, for every command, has the same shape on stdout under
`--json`:

```json
{"error": {"code": 4, "message": "no assistant account matches \"nosuch\"; `vscb profiles list` shows the handles"}}
```

`code` equals the process exit code. `message` is written for a person to
read -- show it, don't match on it.

## A worked integration

The whole intended flow: look at the accounts, pick one for the task, open
the folder as it.

```powershell
$vscb = 'D:\Src\example\bin\vscb.exe'

$accounts = (& $vscb profiles list --enabled-only --json | ConvertFrom-Json).profiles
if ($LASTEXITCODE -ne 0) { throw 'vscode-border is not available' }

# Choose on what the user said each account is for.
$account = $accounts | Where-Object { $_.tags -contains 'work' } | Select-Object -First 1
if (-not $account) { $account = $accounts[0] }

$result = & $vscb open 'D:\Work\example-service' --profile $account.handle --mode window --json |
    ConvertFrom-Json
if ($LASTEXITCODE -ne 0) { throw $result.error.message }
"opening as $($result.profile.handle)"
```

```python
import json, subprocess

VSCB = r"D:\Src\example\bin\vscb.exe"

def vscb(*args):
    """Returns (exit_code, parsed_json). Never raises on a CLI-level failure."""
    done = subprocess.run([VSCB, *args, "--json"], capture_output=True)
    body = json.loads(done.stdout.decode("utf-8")) if done.stdout.strip() else {}
    return done.returncode, body

code, body = vscb("profiles", "list", "--enabled-only")
if code != 0:
    raise RuntimeError(body.get("error", {}).get("message", "vscode-border is not available"))

def suits(account, task_tags):
    return bool(task_tags & set(account["tags"]))

accounts = body["profiles"]
account = next((a for a in accounts if suits(a, {"work"})), accounts[0])

code, body = vscb("open", r"D:\Work\example-service", "--profile", account["handle"], "--mode", "window")
if code != 0:
    raise RuntimeError(body["error"]["message"])
```

Both examples pick by `tags`. Picking by `purpose` -- handing the accounts'
`purpose` lines to a model along with the task -- is the case `describe`'s
`choosing` field exists for.

## Rules an integrator should know

**`open` returns before the window exists.** It reports that the launch was
handed off, not that anything is on screen. A VS Code window takes a moment
to appear, and the app only adopts it once it does. Use `windows list` to
see it arrive; don't assume it is there the instant `open` returns.

**`open` on an already-open folder does not make a second window.** VS Code
keeps one window per folder, so this reactivates the existing one. That
makes `open --mode window` close to idempotent -- but if you *want* to raise
an existing window, `focus` says plainly whether it found one, where `open`
would not.

**Check before you launch.** `windows list` tells you whether the folder is
already open and whether its assistant is busy, which is usually what you
want to know before opening anything:

```powershell
$open = (& $vscb windows list --json | ConvertFrom-Json).windows
$already = $open | Where-Object { $_.folder -eq 'D:\Work\example-service' -and $_.kind -eq 'window' }
if ($already -and $already.ai_status -eq 'working') { 'busy; leaving it alone' }
```

**Folder paths are normalised for you.** Pass whatever form you have --
relative, forward slashes, trailing separator, mixed case. A relative path is
resolved against **the calling process's** working directory, not the app's,
so it means what you expect. What comes back is the normalised absolute form,
which is what `windows list` and `recents list` entries can be compared
against; comparisons are case-insensitive.

**A switched-off account is refused, not ignored.** The user turns one off
with `profile_<n>_enabled=false`; the app's own menus won't offer it, and
`open` exits `4` rather than quietly using a different one.

**`usage` has three states, not two.** `null` means the account has no usage
at all (switched off, or usage monitoring off for it). An object with both
percents `null` and `available: true` means the first read hasn't come back
yet. Only treat numbers as a budget when they are actually there.

**Don't poll hard.** Nothing here is expensive, but every call goes to the
app's UI thread. For watching a launch arrive, a second or two between
`windows list` calls is plenty.

---

# Part 2 -- Command reference

Common options: `--json` (machine-readable output), `--timeout <secs>`.
`--include-paths` adds account folder paths, which are left out by default
so ordinary output carries no local paths.

## `vscb describe [--include-paths]`

Every command, field meaning, exit code and account in one document -- the
machine-readable form of this reference. Read it once at startup if you want
to avoid hardcoding anything.

```json
{
  "protocol_version": "1",
  "summary": "Controls vscode-border: lists the assistant accounts ...",
  "choosing": "Pick an account by reading each one's purpose and tags, then pass its handle to ...",
  "commands": [{"name": "open", "summary": "...", "usage": "vscb open <folder> ..."}],
  "fields": {"handle": "Pass this to --profile. ...", "...": "..."},
  "exit_codes": {"0": "ok", "2": "the command line is wrong", "...": "..."},
  "profiles": [ ... as profiles list ... ]
}
```

## `vscb profiles list [--enabled-only] [--include-paths]`

The configured accounts, in configuration-slot order. This is the first half
of the intended flow.

```json
{"profiles": [
  {"handle": "work", "slot": 1, "key": "work", "type": "Claude", "name": "Work",
   "purpose": "Work repos: org access, internal packages", "tags": ["work", "private"],
   "enabled": true, "has_cli": true, "cli_command": "claude", "vscode_profile": "",
   "usage": {"session_percent": null, "weekly_percent": null, "stale": true, "available": true}},
  {"handle": "slot:2", "slot": 2, "key": "", "type": "Codex", "name": "Personal",
   "purpose": "Side projects and open source", "tags": ["personal"],
   "enabled": true, "has_cli": true, "cli_command": "codex", "vscode_profile": "",
   "usage": {"session_percent": 12.0, "weekly_percent": 48.0, "stale": false, "available": true}},
  {"handle": "paused", "slot": 3, "key": "paused", "type": "Claude", "name": "Paused",
   "purpose": "", "tags": [], "enabled": false, "has_cli": true, "cli_command": "claude",
   "vscode_profile": "", "usage": null}
]}
```

| Field | Meaning |
|---|---|
| `handle` | **What to pass to `--profile`.** The user's short name for the account, or `slot:<n>` when they set none. |
| `slot` | Its `profile_<n>_*` slot, 1-10. |
| `key` | The short name itself, `""` when unset. `handle` is what you use. |
| `type` | `Claude` or `Codex` -- which assistant the account belongs to. |
| `name` | Display name, as the app's menus show it. May be `""`. |
| `purpose` | The user's one-line description of what the account is for. `""` when they wrote none. |
| `tags` | The user's own labels, lowercased, in the order written. `[]` when none. |
| `enabled` | `false` means switched off: `open` refuses it. `--enabled-only` leaves these out. |
| `has_cli` | Whether this assistant has a terminal CLI, i.e. whether `--mode cli` works for it. |
| `cli_command` | The CLI's command name (`claude`, `codex`), `""` when it has none. |
| `vscode_profile` | The VS Code profile its windows open with, `""` for VS Code's own choice. |
| `usage` | Last-known usage, or `null`. See the three states above. |
| `account_folder`, `id` | Only with `--include-paths`: the account folder, and the app's internal ID. |

## `vscb profiles get <account> [--include-paths]`

One account, named [the same ways](#naming-an-account) `--profile` names it.
Exits `4` for an unknown or switched-off account, and for `none`.

```json
{"profile": { ... one element of the array above ... }}
```

## `vscb open <folder> [--profile <account>] [--mode window|cli|both]`

Opens `<folder>` as an account. `<folder>` is the working directory: the
folder VS Code opens, and the directory a CLI session starts in. Omit it for
an empty VS Code window, or a CLI session in the user's profile folder.

`--mode` defaults to `window`. `--profile` defaults to `none` -- no
assistant. `--mode cli` with an account whose assistant has no terminal CLI
exits `2` rather than silently using a different account.

```json
{"accepted": true, "folder": "D:\\Work\\example-service", "mode": "window",
 "profile": {"handle": "work", "name": "Work", "type": "Claude"},
 "opened_window": true, "opened_cli": false,
 "note": "The window or terminal appears a moment later; `vscb windows list` shows it once it is there."}
```

`profile` is `null` when the folder was opened with no assistant. Exits `5`
for a folder that doesn't exist, `4` for the account, `6` when the app tried
and failed.

## `vscb focus <folder>`

Brings the window already open on `<folder>` to the front. A VS Code window
wins over a terminal on the same folder. Exits `0` either way -- read
`focused` to find out which happened.

```json
{"focused": true, "folder": "D:\\Work\\example-service", "window": { ... as windows list ... }}
```

```json
{"focused": false, "folder": "D:\\Work\\example-service", "reason": "no tracked window has that folder open"}
```

## `vscb windows list`

Everything the app is tracking right now -- VS Code windows and hub-launched
AI CLI terminals.

```json
{"windows": [
  {"label": "example-service - main", "folder": "D:\\Work\\example-service", "kind": "window",
   "profile": {"handle": "work", "name": "Work", "type": "Claude"}, "profile_known": true,
   "ai_status": "working", "empty_window": false, "loading": false, "hwnd": 4131640}
]}
```

| Field | Meaning |
|---|---|
| `label` | What the app shows for it (repo and branch, or the user's alias). |
| `folder` | Normalised absolute path, `""` when the app can't tell. |
| `kind` | `window` for a VS Code window, `cli` for a terminal running an AI CLI session. |
| `profile` | The account it runs, or `null`. |
| `profile_known` | `false` when the app can't tell -- a window it didn't launch and has no evidence about. `profile` is then `null`; it does **not** mean "no assistant". |
| `ai_status` | `working`, `attention`, `waiting`, or `none`. |
| `empty_window` | A window with no folder open. |
| `loading` | Still settling; its `label` and `folder` may change shortly. |
| `hwnd` | Its Win32 window handle, as a number. Informational. |

## `vscb recents list [--max <n>]`

Folders the app itself has opened, newest first. Not VS Code's own recent
list -- this one includes folders only ever opened as a CLI session.

```json
{"recents": [
  {"folder": "D:\\Work\\example-service", "kind": "window",
   "profile": {"handle": "work", "name": "Work", "type": "Claude"}, "exists": true}
]}
```

`exists: false` is kept deliberately: a folder that comes back -- a worktree
recreated at the same path -- keeps its place.

## `vscb ping`

Whether the app is running, and which version answered.

```json
{"protocol_version": "1", "pid": 29060, "exe": "D:\\Src\\example\\bin\\vscode_border.exe",
 "uptime_seconds": 0, "tracked_windows": 0, "profiles": 3}
```

## Naming an account

`--profile` accepts, in this order:

1. `profile_<n>_key` -- the short handle the user chose (`work`, `personal`).
2. `slot:<n>` -- the configuration slot, for an account with no key.
3. `profile_<n>_name`, case-insensitively, when only one account has it.
4. The internal ID (`claude:c:\users\...`), which `--include-paths` reports.
5. Nothing at all, or `none`: no assistant.

**Prefer `handle` from `profiles list`** -- it is exactly 1 or 2, and it is
what the field documentation points at. A name two accounts share resolves
to neither (exit `4`) rather than to whichever came first, which would
launch the wrong account and look like it had worked.

## Stability

- The command line, the JSON documents and the exit codes are the contract.
- New fields may be added to a JSON object. Don't fail on unknown fields.
- The text output without `--json` is for people; its layout is not a
  contract.
- The pipe between `vscb.exe` and the app is private and versioned. Both are
  built together, so they cannot disagree -- but a half-finished install
  (one updated, one not) exits `7` saying so rather than misreading a reply.
- `protocol_version` is reported by `ping` and `describe`. It changes only if
  the wire format does, which an integrator is unaffected by.

---

# Part 3 -- What the user has to set up

Three keys per account slot in the app's `config.ini` exist only for this
CLI, and change nothing about how the app behaves:

```ini
profile_1_key=work
profile_1_purpose=Work repos: org access, internal packages
profile_1_tags=work,repos,private
```

- **`_key`** is the account's public handle: 1-32 characters of `a-z`, `0-9`,
  `-` or `_`, lowercased, unique across slots. Anything else is ignored with
  a warning in the app's log, and the account answers to `slot:<n>` instead.
- **`_purpose`** is one line of prose. **`_tags`** is a comma-separated list,
  lowercased, blanks and duplicates dropped. Both are free text the app
  never interprets -- it only reports them -- and they are the only thing
  that says what an account is *for*.

A key exists because the app's internal account ID is the provider plus the
account folder. Using that as a command-line argument would put a local path
into another program's configuration and break the moment the folder moved.

---

# Part 4 -- Why it is shaped this way

**A console exe of its own, not a mode of the app.** `vscode_border.exe` is
built `-mwindows`. A GUI-subsystem process cannot write to its caller's
stdout in a way shells reliably capture or redirect, and `cmd` does not wait
for one. A CLI whose whole purpose is being consumed by other programs needs
stdout and an exit code, so it needs the console subsystem.

**The launch goes through the running app, not the client.** A launch is
only a *tracked* launch because of state that lives in the app's process:
`NoteProfileLaunch` (`assistant_profile.h`) pairs the folder with the
account for the window about to appear, and that record exists only there
and only as long as the window. The hub item, the border, the focus-trace
record, AI-CLI terminal adoption (`ai_terminal.h`) and the `recents.ini`
write are all in-process too, and two processes writing that file would
race. A client that ran `code` itself would produce an untracked window with
a guessed account badge.

**A named pipe, not `WM_COPYDATA`.** A reply needs a real channel, and a
missing pipe is a definite answer ("the app isn't running") rather than a
guess. The pipe is per-user and carries an explicit DACL granting only the
current user and SYSTEM: a request starts processes with this user's
environment and account folders, so the default pipe access rules are not
enough.

**Requests are `key=value` lines; replies are JSON.** The app would need a
JSON *parser* to read requests, and a line-based format -- the same shape as
`config.ini` and the app's other state files -- needs none. Replies only
need writing. Each reply carries both a JSON document and a text rendering,
both built by the app, so the client needs no parser either and the two
renderings cannot describe different fields.

**Requests run on the UI thread.** Everything a request calls into
(tracking, overlays, launches) is single-threaded by design. The pipe is
served on a worker thread that marshals each request to the UI thread with
`PostMessage` -- the pattern the usage workers already use. A request the UI
thread cannot reach within five seconds (it is showing a modal) is refused
with exit code `7` rather than left hanging, so a caller's script never
wedges.

**`focus` grants the foreground away first.** Windows only lets the
foreground process hand the foreground on. The app is not foreground when it
serves the request, so without `AllowSetForegroundWindow` from the client the
window would flash in the taskbar instead of coming forward.

---

# Part 5 -- What the tests cover

`tests/run.ps1` exercises both sides of the format and all of the payload
building, with no pipe, no desktop and no VS Code install:

- Request and reply round trips, including values holding the format's own
  delimiters, newlines, backslashes, quotes and non-ASCII text; a protocol
  version mismatch, a missing verb, and replies that are truncated or claim
  more JSON than they sent.
- The JSON writer: quotes, backslashes, tabs, control characters, UTF-8, and
  empty objects and arrays.
- `key` and `tags` parsing: trimming, lowercasing, length and character
  limits, keys that could be read as a slot selector or a path, duplicate
  keys across slots, and the `slot:<n>` fallback.
- Selector resolution: key, slot, name, internal ID, `none`, the empty
  selector, an unknown account, a switched-off account, and a name two
  accounts share.
- The payloads: that the listing reports handle, purpose, tags, type,
  enablement and CLI support; that no account folder appears unless asked
  for; `--enabled-only`; `describe`'s three sections and that it spells out
  each command's usage without truncating it; and that an empty
  configuration produces valid JSON and an explanation rather than an empty
  table.

Not covered by the suite, and verified by running the app: the pipe
transport, and the launches a request ends in.
