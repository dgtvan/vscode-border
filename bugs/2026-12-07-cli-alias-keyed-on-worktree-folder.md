# An alias set by `vscb open --alias` on a fresh worktree never showed: it was filed under the worktree folder's name

- **Fixed:** 2026-12-07
- **Commit(s):** (this commit)
- **Area:** CLI (`alias set`, `open --alias`), alias keys

## Symptom

Another application opened a brand-new git worktree through the CLI and named it in the same call:

```
vscb open D:\Work\example-service.worktrees\TICKET-1234-example --profile <handle> --alias "1234 example task"
```

The call succeeded and reported the alias. The window opened, but its border and its hub item kept
showing the raw label `example-service - TICKET-1234-example`. `vscb alias list` showed the alias was
saved -- under a key no window would ever carry.

## Evidence

The app's log, at the moment of the call (names replaced):

```
[08:22:38] cli: alias for [TICKET-1234-example - TICKET/1234-example] set to [1234 example task]
[08:22:38] opened a new VS Code window for D:\Work\example-service.worktrees\TICKET-1234-example as profile [<handle>] (cli)
```

The key is `<worktree folder> - <branch>`. The window that opened a second later carries
`<main repo> - <branch>`, as `vscb windows list` showed:

```json
{"label": "example-service - TICKET/1234-example",
 "raw_label": "example-service - TICKET/1234-example",
 "alias": "", "alias_key": "example-service - TICKET/1234-example"}
```

Older entries in `label_aliases.ini` show the same pathology for other worktrees, so this had been
happening since the CLI's alias support went in.

A harness built from `FolderAliasKey` alone, over a synthetic worktree VS Code has never opened,
reproduces it exactly: before the fix `wt1 - TICKET-1234-example`, after it
`example-service - TICKET-1234-example`.

## Root cause

An alias is keyed by the label a window on that folder would carry (`label_alias.h`). Without a
window, `cli_server.cpp`'s `ApplyCliAlias` works that key out with `FolderAliasKey`, which took the
repo name from the leaf of the git checkout root -- for a worktree, the worktree's own folder name --
and then asked `ResolveMainRepoName` to turn it into the main repo's name.

`ResolveMainRepoName` answers only for worktrees VS Code has already recorded in its
`workspaceStorage`. A worktree being opened for the very first time has no such record, so the lookup
missed and the worktree folder's name stayed in the key. `open --alias` files the alias *before* the
launch (deliberately: a refused alias must not leave a window open), which is precisely the moment
the record does not exist yet. By the time anyone checked, VS Code had recorded the folder and the
same call would have produced the right key -- which is why it looked intermittent.

## Fix

`FolderAliasKey` (`src/worktree_resolver.cpp`) now reads the main repo's folder out of the worktree
itself. A linked worktree's `.git` file points at `<main repo>\.git\worktrees\<name>`, so the main
repo's own folder is already in hand: when the gitdir path contains `\.git\worktrees\`, the name
before `\.git` is the repo name, and no lookup is needed. `ResolveMainRepoName` stays as the fallback
for anything else.

Deriving it from the path's parent (`<repo>.worktrees\<name>`) was the other option. It was turned
down: it only works for worktrees placed by that convention, while the gitdir route is what git
itself records and holds wherever the worktree sits.

## Verification

- `tests/run.ps1`: 366 checks, 0 failures, including a new check in `CliAliasTests` that builds a
  worktree under the temp folder (one VS Code has never opened) and asserts the key names the main
  repo.
- The same `FolderAliasKey` harness over the real worktree that showed the bug, before and after.
- On the live app (still running the old build), re-setting the alias through `vscb alias set` now
  that VS Code has recorded the folder produced the right key and the hub item picked the name up --
  confirming the key was the only thing wrong.
- Not verified: a worktree opened through `vscb open --alias` on the *fixed* build, which needs the
  app restarted into it.

## Detection added

None beyond the test. The existing `cli: alias for [...] set to [...]` log line already names the key
it filed under, which is what made the cause visible here.

## History

- 2026-12-07: first fix (this commit).
