# One failed login renewal left a Claude account's usage unreadable for five hours

- **Fixed:** 2026-12-11
- **Commit(s):** (this commit)
- **Area:** Claude usage meter (`claude_usage.cpp`), expired-login renewal

## Symptom

After the machine resumed from several hours asleep, the usage ring for the second Claude account stayed
blank and the tray icon carried a warning badge. The account's login had expired during the sleep; the
app's one renewal attempt did not take, and it never tried again. Usage came back five hours later, when
something else (a real Claude Code session) renewed the login.

## Evidence

From the run of 2026-12-10 (the app had been asleep from 22:32 to 03:14; both accounts' tokens expired
in between, at 01:42 and 01:46):

```
[03:14:53] [WARN] claude_usage: can't read Claude usage for [van2]: the login token expired at 01:42 --
           running Claude Code (...\claude.exe) to renew it didn't; it said: Error: Input must be
           provided either through stdin or as a prompt argument when using --print
[03:14:54] claude_usage: [van1]: renewed the expired login (it had expired at 01:46) by running Claude Code: ...
[08:09:24] claude_usage: [van2] readable again: session 0% (resets ?), weekly 73% (resets Mon 14:00)
```

Three facts from those lines:

- The renewal mechanism works: the other account renewed one second later, and the same run renewed
  logins successfully six times in total (09:45, 17:46, 03:14, 11:19, 19:20).
- `Error: Input must be provided ...` is the *expected* output of `claude -p` with nothing on stdin, the
  very thing the app relies on to make Claude Code refresh the token without calling the model. Its
  presence says the run started normally, not why the token was not refreshed.
- Between 03:14 and 08:09 the fetch kept failing every five minutes and no further renewal was run. The
  account's credentials file is healthy (an 8-hour OAuth token with a refresh token, same as the other
  account), so the failure was not an answer about the login.

## Root cause

`FetchClaudeUsage` ran the renewal at most once per expired token: `renewTriedFor` recorded the
`expiresAt` it had tried, and `expiresAt == renewTriedFor` short-circuited every later fetch. That is
right for a renewal that is refused, and wrong for one that simply did not take -- and nothing
distinguished the two. One failure therefore disarmed renewal for the whole remaining life of that
(already expired) token, which only another process rewriting the login file could end.

## Fix

In `src/claude_usage.cpp`, `renewTriedFor` becomes a `RenewState` (`expiresAt`, `attempts`,
`lastAttemptAt`, `answered`):

- up to `kMaxRenewAttempts` = 4 attempts per expired token, at least `kRenewRetrySeconds` = 120 s apart
  (the spacing matters: a failed fetch watches the login file and refetches as soon as it changes, so
  attempts are not paced by the 5-minute refresh on their own);
- `answered` stops the retries where another attempt is pointless: Claude Code not found, or a renewal
  refused outright, which signs the profile out and needs `/login`;
- a failure with an attempt still due sets the new `FetchResult::retryPending`, and
  `ProcessClaudeUsageResults` logs those at diag level instead of warning -- the app is still working on
  it, and the attempt that succeeds leaves nothing to report. The warning (and the tray badge) now comes
  only once the attempts are spent, and says how many there were.
- the success note says which attempt renewed it, when it was not the first.

Turned down: reusing the existing `transientError` flag, which warns on the second consecutive failure
regardless -- that would have warned at 03:19, before the retries had run.

## Verification

Built and restarted; the app runs with zero `[WARN]` lines and both accounts' usage reads. The 375-check
test suite passes. The retry path itself was not exercised: it needs an expired token whose first
renewal fails, which was not reproducible on demand (both logins renew on the first attempt). What is
verified by the restart is the unchanged first-attempt path, which is what runs when a token is expired
at startup.

## Detection added

The renewal now records which attempt it is in the log: a diag line per retry
(`renewing the expired login again shortly`), `(on attempt N)` on the success note, and the attempt
count and span on the warning when they are all spent. The previous log said only that one run "didn't"
renew, with no way to tell a transient failure from an answer.

## History

- 2026-12-11: first fix (this commit).
