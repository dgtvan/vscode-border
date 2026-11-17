# Long replies arrived truncated in Telegram, even after splitting was added

- **Fixed:** 2026-11-18
- **Commit(s):** e87a8ba
- **Area:** back-seat (Telegram bridge)

## Symptom

A long reply reached Telegram cut short, ending in `[...]`, after message splitting had been added
specifically so that long replies would arrive whole. It looked as though the splitting did not work.

## Evidence

A screenshot of the topic showed a message ending:

```
Still waiting on your call for on
[...]
```

with no part numbering (`1/2`), so the reply had been sent as a single clipped message rather than
split. The live configuration explained it:

```
live maxReplyChars : 3500
example default    : 3500
code default       : 20000
```

## Root cause

`maxReplyChars` caps how much of a turn is forwarded at all. It was written when it meant "clip to one
message", and 3500 was a sensible value for that. Splitting changed its meaning to "how much of a turn
is worth forwarding", and the default in `config.js` was raised to 20000 to match -- but a value present
in `config.json` wins over the default, so every install carrying the old number kept the old behaviour.

3500 is also *below* the 3600-character limit a single message is split at, so the clip always happened
first and the splitter never had more than one part to produce. The feature was not failing; it was
never reached.

`config.example.json` still carried 3500 as well, so a fresh install would have been born with it.

## Fix

- `config.example.json` raised to 20000, and the live `bin\back-seat\config.json` with it, so existing
  and new installs both get the intended behaviour.
- `back-seat/bridge/src/index.js`: the marker now names the size of what was dropped and the setting that
  controls it, instead of a bare `[...]`, and the clip is logged.

The marker mattered as much as the number. `[...]` is indistinguishable from Telegram having refused an
over-long message, which is a different failure with a different fix -- and that ambiguity is what made
this read as "splitting is broken" rather than "the cap is too low".

Keeping a cap at all, rather than forwarding a reply of any length, is deliberate: a very long turn
would otherwise become a dozen messages in a phone notification.

## Verification

- The live configuration was re-read by the bridge after the redeploy (22 checks pass, and the splitter's
  own six checks already covered multi-part output).
- **Not** verified live: no reply over 20000 characters has been sent since, so the new marker and the
  log line have not been seen in use. Replies between 3600 and 20000 characters are the common case and
  now split rather than clip.

## Detection added

Clipping is logged (`reply for <session> clipped at maxReplyChars (<n> dropped)`), so a truncated reply
is attributable from the log instead of being guessed at from the Telegram message.

## History

- 2026-11-18: first fix (e87a8ba).
