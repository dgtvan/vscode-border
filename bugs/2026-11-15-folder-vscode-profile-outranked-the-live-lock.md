# A window opened by VS Code was shown as the first Claude account while Claude in it ran the second

- **Fixed:** 2026-11-15
- **Commit(s):** (this commit)
- **Area:** assistant profiles

## Symptom

A project folder opened from inside a window running the second Claude account (`van2`) appeared in the hub
with the first account's badge (`van1`), while Claude Code in that window was really running as the
second. The badge was right at first and changed a couple of seconds later, once the window's title
had resolved its folder.

## Evidence

Run `20261113-082007_04`, the window `[[project-a]]` (`hwnd=...e1238`), opened by VS Code itself
from a bare window the app had launched as `van2` -- there is no `opened a new VS Code window for ...`
line for it:

```
[00:54:41] hwnd=...e1238 [(no folder)] runs as profile [van2]
[00:54:43] hwnd=...e1238 [[project-a]] runs as profile [van1]
```

`van2`'s own folder holds the window's IDE lock, written 10 s after the window appeared, 193 bytes --
one `workspaceFolders` entry, the length that path accounts for:

```
~/.claude-vandang2/ide/10663.lock   00:54:51
```

Nothing was written into `van1`'s folder until `00:58:12`, which is the next window the app itself
launched as `van1`. VS Code's `storage.json` has the folder associated with `van1`'s VS Code profile:

```
profileAssociations.workspaces: file:///d%3A/Src/Personal/[project-a] -> -699b3a30 ("van1")
```

So the two kinds of evidence disagreed: the folder is pinned to `van1`'s VS Code profile, and Claude
Code in the window was running out of `van2`'s account folder.

## Root cause

`ProfileOfWindow` (`assistant_profile.cpp`) consulted the folder's VS Code profile *before* the live
IDE locks and returned as soon as it had one, from the 2026-11-04 fix (see
`2026-11-04-window-opened-by-vscode-runs-another-account.md`). That order assumed the folder's VS Code
profile is what such a window runs. It is not the whole story: a VS Code profile carries the window's
enabled extensions and its own `terminal.integrated.env.windows`, but the extension host keeps the VS
Code process's environment, so `CLAUDE_CONFIG_DIR` -- and therefore the account Claude Code's
extension actually uses -- comes from whatever launched that VS Code. Here the process had been
launched as `van2`, the folder was pinned to `van1`, and the app reported the pin.

While the title was still settling the window had no folder to look up, so it fell through to the
locks and was briefly right; resolving the folder is what switched it to the wrong account.

## Fix

`ProfileFromExternalEvidence` (new, `assistant_profile.{h,cpp}`) now decides between the two, and
`ProfileOfWindow` gathers both before choosing instead of returning at the first:

- A live Claude IDE lock naming the window's folder wins. It is Claude Code's own record of the
  account folder it is running out of in that window, which is what the badge and the AI status are
  about.
- The folder's VS Code profile wins when no lock names the folder, and also when the folder is
  associated with a Codex account -- there the lock is written by a Claude extension that is not
  meant to be live in the window at all, under whichever account folder the environment named, which
  is exactly the 2026-11-04 case. Configuration holds no `None` accounts, so an association is always
  one or the other.

Turned down: dropping the VS Code profile evidence again, which would have brought back externally
opened Codex windows being claimed for a Claude account; and treating the VS Code profile's terminal
environment as the window's account, which would have reported `van1` for a window whose Claude
extension (and so its Claude Code sessions, status and usage) is `van2`.

`WarnIfVSCodeProfileDisagrees` now also fires on this path, and its message no longer claims the
window runs the profile's account.

## Verification

- `tests/run.ps1`: 125 checks, 0 failures (7 new, covering lock over association between two Claude
  accounts, a lock with no association, a VS Code profile no account claims, association with no
  lock, a Codex-associated folder with and without a stray Claude lock, and no evidence at all).
- Staged release build clean (`build.ps1 -OutputName vscode_border.lockfix.exe`).
- The reported case was reconstructed from the run above, the lock files' timestamps and sizes, and
  the real `storage.json` and VS Code profile settings on the machine: `van1`'s VS Code profile points
  its terminals at `van1`'s folder, the folder is associated with that profile, and the window's lock
  is `van2`'s.
- Not verified: the hub badge on screen with the new build. The build was not deployed and the app was
  left running the old executable, so the live window still shows the old badge until it is restarted.
  Lock contents were not read (only their paths, times and sizes); the folder each lock names is
  inferred from its size.

## Detection added

`claude_profile: [folder] runs account [X], but VS Code has the folder on profile [Y], which is
[Z]'s ...` now warns once per folder for externally opened windows too, not only for windows the app
launched -- which is the one case where the two kinds of evidence are known to disagree.

## History

- 2026-11-15: first fix (this commit).
