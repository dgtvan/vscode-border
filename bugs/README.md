# Bug records

One file per bug fix: what went wrong, how it was found, why the fix is what it is, and what was
verified. Features, refactors and other non-bug changes are not recorded here. See `CLAUDE.md` for the
rules and `TEMPLATE.md` for the format.

Newest first:

- [2026-12-11 One failed login renewal left a Claude account's usage unreadable for five hours](2026-12-11-usage-renewal-not-retried.md)
- [2026-12-11 "focus denied" warning for a hub click whose window did come forward a moment later](2026-12-11-focus-denied-that-landed.md)
- [2026-12-07 An alias set by `vscb open --alias` on a fresh worktree never showed, being filed under the worktree folder's name](2026-12-07-cli-alias-keyed-on-worktree-folder.md)
- [2026-12-04 Restarting the app rebuilt the hub in the order the windows were adopted, and recoloured some projects](2026-12-04-hub-order-and-colours-reshuffled-by-a-restart.md)
- [2026-11-23 Launching the first window of a session disabled the other assistant's extension for every window](2026-11-23-disable-extension-leaked-to-the-vscode-process.md)
- [2026-11-15 A window opened by VS Code was shown as the first Claude account while Claude in it ran the second](2026-11-15-folder-vscode-profile-outranked-the-live-lock.md)
- [2026-11-04 A running Codex turn showed as Waiting, because a live rollout's last-write time isn't maintained](2026-11-04-codex-running-turn-read-as-waiting.md)
- [2026-11-04 A window VS Code opened itself ran, and was shown as, a different assistant account](2026-11-04-window-opened-by-vscode-runs-another-account.md)
- [2026-11-03 A one-off network blip warned that Claude usage couldn't be read](2026-11-03-usage-warn-on-transient-network-blip.md)
- [2026-11-02 "focus denied" warning for a hub click that did activate the window](2026-11-02-focus-denied-on-minimized-restore.md)
- [2026-10-27 Border drawn in the wrong place and too big on a monitor with display scaling](2026-10-27-border-misplaced-on-scaled-monitor.md)
