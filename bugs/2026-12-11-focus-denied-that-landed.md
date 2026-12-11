# "focus denied" warning for a hub click whose window did come forward a moment later

- **Fixed:** 2026-12-11
- **Commit(s):** (this commit)
- **Area:** focus tracing (`focus_trace.cpp`), hub click activation

## Symptom

A hub click on an open VS Code window put a `[WARN] focus denied` line in the log and a warning badge on
the tray icon, saying the activation had been lost -- while the window actually came forward. Seen once
in the run of 2026-12-10: one denial out of six `hud-click` activations that minute, the other five
granted.

## Evidence

The log around the denial. `[project-a]` is the clicked window, Edge is another app that had just taken
the foreground:

```
[13:49:03] foreground -> hwnd=...408B0 ... title=[[project-a] - Visual Studio Code] ... source=external (not this app)
[13:49:04] foreground -> hwnd=...706CA class=[Chrome_WidgetWin_1] title=[... - Microsoft Edge] ... source=external (not this app)
[13:49:04] hud activate reason=[hud-click] index=0 label=[[project-a]]
[13:49:04] focus request reason=[hud-click] kind=external granted=0 lastError=0 weHeldForeground=0
[13:49:04] focus request   after:  hwnd=...706ca (NOT the target)
[13:49:04] [WARN] focus denied: SetForegroundWindow for reason=[hud-click] was refused ... The activation itself is lost, not retried.
[13:49:04] foreground -> hwnd=...408B0 ... title=[[project-a] - Visual Studio Code] ... source=hud-click
[13:49:04] focus denied: taskbar highlight cancelled again after 250ms (settle pass), hwnd=...408b0
```

The line straight after the warning is the target arriving as the foreground, attributed to the click
itself (`source=hud-click`, i.e. inside the 400 ms attribution window). So the click was not lost.

The denial itself is explained by the line above the click: another application (Edge) took the
foreground in the same second, so this app held neither the foreground nor an unspent right to it when
`SetForegroundWindow` ran. Why the activation then landed anyway was not established; the fact that it
landed is what this fix turns on.

## Root cause

`RequestForeground` treated `SetForegroundWindow` returning FALSE as proof that the activation was lost,
and warned inline on the spot. A refusal is weaker evidence than that: the call can be refused and the
target still reach the foreground milliseconds later, which the rest of the file already knew for the
minimized case (`bugs/2026-11-02-focus-denied-on-minimized-restore.md`) but not for this one. The
warning is what badges the tray, so a denial that cost the user nothing still reported a dropped click.

## Fix

The denial verdict is deferred to the flash-cancel settle pass that already ran 250 ms later
(`FlashStopTimerProc` in `src/focus_trace.cpp`):

- the taskbar flash is still cancelled inline, immediately, as before;
- the request's details are carried to the settle pass in a `DeniedRequest`;
- at the settle pass, if the target is the foreground, it logs that the refusal did not cost the
  activation and calls `MarkDenialLanded`, which clears the denial from the request queue's `granted`
  and the foreground queue's `deniedRequestBehind` -- the two fields the storm checks read as evidence
  that a window was left highlighted;
- otherwise it warns, with the same text plus "had not taken the foreground 250ms later".

Turned down: retrying the refused request. This file deliberately never does that (re-asking behind the
user's back fights them for the foreground), and it would not help -- the activation was not missing.
Also turned down: dropping the warning for this shape altogether, which would have hidden the real
dropped clicks the warning exists for.

## Verification

Built and restarted; the app ran with zero `[WARN]` lines. The 375-check test suite passes. The deferred
verdict was not exercised against a live denial: the condition needs another application to take the
foreground in the same instant as a hub click, which was not reproduced on demand. Both branches are a
single `GetForegroundWindow() == target` check in a timer that already fires on every denial.

## Detection added

The settle pass now logs `focus request reason=[...] was refused, but the target took the foreground
within 250ms anyway`, so this shape is visible in the log as itself rather than as a lost click -- and a
`[WARN] focus denied` now means the window really did not come forward.

## History

- 2026-12-11: first fix (this commit).
