# back-seat

Drive the Claude Code sessions on this machine from a Telegram conversation.

Every session gets its own Telegram topic. What Claude says arrives there, tool approvals and
multiple-choice questions arrive there as buttons you can tap, and anything you write in a topic
becomes that session's next instruction. Sessions started from the VS Code panel are included —
back-seat installs as hooks, so nothing about how you launch Claude has to change.

back-seat is a module of vscode-border rather than a program of its own. The app installs its hooks,
runs the bridge as a child process and shows its state on the hub, so there is nothing separate to
start, autostart or keep alive.

```
                              vscode-border (the app)
                                |            |                       installs hooks |    runs as |       `-- hub indicator
                   in every     |      child |
                 Claude profile |            v
                                |     bridge (node) <--one long-poller--> Telegram
                                v            ^
                       every Claude session  |
                         hook client (ps1) --'  127.0.0.1 HTTP
```

## What it does

| | |
|---|---|
| Reaches every session | Each session registers itself through a `SessionStart` hook. One bot, one poller, all sessions. |
| Works across profiles | The app installs the hooks in every Claude account in `config.ini`, and removes them from an account you drop. |
| Stays running | The bridge is the app's child, in a job object: it starts with the app, is relaunched if it dies, and never outlives it. |
| Says when it's broken | A dot at the left end of the hub's usage strip. Hover it for the detail. |
| Tells sessions apart | One Telegram forum topic per session, named `<folder> #<short-id>`. |
| Shows Claude's replies | Read from the session's transcript at the end of each turn. |
| Takes instructions | A message in a topic becomes that session's next instruction -- at its next turn boundary, or via a courier if it is sitting idle. |
| Mirrors your prompts | What you type in the editor appears in the topic too, so it reads as a conversation rather than a monologue. |
| Survives long replies | Anything too long for one Telegram message is split across several, numbered. |
| Answers tool approvals | `Allow` / `Deny` buttons, answered through the `PermissionRequest` hook. |
| Answers questions | An `AskUserQuestion` prompt becomes one button per option. |

## Setup

### 1. Make the bot

Message [@BotFather](https://t.me/BotFather), send `/newbot`, and follow the prompts. It replies with a
token like `123456789:AA...`. That token is the bot: treat it as a password.

Then send BotFather `/setprivacy` → pick your bot → **Disable**. Without this, a bot in a group only
sees messages that start with `/`, and your instructions never reach it.

### 2. Make the group and turn on topics

1. Create a new Telegram group (just you is fine).
2. Add your bot to it, and promote the bot to admin — creating topics needs admin rights.
3. Group settings → **Topics** → on. This makes it a forum, which is what gives each session its own
   thread.

### 3. Collect the three ids

- **Bot token**: from BotFather.
- **Chat id**: send any message in the group, then open
  `https://api.telegram.org/bot<TOKEN>/getUpdates` in a browser and read `message.chat.id`. A forum
  group's id is negative and starts with `-100`.
- **Your user id**: in the same output, `message.from.id`. This is the one that gates everything.

### 4. Fill in the config

Build once (`.\build.ps1`) and the app seeds `bin\back-seat\config.json` from
`config.example.json`. Edit that copy — not the one in the repo — the same way you edit
`bin\config.ini`. `bin\` is gitignored, so the bot token cannot be committed by accident.

| Key | Meaning |
|---|---|
| `botToken` | From BotFather. |
| `chatId` | The forum group, negative. |
| `allowedUserIds` | Telegram user ids allowed to send and to tap buttons. Everyone else is ignored. |
| `port` | Local port the hooks post to. Default `8477`. |
| `permissionTimeoutMs` | How long a prompt waits for a Telegram answer. Default 9 minutes. |
| `permissionTimeoutFallback` | `no-decision` (default) hands the prompt back to the editor; `deny` refuses it. |
| `sendAssistantReplies` | Send Claude's prose to Telegram at the end of each turn. |
| `maxReplyChars` | How much of a turn's reply is worth forwarding at all. What is forwarded gets split across messages, not truncated. |
| `idleCourierAfterMs` | How long a queued message waits for the free `Stop` path before a courier wakes the session. `0` disables the courier. |
| `courierModel` | Model the courier runs on. Haiku by default; it only has to call two tools. |

`statusDir` is optional: without it the bridge finds vscode-border's session status files on its own,
whether it is running from `bin\back-seat\` or straight out of the repo.

Check the Telegram side before relying on it:

```sh
node bin/back-seat/bridge/preflight.js
```

It is read-only — it sends no messages and creates no topics — and it catches the things that
otherwise fail quietly: a bad token, a group the bot isn't in, Topics left off, a bot that isn't admin,
an allowlisted id that isn't a member.

### 5. Turn it on

```ini
back_seat_enabled=true
```

in `bin\config.ini`, then restart the app (or reload config from the tray menu). That is the whole
installation. The app:

- installs back-seat's five hooks (`SessionStart`, `SessionEnd`, `Notification`, `Stop`,
  `PermissionRequest`) into every Claude account in `config.ini`, and takes them out again when you set
  this back to `false` or drop an account — the same machinery that installs the status-indicator hooks
  (`src/claude_hook_install.h`);
- starts the bridge and relaunches it if it dies;
- shows its state on the hub.

Nothing needs installing by hand, and there is no separate autostart: the app already starts at logon,
and the bridge is its child.

Sessions that were already running when the hooks went in pick them up when they next restart.

## Using it

- **Read along** — each session's topic gets what Claude said at the end of every turn.
- **Send an instruction** — write in the topic. It is delivered when that session next finishes a
  turn, and the bridge confirms with `Queued`.
- **Approve a tool** — tap `Allow` or `Deny`. The editor's dialog disappears, because the hook has
  answered for you.
- **Answer a question** — tap the option you want.
- **`/sessions`** — list live sessions.

Either side can answer first: whichever comes first wins, the same way Remote Control and the
terminal race.

## Why inbound works this way

A Telegram message is delivered **at the session's next turn boundary**, not the instant it arrives.
That is a real limitation, and it is deliberate.

Claude Code gives each session an inbox socket (a named pipe on Windows) and exports its path and a
token to hooks, which looks like the obvious way to push a message into an idle session. The auth line
is documented — `{"type":"auth","token":"<token>"}` — but **the format of the message line that
follows is not**. Six plausible shapes were tried against a live session with
`crossSessionInbound: "accept"`:

```
{"type":"message","message":"..."}      {"message":"..."}
{"type":"message","text":"..."}         {"type":"message","content":"..."}
{"type":"peer_message","message":"..."} {"type":"user_message","message":"..."}
```

Every one was accepted by the socket — the server never closed the connection, which means the auth
line was valid — and **none was delivered**. The target session's transcript recorded no peer message
for any of them. So the socket is not a foundation to build on until that format is documented.

What is documented and works is a hook's return value. A `Stop` hook returning
`{"decision":"block","reason":"<text>"}` makes that text the session's next instruction. That is the
path back-seat uses, and it costs nothing in the normal case, because the moment you want to send an
instruction is usually the moment Claude has just finished something.

A session that is **idle** has no turn to end, so the `Stop` path never comes round for it — and that is
exactly the session you want to reach from your phone. So anything still queued after
`idleCourierAfterMs` (45s by default) gets a **courier**: a throwaway headless session whose only job is
to call `SendMessage` at the target and exit. Claude Code's documented behaviour does the rest — a
message arriving at an idle session starts a new turn there.

The grace period is what keeps this cheap. A session mid-turn ends that turn and takes the message
through its own `Stop` hook for nothing; only what is still stuck afterwards costs a courier, which is
one model turn on Haiku. Set `idleCourierAfterMs` to 0 to turn the courier off and go back to waiting
for a turn boundary.

Addressing is the awkward part. `ListAgents` gives a courier a session's name and status, but neither its
id nor — while Remote Control is connected — its working directory. A name begins with its folder
(`vscode-border-32`), so that is the handle: one match is the target, several means prefer the idle one,
and anything still ambiguous is refused rather than guessed. A message delivered to the wrong session
would be worse than one that waits.

The courier runs with hooks disabled and from a neutral directory. Otherwise it would be a Claude Code
session like any other: it would fire back-seat's own hooks and earn itself a Telegram topic, and —
being named after its working directory — a courier started in the target's folder would be named like
the very session it is looking for.

## Why a blocking hook, and what happens when it fails

Answering a prompt remotely has exactly one mechanism: the `PermissionRequest` hook's return value.
A hook returns once, so it has to block while waiting for your answer.

That costs less than it sounds. A pending prompt has **already** stopped the session — it is sitting
in the editor waiting for you. The hook does not add a stall; it adds somewhere else to answer from.

The failure modes are handled so that back-seat can never be the reason a session hangs:

- **Bridge not running, or its heartbeat older than 60s** — the hook exits immediately with no output.
  Claude Code behaves exactly as if back-seat were not installed.
- **Bridge up but Telegram unreachable** — the prompt is answered with no decision, and the editor's
  own dialog takes over.
- **Nobody answers before `permissionTimeoutMs`** — the configured fallback applies, `no-decision` by
  default, and a note is sent to the topic.
- **Any error anywhere in the hook** — silent exit 0.

A verdict is bound to the `prompt_id` Claude Code generated for that request, so a button tapped after
its prompt is gone decides nothing rather than landing on a later, unrelated prompt.

## Limits

- **An idle session costs a courier.** Free delivery needs a turn boundary; see above.
- **One question at a time.** An `AskUserQuestion` prompt with several questions shows the first one and
  answers only that; the message says so. Whether Claude Code accepts a partial `answers` map or re-asks
  has not been tested.
- **Single-select only.** Tapping a button sets one answer. A multi-select question gets one of its
  options, not a combination.
- **Only what `PermissionRequest` covers.** Tool approvals and `AskUserQuestion` reach Telegram. Project
  trust and MCP consent dialogs do not.
- **One bridge per bot token.** Telegram's long-polling is exclusive per token, so two bridges on one
  token would steal each other's updates.

## Security

- Only the Telegram user ids in `allowedUserIds` can send messages or tap buttons. Anything else is
  logged and dropped. Gating is on **sender id**, never the chat id: anyone who can reply to this bot
  can approve tool use in a session with filesystem access.
- The bridge refuses to start with an empty `allowedUserIds`.
- It listens on `127.0.0.1` only.
- Tool inputs and paths are HTML-escaped before going to Telegram.

## The hub dot

At the left end of the usage strip, with the detail on hover:

| | |
|---|---|
| steady green | running and polling Telegram |
| pulsing yellow | starting, or waiting for its first poll (up to `pollTimeoutSeconds`) |
| pulsing amber | running but cut off from Telegram |
| pulsing red outline | should be running and isn't -- no config, no `node`, or it keeps dying |
| nothing | `back_seat_enabled=false`; the strip reserves no space for it |

Down is drawn hollow rather than just another colour, because absence is the state you would otherwise
never find out about: an unsupervised bridge dying silently is exactly what went wrong before this was a
module of the app.

## How it fits into vscode-border

| Piece | Where |
|---|---|
| Hook install/removal | `src/claude_hook_install.*`, shared with the AI status indicator |
| Supervision + status | `src/back_seat.*` |
| Setting | `back_seat_enabled` in `config.ini` |
| Deployed to | `bin\back-seat\` by `build.ps1` |
| Session list it reads | `bin\claude_status\*.ini`, written by the status indicator's hooks |

The one thing back-seat does not own is the session registry: it reuses the per-session status files
the AI status indicator already writes, which is how a session that started before the bridge still
shows up.

## Checks

```sh
cd back-seat/bridge
node test/check.js
```

Covers the decision shapes Claude Code expects, the `AskUserQuestion` answer format, callback-data
binding, HTML escaping, and the transcript reader's offset handling — including partial lines and a
rotated transcript.

Verified by hand on Claude Code 2.1.325, native Windows:

- `PermissionRequest` fires for `AskUserQuestion` as well as for `Bash`, `PowerShell` and `Glob`.
- The hook client stays silent and exits 0 with no heartbeat, a stale heartbeat, and a dead port, and
  passes a decision through verbatim when the bridge returns one.
- `/permission` falls back to no decision when Telegram is unreachable.
- The bridge lists already-running sessions from vscode-border's status files at startup, and retires
  sessions that ended while it was down so `/sessions` doesn't list sessions long gone.
- A second bridge finds the port taken, logs it and exits 0.

Verified against a real bot:

- A session registering itself through its `SessionStart` hook and getting its own topic, with no help
  beyond installing the hooks.
- Tapping `Allow` returning
  `{"hookSpecificOutput":{"hookEventName":"PermissionRequest","decision":{"behavior":"allow"}}}` —
  which only a tap produces, since the timeout fallback returns `{}`.

Not yet verified end to end: answering an `AskUserQuestion` from Telegram (a different return shape —
`allow` plus `updatedInput`), closing and reopening a topic, and the inbound queue being delivered at a
`Stop`.
