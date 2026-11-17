# Bug records

One file per bug fix: what went wrong, how it was found, why the fix is what it is, and what was
verified. Features, refactors and other non-bug changes are not recorded here. See `CLAUDE.md` for the
rules and `TEMPLATE.md` for the format.

Newest first:

- [2026-11-18 Long replies arrived truncated in Telegram, even after splitting was added](2026-11-18-long-replies-clipped-before-splitting.md)
- [2026-11-18 A message sent from Telegram came back into its own topic as a mirrored prompt](2026-11-18-couriered-message-echoed-back.md)
- [2026-11-18 A Telegram message reported as "Queued" was never delivered, and left no trace](2026-11-18-queued-telegram-message-lost.md)
- [2026-11-15 A window opened by VS Code was shown as the first Claude account while Claude in it ran the second](2026-11-15-folder-vscode-profile-outranked-the-live-lock.md)
- [2026-11-04 A running Codex turn showed as Waiting, because a live rollout's last-write time isn't maintained](2026-11-04-codex-running-turn-read-as-waiting.md)
- [2026-11-04 A window VS Code opened itself ran, and was shown as, a different assistant account](2026-11-04-window-opened-by-vscode-runs-another-account.md)
- [2026-11-03 A one-off network blip warned that Claude usage couldn't be read](2026-11-03-usage-warn-on-transient-network-blip.md)
- [2026-11-02 "focus denied" warning for a hub click that did activate the window](2026-11-02-focus-denied-on-minimized-restore.md)
- [2026-10-27 Border drawn in the wrong place and too big on a monitor with display scaling](2026-10-27-border-misplaced-on-scaled-monitor.md)
