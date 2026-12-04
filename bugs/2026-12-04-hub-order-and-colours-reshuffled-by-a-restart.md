# Restarting the app rebuilt the hub in the order the windows were adopted, and recoloured some projects

- **Fixed:** 2026-12-04
- **Commit(s):** (this commit)
- **Area:** hub (project list) order and colour memory

## Symptom

With several VS Code windows open, restarting vscode-border (for a redeploy, or any other reason)
rebuilt the hub with its items in a different order every time, and a project or two in a different
colour. The arrangement the user had dragged the items into was lost on every restart, which is
exactly what `hub_items.ini` exists to prevent.

## Evidence

Reproduced with eight windows open, by copying `bin\hub_items.ini` (which is written in display
order), restarting the app with nothing else touched, and copying it again:

```
before                                    after
[project-a] - TICKET-1001=8                 [project-f] - main=9
[project-b] - TICKET-1002=5                 [project-a] - TICKET-1005=7
[project-a] - TICKET-1003=1                 [project-g] - main=9
[project-c] - TICKET-1004=4                 [project-b] - TICKET-1002=5
[project-g] - main=9                      [project-a] - TICKET-1001=8
[project-f] - main=9                      [project-a] - TICKET-1003=1
...                                       ...
```

Same projects, same colours in the file, completely different order -- and the new order is the
order the windows happened to be adopted in. Note also two projects remembered on palette index
`9`: with ten colours and up to a hundred remembered projects, collisions are routine.

## Root cause

Two causes behind one symptom.

**Order.** `UpdateProjectListHud` saves the hub's order on every sync, telling the store whether the
list it is passing is every project open right now:

```cpp
SaveHubItemOrder(displayOrder, loadingEntries.empty());
```

`SaveHubItemOrder` demotes any stored project missing from that list behind the open ones -- which
is what makes opening a project append its item to the end of the hub, the behaviour added
deliberately in `d6b6ecf`. The flag was a wrong proxy for the claim it makes. At startup the windows
that are already open are adopted one at a time, each adoption syncing the hub on its own, and a
window whose title already shows `repo - branch` is never "loading" (`IsWindowLoading` returns false
at once when `hasRepoInTitle`). So the first sync, with one or two windows adopted out of eight,
claimed to list every open project -- demoting the six that simply had not been reached yet. Each
remaining window then appended itself as it arrived, leaving the hub in adoption order.

**Colour.** `AllocateColorIndexFor` gives a project its remembered palette index when that index is
still free, and otherwise a fresh one from `AllocateColorIndex`, whose cursor starts at a per-run
random offset. The fresh index was deliberately *not* written back, so two projects remembered on
one index fought over it on every start: whichever window was adopted first kept the colour and the
other was recoloured at random, run after run. Which one lost depended on the adoption order -- the
same thing the order bug was shuffling.

## Fix

**Order:** `UpdateProjectListHud` takes a new `allProjectsDiscovered` argument and passes
`loadingEntries.empty() && allProjectsDiscovered` to the store. `tracking.cpp` sets
`g_initialScanDone` at the end of the first `RescanAllWindows`, once `EnumWindows` has seen every
window that was already open, and passes it in. Before that point every stored project keeps its
slot, so the hub rebuilds the arrangement it was left in; after it, a project the hub isn't showing
really is closed and the append-on-open behaviour of `d6b6ecf` applies unchanged.

**Colour:** `AllocateColorIndexFor` now writes the freshly allocated index down when the remembered
one is held by *another project* (`ColorHeldByAnotherProject`), so a collision is settled once
instead of being re-decided on every start. It still writes nothing when the holder is the same
project's other window -- a VS Code window and the AI CLI terminal on one folder share a key, and
the two would otherwise overwrite each other's memory on every title change.

Turned down: making the hub wait a fixed time after startup before saving anything. It would have
been a guess about how long adoption takes, and it would still have been wrong on a slow machine;
the scan either has finished or it hasn't, and the app knows which.

## Verification

Deployed and restarted twice with ten windows open, comparing `bin\hub_items.ini` byte for byte:

- First restart on the fix: the order came back identical, and three colliding projects settled onto
  free colours and recorded them.
- Second restart: the file was byte-identical -- order and colours both unchanged.

365 checks / 0 failures, including a new case that walks the store through a restart (projects
adopted one at a time, each a partial save) and asserts the stored arrangement is untouched, plus a
negative control asserting that a full listing *does* demote what it leaves out, so the two rules
can't be confused later.

Not verified: the colour settling under a palette shorter than the number of open projects (the
saturated case, where `AllocateColorIndex` hands out whatever is free), and the autostart-at-login
case, where VS Code restores its windows *after* the app's first scan -- those windows are genuinely
new to it and still append in arrival order.

## Detection added

None beyond the existing `hub items: order saved, N project(s)` diagnostic (verbose logging only).
The restart test in the suite is what would catch a regression.

## History

- 2026-12-04: first fix (this commit).
