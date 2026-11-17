# A message sent from Telegram came back into its own topic as a mirrored prompt

- **Fixed:** 2026-11-18
- **Commit(s):** c94e048
- **Area:** back-seat (Telegram bridge)

## Symptom

Sending a message from a session's Telegram topic put that same message back into the topic moments
later, prefixed as though the user had typed it in the editor, and padded with Claude Code's
peer-message wrapper text.

## Evidence

The bridge's own log, for a message of ten characters:

```
17:39:30  queued for [session-a] (1 waiting, session idle): Test again
17:39:31  courier: [session-a] has not ended a turn, waking it with 1 message(s)
17:39:38  courier: delivered to [session-a]
17:39:39  mirrored a prompt for [session-a] (167 chars)
```

The mirrored "prompt" is 167 characters because it is not what the user typed: it is `Test again`
wrapped in the boilerplate Claude Code adds around a message from another session.

## Root cause

Two features meeting. Inbound delivery to an idle session goes through a courier, which reaches the
target with the `SendMessage` tool; the target receives that as a peer message, and a peer message
arriving at an idle session starts a turn there. Starting a turn fires `UserPromptSubmit`, which is the
hook prompt mirroring listens on. So the bridge mirrored a prompt that was its own delivery coming back
round.

Not a loop -- mirroring only sends to Telegram and never queues anything, so it terminates after one
round trip -- but noise in the one place the feature exists to make readable.

## Fix

`back-seat/bridge/src/state.js` remembers the text a courier last handed to each session
(`noteCouriered`), and `isCourieredEcho` reports whether an arriving prompt contains it within a
two-minute window. `onUserPrompt` in `index.js` skips mirroring when it does, and logs that it skipped.

Matching on the delivered text rather than on the wrapper is deliberate: the wrapper's exact wording is
Claude Code's, not ours, and would be a worse thing to depend on than the message we ourselves just
sent.

Suppressing the mirror only for couriered deliveries, rather than for every prompt that resembles a
peer message, keeps a genuine message from another session visible in Telegram -- that is worth seeing.

## Verification

- Four automated checks in `back-seat/bridge/test/check.js` cover a real wrapped delivery being
  recognised, a genuine prompt not being, another session's prompt not being, and the window expiring
  (21 checks pass).
- The bridge was redeployed and the app restarted it by itself (pid 26920 -> 12764).
- **Not** verified live end to end: no message has been sent from Telegram since the fix was deployed, so
  the absence of the echo in Telegram has not been observed.

## Detection added

The skip is logged (`not mirroring a prompt for <session>: it is our own couriered message`), so the
suppression is visible rather than silent -- the previous version of both paths succeeded silently,
which is what made the echo hard to attribute.

## History

- 2026-11-18: first fix (c94e048).
