# A Telegram message reported as "Queued" was never delivered, and left no trace

- **Fixed:** 2026-11-18
- **Commit(s):** 0e5106d
- **Area:** back-seat (Telegram bridge)

## Symptom

A message sent from Telegram to a session's topic was answered with "Queued; delivered when this session
finishes its turn", and then nothing arrived in the session. Reported twice: first after minutes of
waiting, and again after the courier that was supposed to handle exactly that case had been added and
reported as working.

## Evidence

The first report was not a defect. The session was idle, inbound rides the `Stop` hook, and the last
`Stop` for that session preceded the message, so there was no turn boundary to deliver at:

```
23:54:48  event=Stop session=[session-a]        <- last turn boundary
          (message sent from Telegram -> queued)
00:00:14  event=UserPromptSubmit session=[session-a]
```

Asking the bridge directly returned the message intact, which ruled out the Telegram side, the sender
gate, the topic mapping and the queue:

```
POST /stop -> {"decision":"block","reason":"[the user's test message]"}
```

The second report, after the courier was in place, was a defect. The courier ran and failed, and the
bridge recorded the failure as a success:

```
17:20:35  courier: [session-a] has not ended a turn, waking it with 1 message(s)
17:20:40  courier: delivered to [session-a] -- it said: Not sent: no session with id
                   starting [session-a] was found on this machine.
```

The process timeline explains "it said: Not sent" from code that had already been corrected:

```
bridge process started   00:13:14
courier.js corrected     00:15:42   <- after the process had loaded it
```

## Root cause

Three separate faults, each of which alone loses a message.

**The running bridge was executing code that no longer existed on disk.** Node reads a module once and
caches it, so the bridge kept running the courier it had loaded at startup -- the version that addressed
a target session by session id, which `ListAgents` does not report. The fix for that had been written
and deployed, but nothing restarted the process, so it never took effect.

**A courier that cannot find its target still exits 0.** The bridge took the exit code as proof of
delivery, logged "delivered", and dropped the message from the queue instead of putting it back.

**The queue existed only in memory.** The bridge is a supervised child process (`src/back_seat.cpp`), so
it is restarted whenever it dies or its code is redeployed, and each restart silently discarded
everything queued -- including messages the user had already been told were waiting.

A fourth fault was found while fixing the third, before it could be observed: the queue's clock was
persisted *before* it was set, so a restored queue read as having waited 0ms and the courier sweep would
never have taken it. Persistence would have kept the message and lost the reason to deliver it.

## Fix

- `src/back_seat.cpp`: the supervisor records the newest write time among the deployed bridge sources at
  launch (`NewestBridgeSourceStamp`) and, in `TickBackSeat`, restarts the bridge when a build has
  redeployed newer code. This is the fault that made the other two hard to see, so it is fixed at the
  supervisor rather than by remembering to restart by hand.
- `back-seat/bridge/src/courier.js`: success is taken from what the courier reports (`SENT`) rather than
  from its exit code, so a failed delivery rejects and the caller requeues. Addressing moved to the
  session name, which is the only handle `ListAgents` offers a courier -- it shows neither the session id
  nor, while Remote Control is connected, the working directory.
- `back-seat/bridge/src/state.js`: the queue and its clock persist in `state.json`, written after the
  clock is set, with a backfill on load for a queue restored without one. Pending permission prompts are
  deliberately not persisted -- each holds a live HTTP request, so a restart genuinely ends them.

Making the queue durable rather than removing the courier was the choice here: the courier is what
reaches an idle session at all, and the free `Stop` path cannot be made to cover it.

## Verification

- A message sent from Telegram was queued, persisted to `state.json`, swept after the grace period, and
  arrived in the target session as a peer message: `courier: delivered to [session-a]` with no "Not
  sent", and the queue drained to empty afterwards.
- Three automated checks in `back-seat/bridge/test/check.js` cover a queued message surviving a restart
  with its clock, a clockless restored queue being given one, and a failed delivery being requeued at
  the front (20 checks pass).
- The supervisor's restart-on-redeploy was **not** observed end to end: the build carrying it is not the
  running exe yet, so the bridge restarts in this session were done by hand.
- Whether the courier picks correctly when two sessions share one folder is **not** tested. It is
  written to prefer an idle candidate and to refuse rather than guess.

## Detection added

- The bridge logs a message on the way in (`queued for <session> (<n> waiting): <text>`). There was
  previously no record at all between "Queued" in Telegram and whatever became of the message.
- A failed courier now logs the reason and sends it to the topic, so a stuck message says so in Telegram
  instead of waiting silently.

## History

- 2026-11-18: first fix (0e5106d).
