const fs = require('fs');
const http = require('http');
const path = require('path');

const configModule = require('./config');
const { Telegram, esc } = require('./telegram');
const { State } = require('./state');
const { readNewAssistantText } = require('./transcript');
const { deliverByCourier } = require('./courier');
const { readablePrompt } = require('./format');
const {
  VERDICT_PREFIX,
  ANSWER_PREFIX,
  renderPrompt,
  allowOutput,
  denyOutput,
  answerOutput,
} = require('./prompts');

const HEARTBEAT_MS = 10000;

// What the heartbeat file reports about the Telegram side, so a supervisor can
// tell "bridge running and polling" from "bridge running but cut off" without
// talking to Telegram itself (see back_seat.h in the app).
const telegram = { polled: false, ok: false, error: '', at: 0 };

function log(line) {
  process.stdout.write('[' + new Date().toISOString() + '] ' + line + '\n');
}

const cfg = configModule.load();
const tg = new Telegram(cfg.botToken, log);
const state = new State(cfg.stateDir, log);
const heartbeatPath = path.join(cfg.stateDir, 'bridge.json');

/* ------------------------------------------------------------------ topics */

function topicName(session) {
  const folder = (session.cwd || '').split(/[\\/]/).filter(Boolean).pop() || 'session';
  return folder + ' #' + session.id.slice(0, 8);
}

/**
 * One topic per session id, created on first sight and reused for the life of
 * that session -- including across resume, since Claude Code keeps the id.
 */
async function ensureTopic(session) {
  if (session.threadId) {
    if (session.topicClosed) {
      try {
        await tg.reopenTopic(cfg.chatId, session.threadId);
      } catch (err) {
        log('topic: could not reopen ' + session.threadId + ' (' + err.message + ')');
      }
      state.upsertSession(session.id, { topicClosed: false });
    }
    return session.threadId;
  }
  const topic = await tg.createTopic(cfg.chatId, topicName(session));
  state.setTopic(session.id, topic.message_thread_id);
  log('topic: created ' + topic.message_thread_id + ' for ' + session.id.slice(0, 8));
  return topic.message_thread_id;
}

async function sendToSession(session, text, options) {
  const threadId = await ensureTopic(session);
  return tg.send(cfg.chatId, text, Object.assign({}, options, { threadId }));
}

// For text of unknown length -- a turn's reply, a prompt. Split across as many
// messages as it takes rather than clipped, since Telegram refuses anything
// over 4096 characters outright.
async function sendPlainToSession(session, text, options) {
  const threadId = await ensureTopic(session);
  return tg.sendPlain(cfg.chatId, text, Object.assign({}, options, { threadId }));
}

/* ------------------------------------------------------- hook event intake */

async function onSessionStart(payload) {
  const session = state.upsertSession(payload.session_id, {
    cwd: payload.cwd,
    transcriptPath: payload.transcript_path,
    configDir: payload.config_dir,
    socket: payload.messaging_socket,
    source: payload.source,
  });
  state.markLive(payload.session_id);
  state.setBusy(payload.session_id, false);
  const threadId = await ensureTopic(session);
  await tg.send(cfg.chatId, '<b>Session open</b>\n<code>' + esc(session.cwd || '?') + '</code>', {
    threadId,
  });
}

async function onSessionEnd(payload) {
  const session = state.markEnded(payload.session_id);
  if (!session || !session.threadId) return;
  await tg.send(cfg.chatId, '<i>Session ended.</i>', { threadId: session.threadId });
  try {
    await tg.closeTopic(cfg.chatId, session.threadId);
    state.upsertSession(session.id, { topicClosed: true });
  } catch (err) {
    log('topic: could not close ' + session.threadId + ' (' + err.message + ')');
  }
}

/**
 * What you typed locally, mirrored into the session's topic.
 *
 * Without this the topic reads as a monologue -- answers with no visible
 * question -- so following a session from a phone means guessing what prompted
 * each reply.
 */
async function onUserPrompt(payload) {
  const session = state.session(payload.session_id);
  if (!session || !cfg.sendAssistantReplies) return;
  state.markLive(payload.session_id);
  state.setBusy(payload.session_id, true);
  const prompt = (payload.prompt || '').trim();
  if (!prompt) return;
  // Don't mirror back what we just delivered. A couriered message arrives as a
  // peer message, which starts a turn and fires this hook, so the text the user
  // sent from Telegram would return to the same topic wrapped in Claude Code's
  // peer-message boilerplate.
  if (state.isCourieredEcho(payload.session_id, prompt)) {
    log('not mirroring a prompt for ' + session.id.slice(0, 8) + ': it is our own couriered message');
    return;
  }
  try {
    await sendPlainToSession(session, readablePrompt(prompt), { prefix: '<b>›</b> ' });
    log('mirrored a prompt for ' + session.id.slice(0, 8) + ' (' + prompt.length + ' chars)');
  } catch (err) {
    log('prompt: could not mirror for ' + session.id.slice(0, 8) + ' (' + err.message + ')');
  }
}

async function onNotification(payload) {
  const session = state.session(payload.session_id);
  if (!session) return;
  state.markLive(payload.session_id);
  const label = payload.notification_type || 'notification';
  await sendToSession(session, '<b>' + esc(label) + '</b>\n' + esc(payload.message || ''));
}

/**
 * End of a turn: report what Claude said, then hand over any instruction that
 * arrived from Telegram while the turn was running.
 *
 * Returning a block decision with a reason is what makes a Telegram message
 * become the session's next instruction. See README, "Why inbound works this
 * way" -- the inbox socket's message format is undocumented and nothing we
 * tried was delivered, so this is the supported path.
 */
async function onStop(payload) {
  const session = state.session(payload.session_id);
  if (!session) return {};
  // An arriving hook event proves the session is alive, whatever bootstrap's
  // reconciliation concluded.
  state.markLive(payload.session_id);
  state.setBusy(payload.session_id, false);

  if (cfg.sendAssistantReplies && payload.transcript_path) {
    const read = readNewAssistantText(payload.transcript_path, session.transcriptOffset || 0);
    state.upsertSession(session.id, {
      transcriptOffset: read.offset,
      transcriptPath: payload.transcript_path,
    });
    if (read.text) {
      // maxReplyChars caps how much of a turn is worth forwarding at all; what
      // does get forwarded is split across messages, not truncated to one.
      //
      // When it does bite, say so plainly and say how much was dropped. A bare
      // "[...]" is indistinguishable from Telegram having cut the message off,
      // which is a different problem with a different fix.
      const dropped = read.text.length - cfg.maxReplyChars;
      const clipped =
        dropped > 0
          ? read.text.slice(0, cfg.maxReplyChars) +
            '\n\n[' + dropped + ' more characters not sent -- raise maxReplyChars to see them]'
          : read.text;
      if (dropped > 0) {
        log('reply for ' + session.id.slice(0, 8) + ' clipped at maxReplyChars (' + dropped + ' dropped)');
      }
      try {
        await sendPlainToSession(session, clipped);
      } catch (err) {
        log('stop: could not send reply for ' + session.id.slice(0, 8) + ' (' + err.message + ')');
      }
    }
  }

  const queued = state.drain(payload.session_id);
  if (queued.length === 0) return {};
  log('stop: delivering ' + queued.length + ' queued message(s) to ' + payload.session_id.slice(0, 8));
  return { decision: 'block', reason: queued.join('\n\n') };
}

/**
 * A pending permission prompt, mirrored to Telegram. The hook stays blocked for
 * as long as this takes, which is exactly as long as the editor's own dialog
 * would have been waiting anyway.
 */
function onPermissionRequest(payload) {
  const session = state.session(payload.session_id);
  if (!session) return Promise.resolve({});
  const id = payload.prompt_id || payload.session_id + ':' + Date.now();

  return new Promise((resolve) => {
    const pending = { id: id, payload: payload, settled: false };
    state.prompts.set(id, pending);

    pending.finish = function finish(output, note, how) {
      if (pending.settled) return;
      pending.settled = true;
      clearTimeout(pending.timer);
      state.prompts.delete(id);
      // What was decided, for whom, and how, is the one thing worth being able
      // to reconstruct later: this is the record of a tool call being approved.
      const decided =
        (output && output.hookSpecificOutput && output.hookSpecificOutput.decision.behavior) ||
        'no decision';
      log(
        'permission: ' +
          (payload.tool_name || 'tool') +
          ' in ' +
          payload.session_id.slice(0, 8) +
          ' -> ' +
          decided +
          (how ? ' (' + how + ')' : '')
      );
      if (note) sendToSession(session, note).catch(function () {});
      resolve(output);
    };

    pending.timer = setTimeout(function () {
      if (cfg.permissionTimeoutFallback === 'deny') {
        pending.finish(
          denyOutput('No answer from Telegram before the deadline.'),
          '<i>Timed out: denied.</i>',
          'timed out'
        );
      } else {
        // No decision: the editor's own dialog takes it from here, so nothing
        // is lost by not having answered in Telegram.
        pending.finish({}, '<i>Timed out: no answer sent. Decide in the editor.</i>', 'timed out');
      }
    }, cfg.permissionTimeoutMs);

    const rendered = renderPrompt(pending);
    sendToSession(session, rendered.text, { keyboard: rendered.keyboard })
      .then(function (msg) {
        pending.chatMessageId = msg && msg.message_id;
      })
      .catch(function (err) {
        log('permission: could not reach Telegram (' + err.message + '); falling back to the editor');
        pending.finish({}, undefined, 'telegram unreachable');
      });
  });
}

/* ------------------------------------------------------------ http (hooks) */

function readBody(req) {
  return new Promise(function (resolve, reject) {
    let raw = '';
    req.on('data', function (d) {
      raw += d;
      if (raw.length > 4 * 1024 * 1024) reject(new Error('hook payload too large'));
    });
    req.on('end', function () {
      try {
        resolve(raw ? JSON.parse(raw) : {});
      } catch (err) {
        reject(err);
      }
    });
    req.on('error', reject);
  });
}

const server = http.createServer(async function (req, res) {
  function reply(code, body) {
    const json = JSON.stringify(body || {});
    res.writeHead(code, {
      'content-type': 'application/json',
      'content-length': Buffer.byteLength(json),
    });
    res.end(json);
  }

  if (req.method !== 'POST') return reply(405, { error: 'POST only' });

  let payload;
  try {
    payload = await readBody(req);
  } catch (err) {
    return reply(400, { error: err.message });
  }

  const event = payload.hook_event_name;
  try {
    if (req.url === '/permission') return reply(200, await onPermissionRequest(payload));
    if (req.url === '/stop') return reply(200, await onStop(payload));
    if (req.url === '/event') {
      if (event === 'SessionStart') await onSessionStart(payload);
      else if (event === 'SessionEnd') await onSessionEnd(payload);
      else if (event === 'Notification') await onNotification(payload);
      else if (event === 'UserPromptSubmit') await onUserPrompt(payload);
      return reply(200, {});
    }
    if (req.url === '/health') return reply(200, { ok: true, sessions: state.liveSessions().length });
    return reply(404, { error: 'unknown endpoint' });
  } catch (err) {
    log('hook ' + (event || req.url) + ': ' + err.message);
    // A failure here must never decide a prompt, so answer with no decision.
    return reply(200, {});
  }
});

/* -------------------------------------------------------- telegram inbound */

function senderAllowed(fromId) {
  return cfg.allowedUserIds.indexOf(Number(fromId)) !== -1;
}

/** Callback data is `v:<promptId>:<verdict>` or `a:<promptId>:<qIdx>:<optIdx>`. */
function parseCallbackData(data) {
  const parts = String(data || '').split(':');
  const kind = parts.shift();
  if (kind === VERDICT_PREFIX) {
    const verdict = parts.pop();
    return { kind: kind, promptId: parts.join(':'), verdict: verdict };
  }
  if (kind === ANSWER_PREFIX) {
    const optionIndex = Number(parts.pop());
    const questionIndex = Number(parts.pop());
    return { kind: kind, promptId: parts.join(':'), questionIndex: questionIndex, optionIndex: optionIndex };
  }
  return { kind: undefined };
}

async function handleCallback(cb) {
  if (!senderAllowed(cb.from && cb.from.id)) {
    await tg.answerCallback(cb.id, 'Not allowed.');
    log('gate: rejected callback from user ' + (cb.from && cb.from.id));
    return;
  }
  const parsed = parseCallbackData(cb.data);
  // The verdict is bound to the prompt id Claude Code generated for this
  // request, so a button tapped after that prompt is gone decides nothing.
  const target = parsed.promptId ? state.prompts.get(parsed.promptId) : undefined;
  if (!target) {
    await tg.answerCallback(cb.id, 'That prompt is no longer waiting.');
    return;
  }
  if (cb.message) tg.editKeyboardAway(cfg.chatId, cb.message.message_id).catch(function () {});

  if (parsed.kind === VERDICT_PREFIX) {
    if (parsed.verdict === 'allow') {
      target.finish(allowOutput(), '<i>Allowed from Telegram.</i>', 'tapped by ' + cb.from.id);
      await tg.answerCallback(cb.id, 'Allowed');
    } else {
      target.finish(denyOutput('Denied from Telegram.'), '<i>Denied from Telegram.</i>', 'tapped by ' + cb.from.id);
      await tg.answerCallback(cb.id, 'Denied');
    }
    return;
  }

  if (parsed.kind === ANSWER_PREFIX) {
    const answered = answerOutput(target.payload.tool_input, parsed.questionIndex, parsed.optionIndex);
    if (!answered) {
      await tg.answerCallback(cb.id, 'That option is gone.');
      return;
    }
    target.finish(
      answered.output,
      '<i>Answered: ' + esc(answered.label) + '</i>',
      'answered "' + answered.label + '" by ' + cb.from.id
    );
    await tg.answerCallback(cb.id, answered.label);
  }
}

async function handleMessage(msg) {
  const fromId = msg.from && msg.from.id;
  // The group echoes the bridge's own posts and its topic-created service
  // messages back as updates. They are not someone trying to send a command,
  // so drop them before the gate logs a rejection.
  if (msg.from && msg.from.is_bot) return;
  if (msg.forum_topic_created || msg.forum_topic_closed || msg.forum_topic_reopened) return;
  if (!senderAllowed(fromId)) {
    log('gate: ignored message from user ' + fromId);
    return;
  }
  const text = (msg.text || '').trim();
  if (!text) return;
  const threadId = msg.message_thread_id;

  if (text === '/sessions' || text === '/help' || text === '/start') {
    const live = state.liveSessions();
    const lines = live.length
      ? live.map(function (s) {
          return '&bull; <code>' + esc(s.cwd || '?') + '</code> #' + s.id.slice(0, 8);
        })
      : ['<i>No live sessions.</i>'];
    await tg.send(
      cfg.chatId,
      ['<b>back-seat</b>', 'Write in a session topic to send that session an instruction.', 'It is delivered when that session next finishes a turn.', '', '<b>Live sessions</b>']
        .concat(lines)
        .join('\n'),
      { threadId: threadId }
    );
    return;
  }

  const session = threadId ? state.sessionForTopic(threadId) : undefined;
  if (!session) {
    await tg.send(
      cfg.chatId,
      '<i>No session owns this topic. Write inside a session topic, or send /sessions.</i>',
      { threadId: threadId }
    );
    return;
  }
  if (session.ended) {
    await tg.send(cfg.chatId, '<i>That session has ended, so nothing can be delivered to it.</i>', {
      threadId: threadId,
    });
    return;
  }

  // Logged on the way in. Without this there was no trace of a message between
  // "queued" in Telegram and whatever happened to it later, which is exactly
  // the gap you need filled when one goes missing.
  const busy = state.isBusy(session.id);
  const depth = state.enqueue(session.id, text);
  log(
    'queued for ' + session.id.slice(0, 8) + ' (' + depth + ' waiting, session ' +
      (busy ? 'busy' : 'idle') + '): ' + text.slice(0, 80)
  );
  // Say which way it is going. "Delivered when this session finishes its turn"
  // is actively misleading for an idle session, which has no turn to finish --
  // it reads as "soon" and means "never" until something else happens.
  const waiting = depth > 1 ? ' (' + depth + ' waiting)' : '';
  const note = busy
    ? 'Queued' + waiting + '; delivered when this session finishes its turn.'
    : 'Queued' + waiting + '; the session is idle, so waking it now.';
  await tg.send(cfg.chatId, '<i>' + note + '</i>', { threadId: threadId });
}

/**
 * Anything still waiting after the grace period gets a courier.
 *
 * The grace exists so the free path wins when it can: a session mid-turn will
 * end that turn and take the message through its `Stop` hook at no cost. Only
 * what is still sitting there afterwards -- a session idle with no turn coming
 * -- is worth spending a courier on.
 */
async function sweepStuckQueues() {
  if (!cfg.idleCourierAfterMs) return; // 0 turns the courier off
  for (const sessionId of state.sessionsWithQueue()) {
    // A busy session is given the grace period to finish its turn and take the
    // message through its own Stop hook, which costs nothing. An idle one has
    // no turn to finish, so waiting only delays it -- that wait is what made
    // inbound look broken when it was merely slow.
    const waitFor = state.isBusy(sessionId) ? cfg.idleCourierAfterMs : 0;
    if (state.queuedForMs(sessionId) < waitFor) continue;
    const session = state.session(sessionId);
    if (!session || session.ended) continue;
    if (state.couriersInFlight.has(sessionId)) continue;

    // Taken out of the queue before delivery, so the Stop hook can't hand the
    // same message over a second time; put back if the courier fails.
    const queued = state.drain(sessionId);
    if (!queued.length) continue;
    state.couriersInFlight.add(sessionId);
    log('courier: ' + sessionId.slice(0, 8) + ' has not ended a turn, waking it with ' + queued.length + ' message(s)');
    try {
      const delivered = queued.join('\n\n');
      state.noteCouriered(sessionId, delivered);
      await deliverByCourier({
        session: session,
        text: delivered,
        stateDir: cfg.stateDir,
        model: cfg.courierModel,
        log: log,
      });
      await sendToSession(session, '<i>Delivered to the session.</i>').catch(function () {});
    } catch (err) {
      state.requeue(sessionId, queued);
      log('courier: ' + sessionId.slice(0, 8) + ' failed -- ' + err.message);
      await sendToSession(
        session,
        '<i>Could not wake the session: ' + esc(err.message) + '. It stays queued for its next turn.</i>'
      ).catch(function () {});
    } finally {
      state.couriersInFlight.delete(sessionId);
    }
  }
}

async function pollLoop() {
  for (;;) {
    try {
      const updates = await tg.poll(cfg.pollTimeoutSeconds);
      telegram.polled = true;
      telegram.ok = true;
      telegram.error = '';
      telegram.at = Date.now();
      for (const u of updates) {
        if (u.callback_query) await handleCallback(u.callback_query);
        else if (u.message) await handleMessage(u.message);
      }
    } catch (err) {
      telegram.polled = true;
      telegram.ok = false;
      telegram.error = err.message;
      telegram.at = Date.now();
      log('telegram: ' + err.message);
      await new Promise(function (r) {
        setTimeout(r, 5000);
      });
    }
  }
}

/* -------------------------------------------------------- bootstrap + main */

/**
 * Sessions already running when the bridge starts never sent a SessionStart, so
 * read vscode-border's status files to know about them. They get a topic as
 * soon as their next hook event arrives.
 */
function bootstrapFromStatusDir() {
  let entries;
  try {
    entries = fs.readdirSync(cfg.statusDir).filter(function (f) {
      return f.endsWith('.ini');
    });
  } catch {
    return;
  }
  // Sessions that ended while the bridge was down never sent a SessionEnd, so
  // they would still look live and /sessions would list sessions long gone.
  // The status hook deletes a session's file when it ends, so a live-looking
  // session with no file is finished. A later hook event revives it.
  const liveIds = new Set(entries.map((f) => path.basename(f, '.ini')));
  let reconciled = 0;
  for (const session of state.liveSessions()) {
    if (!liveIds.has(session.id)) {
      state.markEnded(session.id);
      reconciled += 1;
    }
  }
  if (reconciled) log('bootstrap: marked ' + reconciled + ' session(s) ended that finished while down');

  for (const file of entries) {
    const id = path.basename(file, '.ini');
    if (state.session(id)) {
      state.markLive(id);
      continue;
    }
    const fields = {};
    const raw = fs.readFileSync(path.join(cfg.statusDir, file), 'utf8');
    for (const line of raw.split(/\r?\n/)) {
      const eq = line.indexOf('=');
      if (eq > 0) fields[line.slice(0, eq)] = line.slice(eq + 1);
    }
    state.upsertSession(id, {
      cwd: fields.cwd,
      transcriptPath: fields.transcript,
      configDir: fields.config_dir,
      preexisting: true,
    });
  }
  log('bootstrap: read ' + entries.length + ' status file(s) from ' + cfg.statusDir);
}

function writeHeartbeat() {
  fs.writeFileSync(
    heartbeatPath,
    JSON.stringify(
      {
        port: cfg.port,
        pid: process.pid,
        at: Date.now(),
        // Until the first long-poll returns -- up to pollTimeoutSeconds -- there
        // is nothing to say about Telegram yet, which is "still starting", not
        // "cut off". A supervisor needs to tell those apart.
        telegramPolled: telegram.polled,
        telegramOk: telegram.ok,
        telegramError: telegram.error,
        sessions: state.liveSessions().length,
      },
      null,
      2
    )
  );
}

function shutdown() {
  try {
    fs.unlinkSync(heartbeatPath);
  } catch {}
  process.exit(0);
}

// Telegram's long-polling is exclusive per bot token, so a second bridge would
// steal the first one's updates. The port is the guard: losing the bind means
// one is already running, which is not an error worth a stack trace.
server.on('error', function (err) {
  if (err.code === 'EADDRINUSE') {
    log('port ' + cfg.port + ' is already in use; another bridge is running. Nothing to do.');
    process.exit(0);
  }
  log('could not listen on 127.0.0.1:' + cfg.port + ' (' + err.message + ')');
  process.exit(1);
});

bootstrapFromStatusDir();
server.listen(cfg.port, '127.0.0.1', function () {
  writeHeartbeat();
  setInterval(writeHeartbeat, HEARTBEAT_MS).unref();
  log('bridge listening on 127.0.0.1:' + cfg.port + '; ' + state.liveSessions().length + ' session(s) known');
  pollLoop();
  // Separate from the Telegram poll loop: a long poll blocks for up to
  // pollTimeoutSeconds, and a message waiting on an idle session should not
  // have to wait for that to come round.
  setInterval(function () {
    sweepStuckQueues().catch(function (err) {
      log('courier sweep: ' + err.message);
    });
  }, 5000).unref();
});
process.on('SIGINT', shutdown);
process.on('SIGTERM', shutdown);
