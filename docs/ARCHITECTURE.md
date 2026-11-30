# Architecture notes

This document records the non-obvious design decisions in
`src/vscode_border.cpp` -- the "why", not the "what" (the code comments
cover the what). Written up so a future change doesn't accidentally
re-introduce a bug that was already found and fixed once.

## Why a custom-drawn overlay instead of Windows' native border-color API

Windows 11 exposes `DWMWA_BORDER_COLOR` via `DwmSetWindowAttribute`, which
recolors a window's native frame directly -- no extra window, no drawing
code. The first version of this app used exactly that. It was abandoned for
two reasons, found the hard way:

1. **It silently depends on a system personalization setting.** With
   "Show accent color on title bars and window borders"
   (`HKCU\Software\Microsoft\Windows\DWM\ColorPrevalence`) turned off,
   Windows renders a default gray border and ignores the app-requested
   color -- `DwmSetWindowAttribute` still returns `S_OK`. This was only
   diagnosed by sampling actual screen pixels and finding gray instead of
   the requested RGB.
2. **It cannot control thickness.** Only color is exposed; thickness is a
   fixed OS metric. The only way to change it is a global registry border
   width that affects every window on the system, not just VS Code.

The overlay approach draws its own thin layered popup window per VS Code
window instead, so it works regardless of that system setting and thickness
is just a config value.

## Z-order: `SetWindowPos(w, insertAfter, ...)` puts `w` *behind* `insertAfter`

This is the single easiest thing to get backwards in this codebase.
`hWndInsertAfter` names the window that ends up **in front of** the window
being positioned -- not behind it. To put the overlay in front of its
target, you must insert the overlay behind whatever currently sits in front
of the target:

```cpp
HWND aboveTarget = GetWindow(target, GW_HWNDPREV); // window currently in front of target
SetWindowPos(overlay, aboveTarget, ...);           // overlay now sits between them
```

**The trap:** once the overlay is correctly stacked, `GetWindow(target,
GW_HWNDPREV)` returns the overlay itself. A single combined
`SetWindowPos(overlay, aboveTarget, x, y, ...)` call reused for every sync
becomes self-referential on the second call onward and silently stops
applying updates -- the overlay freezes in place forever, looking exactly
like a "stuck" bug rather than a logic bug. `SyncOverlay` splits this into
two calls: an unconditional `SWP_NOZORDER` move, and a separate Z-order fix
that's skipped entirely once the overlay is already correctly stacked.

## Tight border: `DWMWA_EXTENDED_FRAME_BOUNDS`, not `GetWindowRect`

`GetWindowRect` on a modern Win32 window includes an invisible resize
hit-test margin -- about 7px larger than what's actually visible on every
side except the top. Inflating that rect outward by the border thickness
leaves a visible gap between the window and the border. `DwmGetWindowAttribute(hwnd,
DWMWA_EXTENDED_FRAME_BOUNDS, ...)` gives the true visible bounds instead,
confirmed by measuring both and comparing to the overlay's actual rect.

Those bounds are always in physical pixels, while the app declares no DPI
awareness, so on a scaled monitor (e.g. 150%) every other rect it sees --
and the position it gives the overlay -- is DPI-virtualized. Used as-is,
the border lands far right of and below the window and ~1.5x too big.
`GetVisibleWindowRect` maps the frame into the app's space through the
window rect, read once normally and once under a per-monitor-v2 thread
context; on a 100% monitor the two match and nothing changes. Every rescan
also measures each border's real on-screen position against the window
(`CheckOverlayPlacement` in `tracking.cpp`, via `dpi_util`) and logs a
`[WARN]` if it stays off; snapshots flag the same as `MISPLACED on screen`.
See `bugs/2026-10-27-border-misplaced-on-scaled-monitor.md`.

## Window detection: which events, and why more than one

A VS Code window is tracked when `CandidateWindowKindOf` calls it a
candidate (visible, unowned, not a tool window, `Chrome_WidgetWin_1` class,
non-empty title) *and* its process is `Code.exe`/`Code - Insiders.exe`.

A terminal window (`CASCADIA_HOSTING_WINDOW_CLASS` for Windows Terminal,
`ConsoleWindowClass` for the console host) is a candidate too, but is only
tracked when `ai_terminal.cpp` recognizes it as the window of an AI CLI
session this app launched -- by the title the launch set, or by the process
it started. No other terminal is ever tracked: its account and working
folder would be guesses, and those are what the item's badge, border color
and AI status are built on. Everything downstream is the same code either
way; what differs is that a terminal's label, folder and account come from
the launch instead of from its title, which the CLI owns and keeps
rewriting.

Several events can trigger a (re-)check, each catching a case the others
miss:

| Event | Why it's needed |
|---|---|
| `EVENT_OBJECT_CREATE` / `EVENT_OBJECT_SHOW` | The obvious "a window appeared" signal. |
| `EVENT_OBJECT_NAMECHANGE` | A new window is often shown *before* its title is set. Without this, a window whose title was empty at SHOW-time would sit untracked until the next safety-net rescan. It is also where a hidden terminal window is claimed for the launch that opened it, before it is trackable at all -- the launch's title is only a reliable name for the window until the CLI replaces it, which under the console host can happen while the window is still hidden. For a window already tracked as a CLI terminal, a retitle is ignored outright: there, it is the CLI reporting what it is doing. |
| `EVENT_OBJECT_DESTROY` | Removes the overlay and frees the window's color slot. |
| `EVENT_OBJECT_LOCATIONCHANGE` | Move/resize/Z-order/visibility changes -- keeps the overlay glued to its target. |
| `EVENT_SYSTEM_FOREGROUND` | Bringing a window to the front (e.g. alt-tab) is a pure z-order change with no move/resize, which `LOCATIONCHANGE` isn't reliably fired for. Without this, the overlay only restacks itself on the next safety-net rescan -- a noticeable lag when switching back to a VS Code window. |

## Why there's still a periodic rescan, and what else was considered

`SetWinEventHook` with `WINEVENT_OUTOFCONTEXT` (what this app uses) is
documented by Microsoft as able to silently skip a notification if the
receiving app doesn't process it fast enough. There is no purely
event-driven guarantee with this API. The rescan timer
(`rescan_interval_ms` in config, default 1500ms) exists purely as a cheap
backstop for that documented gap -- not as the primary detection mechanism
(it rarely if ever fires the actual tracking decision; the event hooks do).

Two alternatives were considered and rejected:

- **`WINEVENT_INCONTEXT` hooks** -- same API, but Windows injects a DLL
  into every process that fires the event (including every VS Code
  process) and runs the callback synchronously in-process. More reliable
  delivery, but requires shipping and injecting a DLL system-wide, which is
  exactly the kind of behavior antivirus/EDR software flags. Not a good
  trade for a small utility.
- **`RegisterShellHookWindow`** -- an older, message-based mechanism (what
  classic taskbar-replacement tools use) delivering `HSHELL_WINDOWCREATED`
  / `HSHELL_WINDOWDESTROYED` as window messages instead of hook callbacks.
  Same reliability class as `SetWinEventHook`, just a different pipe -- not
  meaningfully more guaranteed, so not worth the added code path.

## Performance-sensitive design choices

See [PERFORMANCE.md](PERFORMANCE.md) for the full review and measured
numbers. In summary, three choices matter most:

1. **Per-process-scoped `LOCATIONCHANGE`/`DESTROY` hooks.** These two
   events are hooked with `idProcess` set to each tracked window's owning
   PID (ref-counted, since one VS Code process can own several windows),
   not globally. A global registration would mean every window move/resize
   from *every app on the desktop* invokes this app's callback.
2. **Cheap checks before expensive ones.** `TrackWindow` runs the
   in-process checks (class name, visibility, owner, title) before the one
   call that's an actual kernel round-trip (`OpenProcess` +
   `QueryFullProcessImageNameW`). The periodic rescan calls `EnumWindows`
   over every top-level window on the desktop, so this ordering matters.
3. **No full-buffer clear in `PaintOverlay`.** `CreateDIBSection` always
   returns a freshly committed buffer, which Windows guarantees is already
   zero-filled. An explicit `ZeroMemory` over the whole buffer would be a
   second full-buffer pass for no benefit.

## Label text: scraped from the window title, no other source exists

`window_title.cpp` derives the border label entirely from `GetWindowTextW`
-- there is no VS Code API or IPC an external Win32 process can use to ask
"what folder/repo is this window showing". This was confirmed by probing
`SHGetPropertyStoreForWindow` on live VS Code windows: it returns zero
properties (unlike, say, Chrome, which populates
`AppUserModel_RelaunchCommand`). Title scraping plus
`EVENT_OBJECT_NAMECHANGE` (see the window-detection table above) is the
only zero-cost option, so `ParseVSCodeTitle`'s parsing is tuned to this
repo's actual `window.title` setting:

```
${activeRepositoryName} - ${activeRepositoryBranchName} - ${folderName} - ${appName}
```

(the trailing ` - Visual Studio Code` is stripped before parsing)

Outside a git repo the first two placeholders collapse to a literal `"-"`
each (see the comment on `ParseVSCodeTitle` for the exact title shapes this
produces), and the default un-customized VS Code title (`"file - folder"`
or just `"folder"`) is also handled as a fallback. If this setting changes,
`ParseVSCodeTitle` needs a matching update.

Because `${activeRepositoryName}` shows a git worktree's own folder name
rather than the main repo's, `worktree_resolver.cpp` separately maps that
back to the main repo name -- see the comments there for how.

## Known issue: label can occasionally blink

The label chip sits just inside the border, overlapping the target
window's own top-left corner (where VS Code renders its own title bar/tab
area). VS Code repaints that area on every focus change; our overlay
repaints its own layered surface independently via `UpdateLayeredWindow`.
Since these are two separate top-level windows compositing over the same
pixels, there's no Windows API to guarantee DWM always composites ours
*after* VS Code's -- occasionally it doesn't, and VS Code's real title
flashes through for a single frame before our label re-covers it.

Confirmed via `verbose_logging`: during a reproduction, the log showed only
repeated `EVENT_SYSTEM_FOREGROUND` events with no `REPAINT`/`HIDE` from our
own code, ruling out a bug in our repaint logic -- this is a genuine DWM
compositing-order race between two independent windows, not something we
control.

The only real fix is to never share pixels with the target's own content
in the first place (e.g. drawing the label entirely above the border,
outside the window's bounds, in space this app exclusively owns -- this
was prototyped and confirmed to eliminate the blink). That was reverted by
request in favor of keeping the label inset into the border's corner
(cosmetic preference), accepting the occasional blink as a known,
extremely minor trade-off.

## Why `claude_status.ini` state isn't cached in memory, unlike aliases

`label_alias.cpp`'s alias map is loaded once and cached, only re-read from
disk on an explicit trigger (`ReloadAliases`, `RefreshAllLabels`) -- safe
because the only writer of that file is this app itself, so it always knows
when its own cache goes stale.

`claude_status.cpp` can't use that pattern: its files are written by
`claude_status_hook.ps1`, an entirely separate process (or several, one per
live Claude Code session) invoked by Claude Code's own hooks, completely
outside this app's control or knowledge. There's no event this app could
hook to learn "the status changed" the way a WinEvent hook tells it a
window moved. `LoadClaudeStatuses()` re-reads the small `claude_status\`
directory from disk on every call instead, which is acceptable because
`SyncProjectListHud()` (its only caller) already runs frequently -- nearly
every relevant WinEvent for a tracked window, plus the periodic rescan --
so this doesn't introduce a new I/O cadence, just adds a bit of work to one
that already exists.

## AI status: follow Claude Code, background work included

The AI status indicator mirrors Claude Code's view of a session and never
makes up its own idea of "busy". "Claude Code" here means Claude Code as a
whole (the CLI), not just what the VS Code extension's panel happens to
show. A session is Working when either:

- a turn is in progress (Claude Code's `session_state_changed` says
  `running`), or
- the turn has ended but Claude Code is still tracking background work for
  the session: a command Claude started in the background, one the user sent
  there with Ctrl+B, or a background subagent. The CLI shows these in its
  footer and in `/tasks`.

It doesn't matter how the task started or how it ends (finishes, fails, or
gets stopped). While Claude Code lists it as running, the session is
Working. Left out, because Claude Code itself keeps them out of activity
indicators or because nothing is actually running:

- **Ambient tasks.** Claude Code marks live-update watchers (type `monitor`)
  and its own housekeeping (`dream`, `auto-mode scan`, `memory import`) as
  ambient and tells hosts to exclude them from activity indicators. The hook
  payload carries no ambient flag, so these are matched by type.
- **Teammates.** A teammate stays registered while idle, waiting to be
  messaged.
- **Scheduled wakeups** (`ScheduleWakeup`, `/loop`, crons). Nothing runs
  until one fires, and firing starts a new turn.
- **Programs a command started detached** (`Start-Process`, a server
  spawned and left running). Claude Code only tracked the command that
  launched them, which has ended, so the indicator doesn't count them either.

How it's wired:

- `Stop` / `StopFailure` / `SubagentStop` carry `background_tasks`, the
  running/pending backgrounded tasks. Claude Code's own schema describes it
  as letting hooks "distinguish 'session is done' from 'session is paused
  waiting for background work to wake it'". `claude_status_hook.ps1` writes
  Working when any counted task is in it, and records their ids with the
  transcript's current length.
- A task that finishes normally wakes Claude for a new turn
  (`UserPromptSubmit`, then `Stop`), which rewrites the status file.
- A task stopped while the session is idle (from the panel or `/tasks`)
  wakes nothing: no turn, no hook. Claude Code does queue the task's
  `<task-notification>` into the transcript, so `claude_provider.cpp` reads
  the transcript past the recorded length and shows Waiting once every
  recorded task has one.

When the indicator looks wrong, first find out what Claude Code reports for
that moment: reproduce the case headless and record its stream-json events
(`claude.exe -p --input-format stream-json --output-format stream-json
--verbose` with `CLAUDE_CODE_EMIT_SESSION_STATE_EVENTS=1`).
`session_state_changed` shows the turn state, and `background_tasks_changed`
/ `task_started` / `task_updated` / `task_notification` show the background
work. Then make the indicator match.

### Decision history

Recorded so a future change can see what was tried and why it moved.

**Before 2026-10-08: background work counts.** A `Stop` with a running
background task, or a pending one-shot wakeup, stayed on Working. This
followed the "is this session still busy" logic in claude.exe 2.1.281.

**2026-10-08: follow the session state only.** A hung command that had been
sent to the background with Ctrl+B left the indicator on Working forever,
while Claude Code reported the session idle. Checked against claude.exe
2.1.292: a local session goes idle the moment the turn ends, and goes active
again only when the task finishes and wakes Claude. The busy logic used
before turned out to be the one for cloud-hosted sessions. The rule became
"show exactly what `session_state_changed` says", so a `Stop` always meant
Waiting.

**2026-10-17: follow Claude Code as a whole, background work included.**
With a background command running, the indicator showed Waiting. That
matched the session state, but the session clearly wasn't done: Claude was
going to wake up with the result. The VS Code extension's panel shows no
background-task indicator at all, which made the session look idle there.
The CLI does show background tasks (footer, `/tasks`). The rule was
clarified: "follow Claude Code" means Claude Code in general, not the
extension's panel. A background task belongs to the session that started
it and is stopped when that session closes, so it is fair to count it as
that session's work. Background work counts again, whoever started it and
however it ends.

What changed from the pre-2026-10-08 version:

- **The hung-command case is accepted, not prevented.** A hung background
  command keeps the indicator on Working, just as the CLI keeps listing
  it. The fix is to stop the task, not to change the indicator.
- **Wakeups no longer count.** Nothing runs until one fires.
- **A task stopped while idle is caught.** The old version would have
  stayed on Working forever. Checked against claude.exe 2.1.301 with a
  headless session and a `stop_task` control request (what the panel sends):
  the task went to `killed`, `background_tasks_changed` went empty, the
  session stayed `idle`, and no hook fired. The only lasting trace is the
  `<task-notification>` queued into the transcript, which is what the
  provider now watches.

## Focus tracing: why every activation goes through one wrapper

Reported symptom: "all the VS Code taskbar thumbnails are highlighted at
once". That state is Windows' *flashing* / wants-attention highlight, and
there is no Win32 call that asks a window whether it is currently in it --
so it can only be diagnosed from the conditions that produce it, recorded
as they happen. `focus_trace.*` exists for that. Every `SetForegroundWindow`
in this app goes through `RequestForeground`, and every desktop foreground
change (from the global `EVENT_SYSTEM_FOREGROUND` hook) goes through
`NoteForegroundChange`.

Three things can produce the symptom, and the trace distinguishes them:

1. **A denied `SetForegroundWindow`.** Documented behaviour: when the caller
   does not hold the foreground-activation right, the system highlights the
   target's taskbar button instead of activating it. One denial highlights
   one window; several denials highlight several. Logged as `[WARN] focus
   denied` with the target, the window that held the foreground instead, and
   whether this app held it. The highlight is then cancelled -- see below.
2. **A burst of activation requests from this app.** Sweeping the cursor
   across the project-list HUD with `project_list_activate_on_hover=true`
   asks to activate every item it crosses. Logged as `[WARN] focus storm`
   with reason `hud-hover`.
3. **Several VS Code windows activating themselves.** Nothing here calls
   `SetForegroundWindow` on this path, so without `NoteWindowLaunchRequest`
   recording the launch it would look like an unexplained storm.

Case 3 is what the trace caught on its very first run, and the mechanism is
worth stating plainly because it is not obvious: `code -n <path>` on a folder
VS Code already has open does **not** create a second window. It activates
the existing one. `OpenAllFavourites` used to run that for every saved
favourite unconditionally, so on a desktop where the favourites were
already open it fired several activation requests at several existing
windows back to back, and every window that lost the race was left
highlighted. Confirmed from the log: 4 windows tracked before the launch,
still 4 after, with the foreground bouncing across 3 of them inside about
1.7s.

The fix was for Open All to launch only the favourites whose folders were
not already open (the project-list HUD entries' resolved paths). Open All
has since been removed: favourites now open one at a time from the "+"
menu, so this app no longer launches several windows at once.

### A denied request cancels the highlight it caused

The project-list HUD is `WS_EX_NOACTIVATE`, so clicking it never makes this
process the foreground one -- every `hud-click` activation runs with
`weHeldForeground=0` and rides the other rule that grants the right: *the
calling process received the last input event*. That normally holds (the
click went to the HUD), which is why the overwhelming majority of HUD clicks
are granted.

It stops holding when a taskbar flyout is up. Clicking VS Code's taskbar
button -- one grouped button for all its windows -- opens the thumbnail list
(`XamlExplorerHostIslandWindow`), which takes the foreground; a HUD click
landing in that moment is refused. The user-visible result is a VS Code
taskbar thumbnail pulsing a few times and then settling, seconds after a
click that appeared to do nothing -- one denial, not a burst, because the
taskbar repeats the pulse on its own. That was once the whole source of
`focus denied` warnings; it is now avoided up front -- see *A click past a
taskbar flyout* below.

`RequestForeground` now clears that state with `FlashWindowEx(FLASHW_STOP)`
whenever an `ExternalWindow` request is refused: once inline, and once more
after 250 ms via a thread timer, because the system does not guarantee the
highlight is applied before `SetForegroundWindow` returns and an inline-only
cancel can lose that race. The settle pass logs a line of its own -- there
is no Win32 call that reports whether a taskbar button is flashing, so that
line is the only evidence it ran.

What this deliberately does **not** do is retry the activation. Re-asking
behind the user's back would be this app fighting them for the foreground,
and for the flyout case it would not work anyway (below). The click is
dropped; only the misleading pulse is taken back. The `[WARN]` stays,
because a click that silently did nothing is still worth knowing about.

### A minimized target is restored, then given time to come forward

Restoring a window owned by another process activates it -- but asynchronously:
`ShowWindow(SW_RESTORE)` returns long before that activation reaches the
foreground. The hub used to restore a minimized target and ask for the
foreground in the next statement, in a gap where neither this app nor the
target was foreground, so the request was refused and warned about as a lost
click one line before the log showed the window arriving. One of 41 hub
activations in the run that found it, and the only `focus denied` in the log
at all -- see `bugs/2026-11-02-focus-denied-on-minimized-restore.md`.

`RequestForegroundRestoringIfMinimized` handles that case: restore, take
attribution for the foreground change the restore is about to cause (so it
reads `source=hud-click` rather than `external`, and is not filed as churn),
then after the same 250 ms settle delay either record that the restore
granted it by itself or make the ordinary request and warn if *that* is
refused. No request is made before the settle pass, so this is not the retry
the previous section rules out.

### A click past a taskbar flyout

Cancelling the pulse left the click itself lost, and in practice that was
not rare: the log showed seven denials in one day, every one of them a HUD
click with the thumbnail flyout holding the foreground, and every one
followed a second later by the same click again -- the user retrying,
because nothing had happened. The gesture is natural: click VS Code's
taskbar button to pick a window, then use the HUD instead of a thumbnail.

What does not work was established with a test harness (a
`WS_EX_NOACTIVATE` topmost window standing in for the HUD, clicked via
`SendInput` after the harness itself had opened the flyout, targeting a plain
window in a separate process). With the flyout up, every one of these was
refused: plain `SetForegroundWindow`; a dummy `SendInput` first;
`SwitchToThisWindow`; an injected Alt tap; an injected Escape (which does not
even close the flyout); minimize + restore; and `AttachThreadInput` to the
flyout's thread -- which did make the harness the foreground process, and the
request was *still* refused. Nothing aimed at another window is granted while
the flyout is up, so waiting and retrying is no fix either; the flyout stayed
up for 3 s untouched. Control: the same click with no flyout was granted.

What does work is letting the flyout be deactivated, which a
`WS_EX_NOACTIVATE` click can never do. So while the flyout holds the
foreground and the cursor is over the HUD, `SetHudClickActivates` lifts
`WS_EX_NOACTIVATE`: the click activates the HUD the ordinary way (a system
activation, always allowed), which dismisses the flyout and makes this
process the foreground one, and the item's activation on button-up is then
granted. 5 of 5 in the harness; confirmed in the real app, where the trace
reads `before:` the HUD, `weHeldForeground=1`, `after: (== target)`. The
style goes back on button-up, on mouse-leave, and on the first mouse move
after the flyout is gone -- a click with no flyout involved behaves exactly
as before. It has to be done on hover rather than on the click: the style is
consulted before any message reaches the HUD, and no `WM_MOUSEACTIVATE`
arrives for a no-activate window to change its mind in.

The same holds for the shell's other panels, which `ForegroundIsTaskbarFlyout`
now recognises too: Quick Settings (`ControlCenterWindow`), and the
`Windows.UI.Core.CoreWindow` panels owned by `SearchHost.exe` (Search, and
Start on builds that host it there), `StartMenuExperienceHost.exe` and
`ShellExperienceHost.exe` (Notification Center). Search was found the same
way as the thumbnail flyout: four refused HUD clicks within a second, each
retried, with `before:` the `Search` CoreWindow. Re-measured with the harness
for Search and Notification Center: every plain request refused, every one
granted with the style lifted; then confirmed in the real app with the
`before:` the HUD / `== target` shape above. The class alone is not matched
-- packaged apps use it as well -- so the owning process is checked.

`project_list_activate_on_hover` gets the matching treatment: while a flyout
is up, hover activation is skipped (logged as `hud-hover: skipped`), since
without a click there is nothing to dismiss the flyout with and every request
would be a guaranteed denial.

One limit, found while verifying: the flyout's window covers the whole
screen, with only the taskbar band cut out of its hit area. While it is up,
the part of the HUD that sits above the taskbar receives no mouse input at
all -- those clicks go to the flyout, not to this app, and nothing is logged.
Only the HUD's pixels over the taskbar band (or a HUD placed elsewhere and
clear of the flyout) are reachable. That is the shell's z-order, which a
topmost window does not outrank; it is not something this app can fix.

A lesson from the harness worth keeping: validate the target. The first
round of results was void because the target window had closed without
notice, so every strategy was measured against a dead handle and "failed".
The harness now refuses to run unless the target is a live, visible window,
and a no-flyout control run has to succeed before any flyout result counts.

The storm detector deliberately only *warns* about foreground churn inside a
"suspect period" opened by something this app did (a launch, or an external
activation request). Three VS Code windows taking the foreground in five
seconds is also what fast alt-tabbing looks like; warning on that would
badge the tray icon during ordinary use and bury the real signal. Churn
outside a suspect period is still logged, just not raised.

### Only denials are evidence; granted activations are not

Both detectors were originally willing to warn about bursts in which every
single request had been *granted*, and that is never right. The warning's own
text is "several VS Code windows may now be showing the highlighted
wants-attention state" -- and a granted `SetForegroundWindow` activates the
window rather than highlighting it. Only a denial produces the highlight.

This mattered in practice, because clicking through the project-list HUD is
exactly the shape that tripped it:

- **Foreground churn.** `NoteForegroundChange` recorded *every* foreground
  change to a tracked window, including the ones that were simply this app's
  own granted request arriving. Clicking four HUD items at roughly one per
  second gave four granted activations, four attributed foreground changes,
  three distinct windows inside the 5s window, and a fresh 2s suspect period
  from every click -- a guaranteed false storm on an ordinary gesture. The
  queue now skips changes attributable to one of our own granted requests,
  which is what its comment always claimed it did. Denied requests and
  changes with no request behind them are still recorded, so the burst is
  still dumped in full -- but recording is no longer the same as warning;
  see *Churn alone is never evidence* below.
- **Request bursts.** `RequestForeground` now raises `[WARN] focus storm`
  only when the burst contains at least one denial. An all-granted burst is
  still dumped in full, as `focus burst ... all granted, so no window was
  left highlighted` -- diagnosable, but no warning and no tray badge.

One consequence of the exclusion is worth knowing when reading a log. It
keys off the same 400 ms proximity heuristic that labels the `foreground ->`
line's `source=`, so a genuinely external activation that lands within 400 ms
of one of our granted requests is now *dropped* from the churn queue rather
than merely mislabelled. Found while testing this: three external
activations fired 300 ms after a granted HUD click produced no storm,
because the first of them was attributed to the click. Moving them past
400 ms reported the storm normally. The blind spot is accepted -- inside
that window our own request really is the dominant explanation. It does not
apply to the launch case at all, where `NoteWindowLaunchRequest` opens a 15 s
suspect period with no `RequestForeground` involved, so nothing is ever
attributed to us there.

One related reporting bug is worth recording because it actively misleads.
The foreground-change queue reuses `FocusAttempt` without filling in its
`granted` field, and `ReportStorm` printed that field unconditionally -- so a
churn dump described a run of perfectly successful activations as three
`granted=0` lines, i.e. as three denials, which is the exact signature of the
bug being hunted. `ReportStorm` now takes a `showGranted` flag and omits the
column where it means nothing.

### Churn alone is never evidence

Excluding our own granted requests fixed the HUD-click false storm but left
the launch case warning on **every** startup that opened several favourites.
The reason it had to go is structural, not a matter of tuning thresholds.

Every entry in the foreground-change queue is an `EVENT_SYSTEM_FOREGROUND`
notification, and that event fires when a window *becomes* the foreground --
so every entry is an activation that **succeeded**. A window refused the
foreground never becomes foreground, so it never generates the event and
never lands in the queue at all. The queue is therefore a list of precisely
the windows that did *not* flash, and no amount of churn in it can evidence a
window that did. The detector was reporting the windows it had just watched
come forward as ones that "may now be showing the highlighted wants-attention
state".

Confirmed against the logs before the fix: three separate runs raised this
storm, two of them opening five favourites. In each, every launched window
was observed taking the foreground in turn -- five launched, five distinct
`foreground ->` events -- and **not one run contained a single `focus denied`
line anywhere**. Nothing had been denied, so nothing had been highlighted.
VS Code opens the windows sequentially rather than simultaneously, so each
one takes the foreground as it appears; the "last one wins and the rest
flash" story in the original header comment did not survive contact with the
log.

So `NoteForegroundChange` now applies the same rule `RequestForeground`
already did: warn only if a *denied* request is behind some entry in the
burst. That is tracked explicitly (`FocusAttempt::deniedRequestBehind`)
rather than inferred, though by construction it equals "attributed to one of
our requests" -- the granted ones having already returned early above it.
An all-successful burst is logged as `focus burst ... every one of them was a
window successfully taking the foreground`, with the full dump and no tray
badge.

What this gives up: a launched window genuinely refused the foreground stays
invisible, since nothing observable reaches this app when that happens. That
was already true -- warning unconditionally on every launch was not detection
of it, only a constant that badged the tray on ordinary startup and devalued
the warning for the cases that are real.
