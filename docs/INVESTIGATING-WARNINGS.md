# Investigating warning logs

A reusable prompt/checklist for "the app logged a warning, look into it".
Written for this repo specifically -- the paths, prefixes and file formats
below are this app's, not generic advice.

## Prompt to reuse

> The app logged some warnings. Investigate and fix them, following
> `docs/INVESTIGATING-WARNINGS.md`. When you're finished the app must be
> running with no warnings at all -- restart it and show me the log to
> prove it.

## Definition of done

**The app runs and logs zero `[WARN]` lines. Nothing less counts.**

Not "the cause is understood", not "a fix is deployed", not "the remaining
warnings are benign" -- those are all mid-task states. If a warning is
still firing, the issue is still open: go back to step 1 with the new
warning as the input and keep going. Treat a leftover warning as a fresh
investigation, not as a footnote on a finished one.

Two specific traps, both of which have actually happened here:

- **Restarting alone does not clear the badge.** `HasWarnings()` resets on
  restart, but if whatever produced the warning is still on disk it re-fires
  within a second and the badge comes straight back. You must remove the
  *cause*, then restart -- in that order.
- **The cause may be state you didn't create.** A warning about a stale file
  in the data folder's `claude_status\` is not fixed by correcting the code that will
  write the *next* one. The already-stale file is its own separate cleanup,
  and until it is gone the app keeps warning about it.

Reporting a warning as "outstanding" or "self-clearing in 24 hours" is not
finishing. If something genuinely blocks you from clearing it -- a denied
permission, a decision that is the user's to make -- say so explicitly as a
blocker and ask, rather than delivering a still-warning app as though it
were done.

## Background you need first

- Warnings come from `LogWarn` (`src/logger.cpp`) and are always written,
  regardless of `verbose_logging`. They are prefixed **`[WARN]`** -- that
  prefix is the thing to grep for, not the words "warn"/"error", which
  appear all over ordinary diagnostic output.
- `LogWarn` also flips `HasWarnings()` on, which is what puts the badge on
  the tray icon. So "the tray icon has a warning badge" and "there is a
  `[WARN]` line in this run's log" are the same event.
- Logs live in `<data>\logs\`, where `<data>` is the app's data folder --
  `%LOCALAPPDATA%\VanDang\VSCodeBorder\data` for the installed app (see
  README.md's "Deployment"), or whatever `--data-dir` a test run was given.
  They are named
  `vscode_border_<session-start-timestamp>_<part>.log`. One run produces
  many parts (rotation at ~5 MB); the timestamp is shared across all parts
  of a run, the trailing number increments. **The timestamp is the run, not
  the file.**
- With `verbose_logging=true` a run generates megabytes per minute of
  `LogDiag` noise. Never read these files whole -- always filter first.
- `<data>\logs\claude_hook_events.log` is separate: it's written by
  `claude_status_hook.ps1` (PowerShell, not the C++ app), append-only
  across all runs, one line per Claude Code hook invocation ever seen. It
  is the ground truth for anything about session status dots.

## Steps

### 1. Find the warnings

```bash
cd "$LOCALAPPDATA/VanDang/VSCodeBorder/data/logs"
# every distinct warning across every run, with counts
grep -h "\[WARN\]" *.log | sed 's/^\[[0-9:]*\] //' | sort | uniq -c | sort -rn
# which run(s) they came from
grep -l "\[WARN\]" *.log
```

Deduplicating matters: a lot of warnings are rate-limited to once per
subject (e.g. `warnedMissingPid` in `claude_provider.cpp`), so a count of 1
does not mean it happened once -- it means it was *reported* once.

### 2. Establish scope before theorising

Get the ratio, not just the occurrence. One failure out of two is a broken
feature; one out of thirty is a race or a transient. For a warning about a
per-session/per-window subject, count the successes too:

```bash
# e.g. how many sessions recorded a pid vs. didn't
grep "event=SessionStart" claude_hook_events.log | grep -c "pid=[0-9]"
grep "event=SessionStart" claude_hook_events.log | grep -c "pid= "
```

Then look at *when*. Clustering in time (several sessions starting within
a couple of seconds) points at contention/races; an even spread points at
a logic bug.

### 3. Read the warning's own source comment

Find the `LogWarn` call:

```bash
grep -rn "LogWarn" --include=*.cpp src/
```

This codebase documents *why* each warning exists and what the fallback is,
right at the call site. Read that before deciding anything is broken --
several warnings describe a condition the app already degrades gracefully
around, where the real defect is upstream of the C++ entirely (in the hook
script, in a config file, in VS Code's own state).

### 4. Inspect the actual state the warning is about

Warnings here are almost always about a file the app read. Go look at it
and compare a bad one against a good one:

All of them are in the data folder:

- session status: `<data>\claude_status\<session-id>.ini`
- config: `<data>\config.ini`
- favourites / aliases: `<data>\favourites.ini`, `<data>\label_aliases.ini`
- hook history for one session:
  `grep "<session-id-prefix>" "$LOCALAPPDATA/VanDang/VSCodeBorder/data/logs/claude_hook_events.log"`

### 5. Reproduce the mechanism, don't guess at it

Prefer a real measurement over a plausible story. Examples that worked:

- walking a live process ancestry with `Get-CimInstance Win32_Process` to
  check whether a hop limit was actually the problem (it wasn't -- the real
  depth was 1);
- running `claude_status_hook.ps1` end-to-end from a scratch directory with
  a JSON payload on **redirected stdin** (the script reads
  `[Console]::OpenStandardInput()`, so a PowerShell pipe into it will hang
  -- use `-File script.ps1 < payload.json`, or `Start-Process
  -RedirectStandardInput`).

Give the script a scratch `-DataDir` when testing it: that is where it
writes `claude_status\` and `logs\`, so passing the real data folder
pollutes real state. (With no `-DataDir` it falls back to its own folder,
which is how entries from before that parameter existed still work.)

### 6. Fix at the right layer

If the C++ already handles the condition (falls back, retries, cleans up
later), the fix usually belongs in whatever produced the bad state, not in
`claude_provider.cpp`. Two things worth adding whenever a lookup can fail:

- **a retry**, if the failure is transient rather than an answer; and
- **a recorded reason**, so the next occurrence says *why* it failed
  instead of leaving a blank field for someone to re-derive from scratch.

### 7. Verify, then deploy

- PowerShell syntax check:
  `[System.Management.Automation.PSParser]::Tokenize((Get-Content -Raw x.ps1), [ref]$errors)`
- Exercise every branch you touched (success, failure, fallback).
- `claude_status_hook.ps1` lives at the repo root; the app folder holds the
  copy that `~/.claude/settings.json` actually points at, and every install
  replaces it. **Editing the root copy changes nothing at runtime** -- run
  `deploy.cmd /quiet` to put it in place, script-only change or not.
- C++ changes need the same `deploy.cmd /quiet`.

### 8. Expect the first diagnosis to be wrong

The point of step 5 is that a plausible story is not a cause. A worked
example from this repo: a blank `pid=` was first attributed to WMI queries
failing under contention, because the one failure sat inside a burst of
sessions starting at once. Adding the *reason* to the log then showed the
truth on the very next occurrence -- `pid N not found at hop 2`, a query
succeeding and returning empty, i.e. a severed process chain, not a failed
query. The tell was in the split: all 4 failures ever were `SessionStart`,
none of the 1,176 other hook events. **Group failures by category and look
for the one that is 100% correlated** -- that is usually the mechanism.

Adding a diagnostic is therefore a legitimate first fix on its own, even
when you think you already know the answer.

### 9. Restart and confirm zero warnings -- this is the gate

Not optional, and not satisfied by reasoning that it should now be clean.
Close the app via its own window so the tray icon is removed properly
rather than left as a ghost, restart it, let it run a little, then check:

```powershell
# 1. graceful close -- WM_CLOSE to the app's own message window, so it runs
#    CleanupAndQuit and removes its tray icon (a hard Stop-Process leaves a
#    ghost icon behind until something makes Explorer repaint).
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class W {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindow(string c, string n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
}
"@
$old = Get-Process vscode_border -ErrorAction SilentlyContinue
$h = [W]::FindWindow("VSCodeBorderAppWndClass", "VSCodeBorderApp")
if ($h -ne [IntPtr]::Zero) { $null = [W]::SendMessage($h, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero) }
if ($old) { $old.WaitForExit(10000) | Out-Null }

# 2. restart -- the single-instance mutex means the old one must be gone first.
#    --data-dir is required: without it the app shows an error popup and exits.
$app = "$env:LOCALAPPDATA\VanDang\VSCodeBorder\app"
$data = "$env:LOCALAPPDATA\VanDang\VSCodeBorder\data"
Start-Process "$app\vscode_border.exe" -ArgumentList '--data-dir', "`"$data`"" -WorkingDirectory $app
Start-Sleep -Seconds 20

# 3. check the CURRENT run only
$newest = Get-ChildItem "$data\logs\vscode_border_*.log" |
    Sort-Object LastWriteTime | Select-Object -Last 1
$sid = $newest.Name -replace '^vscode_border_(.+)_\d+\.log$','$1'
$files = (Get-ChildItem "$data\logs\vscode_border_${sid}_*.log").FullName
"lines: $((Get-Content $files | Measure-Object -Line).Lines)"
Select-String -Path $files -SimpleMatch "[WARN]"
```

Scope the check to the **current run's session id** -- old runs' logs keep
their warnings forever and will mislead you either way.

Give it enough lines to be meaningful before declaring victory: the status
sync runs within seconds of startup, so a few thousand lines with no
`[WARN]` is real evidence, while checking one second after launch is not.

**Any hit means you are not done.** Read it, and go back to step 1 -- it may
be a different warning than the one you started on, in which case it gets
the same treatment from scratch.

### 10. Report honestly

Say how many warnings there were, how often relative to successes, and
whether the fix addresses the cause or only the symptom. "One transient
failure in thirty, now retried and diagnosable" is a more useful report
than "fixed the warning".

Then state the verified end state plainly -- app running, current run's log,
zero `[WARN]` -- or say clearly that it is still warning and why. Do not
describe work as complete while a warning is still firing.

## Appendix: the focus warnings

Two `[WARN]` families come from `focus_trace.cpp` and need a different
first move than the file-state warnings above -- they are about *timing*,
so the surrounding log lines are the evidence, not any file on disk.

- **`[WARN] focus denied`** -- a `SetForegroundWindow` this app made was
  refused. Windows puts that window's taskbar button into the flashing
  wants-attention state instead of activating it, so one of these equals one
  VS Code window pulsing in the taskbar. The line carries the call site
  (`reason=[...]`), the window that held the foreground instead, and
  `weHeldForeground`, which together are usually the whole answer.

  The app now cancels that highlight (`FlashWindowEx(FLASHW_STOP)`, inline
  plus a 250 ms settle pass that logs `taskbar highlight cancelled again`),
  so the pulse should no longer reach you -- but the warning still fires,
  because the click itself was dropped. **That dropped click is a real
  defect, not a report to file away.** This doc once said otherwise, and
  seven of these went by in a single day before anyone checked what they
  meant for the user: every one was followed a second later by a
  `hud activate` for the *same item* -- the user clicking again because
  nothing happened. Look for that repeat; it is the tell that a "benign"
  warning is costing someone something. The fix is never a blind retry
  (re-asking behind the user's back fights them for the foreground), it is
  removing whatever made the request unwinnable -- see "A click past a
  taskbar flyout" in `docs/ARCHITECTURE.md`.

  One shape is **not** this: a target that was minimized. The line above a
  `hud-click` denial says `-- restoring minimized target first` in that case,
  and the restore's own activation lands a moment later, so the window does
  come forward and nothing is lost. That path no longer asks for the
  foreground in the racy gap at all (`RequestForegroundRestoringIfMinimized`,
  fixed 2026-11-02), and a healthy instance now logs `deferred: restored a
  minimized target ...` followed by `granted by the restore itself within
  250ms`. A `focus denied` on a minimized target reaching the log *after*
  that fix is a real denial -- the restore did not activate the window --
  and gets the treatment below.

  The triggers seen in practice were shell panels holding the foreground
  when a HUD click landed: the taskbar's thumbnail flyout
  (`XamlExplorerHostIslandWindow`, opened by clicking VS Code's grouped
  taskbar button), Quick Settings (`ControlCenterWindow`), and Windows
  Search (`Windows.UI.Core.CoreWindow` titled `Search`, owned by
  `SearchHost.exe`). A new one will look the same: a `before:` that is a
  shell window, and repeated clicks on the same item. Add it to
  `ForegroundIsTaskbarFlyout` after measuring it. These are
  **no longer benign and no longer expected**: the HUD now dismisses the
  flyout with the click itself (`SetHudClickActivates`, see "A click past a
  taskbar flyout" in `docs/ARCHITECTURE.md`), and a working instance logs
  `hud: taskbar flyout holds the foreground -- ...` followed by a request
  with `before:` the HUD and `granted=1`. So a `focus denied` whose `before:`
  is that class means the workaround did not engage -- look for that `hud:`
  line just above it. Absent means the HUD never saw a mouse move before the
  click; present means the click did not activate the HUD, i.e. the style
  change did not take.

  Clicks on the part of the HUD above the taskbar band never reach this app
  while the flyout is up (the flyout's full-screen window takes them), so
  those produce no log line at all -- if the user reports a dead click and
  the log has nothing, that is the case.
- **`[WARN] focus storm`** -- three or more distinct windows were activated,
  or took the foreground, in quick succession. This is the "all the VS Code
  taskbar thumbnails are highlighted" report. The warning is followed by the
  whole burst (one `focus storm:` line per event, newest at `-0ms`) and then
  a full `tracked-window snapshot`.

  **A storm requires at least one denial in the burst**, on both paths,
  because only a denied request highlights anything -- a granted one
  activates the window. A burst with no denial behind it is logged as
  `focus burst ...` with the same full dump, and raises nothing. So if you
  are looking at a `focus storm`, some request in it really was refused:
  on a request burst find the `granted=0` line, on a churn burst find the
  `focus denied` warning next to it, and treat it as the case above.

  This is why a `focus storm` and a `focus denied` should now always appear
  together. A run containing churn but no `focus denied` line anywhere had
  nothing highlighted -- that is the shape of a false positive, and if you
  see one warn on its own, that is the bug.

  Note the `granted=` column only appears on request bursts. It is
  deliberately absent from foreground-churn dumps, where the field was never
  populated -- it used to print a hardcoded `granted=0` on every line, which
  read as a run of denials when nothing had been denied at all. If you are
  reading an old log from before that fix, ignore `granted=` on any storm
  whose headline says "the foreground bounced between".

To pull the whole picture for one incident:

```bash
grep -E "focus |foreground |window launch|snapshot" "$LOCALAPPDATA/VanDang/VSCodeBorder/data/logs/vscode_border_<session>_*.log"
```

Read it backwards from the warning. The `reason=[...]` tag on each line
names the gesture that caused it (`hud-hover`, `hud-click`,
`favourites-startup-autoopen`, ...), and `source=external (not this app)` on
a `foreground ->` line means something other than this app moved the focus.

Two instances have already been found and fixed, both under
`favourites-startup-autoopen`, and it is worth knowing which is which before
concluding anything about a third:

1. **Auto-open activating windows that were already open.** Startup auto-open
   ran `code -n <path>` for every favourite without checking whether that
   folder was already open, and VS Code answers that by activating the
   existing window. Both auto-open and the later Open All (which skipped
   open folders) have since been removed, so this cause can't recur.
2. **The churn detector treating success as evidence.** Even with genuinely
   new windows, the foreground-churn queue warned on every multi-favourite
   launch. Its entries are `EVENT_SYSTEM_FOREGROUND` events, which only fire
   for windows that *succeeded* in taking the foreground, so the queue could
   never contain a window that flashed. It now warns only when a denied
   request is behind the burst.

Both are in `docs/ARCHITECTURE.md`'s "Focus tracing" section. The general
lesson for the next one: check for a `focus denied` line in the same run
before believing a storm at all.
