const fs = require('fs');
const path = require('path');

/**
 * Everything the bridge remembers: which session owns which Telegram topic,
 * what is queued for each session, and how far each transcript has been read.
 *
 * Sessions are keyed by Claude Code's session id, which survives resume -- so a
 * topic created for a session is still that session's topic the next day.
 */
class State {
  constructor(stateDir, log) {
    this.file = path.join(stateDir, 'state.json');
    this.log = log;
    this.data = { sessions: {}, topics: {} };
    this.load();
    // Queued messages are persisted. The bridge is a supervised child process,
    // so it is restarted whenever it dies or its code changes -- and an
    // in-memory queue meant a message you had already been told was "queued"
    // vanished with it, silently. The pending permission prompts below are the
    // opposite case: they hold a live HTTP request each, so a restart genuinely
    // ends them and there is nothing worth keeping.
    this.queues = this.data.queues || {};
    this.queuedSince = this.data.queuedSince || {};
    // A restored queue with no timestamp -- written by an older bridge, or by a
    // crash between the two writes -- would read as "waited 0ms" forever and
    // never be swept. Treat the restart as the moment it started waiting.
    for (const id of Object.keys(this.queues)) {
      if ((this.queues[id] || []).length && !this.queuedSince[id]) this.queuedSince[id] = Date.now();
    }
    this.prompts = new Map(); // prompt id -> pending permission request
    this.couriersInFlight = new Set(); // sessions a courier is currently delivering to
    // What a courier last handed to each session, so the peer message it
    // becomes is not mirrored straight back to Telegram as a prompt.
    this.lastCouriered = {};
  }

  load() {
    try {
      if (fs.existsSync(this.file)) {
        const parsed = JSON.parse(fs.readFileSync(this.file, 'utf8'));
        this.data = { sessions: {}, topics: {}, queues: {}, queuedSince: {}, ...parsed };
      }
    } catch (err) {
      this.log(`state: ignoring unreadable ${this.file} (${err.message})`);
    }
  }

  save() {
    try {
      fs.writeFileSync(this.file, JSON.stringify(this.data, null, 2));
    } catch (err) {
      this.log(`state: could not save (${err.message})`);
    }
  }

  /** Folds the live queues back into the persisted blob and writes it. */
  saveQueues() {
    for (const id of Object.keys(this.queues)) {
      if (!this.queues[id].length) delete this.queues[id];
    }
    this.data.queues = this.queues;
    this.data.queuedSince = this.queuedSince;
    this.save();
  }

  session(id) {
    return this.data.sessions[id];
  }

  /** Records what a hook told us about a session. Returns the stored record. */
  upsertSession(id, fields) {
    const existing = this.data.sessions[id] || { id, firstSeen: Date.now() };
    const merged = { ...existing, ...fields, id, lastSeen: Date.now() };
    this.data.sessions[id] = merged;
    this.save();
    return merged;
  }

  setTopic(sessionId, threadId) {
    this.data.sessions[sessionId] = { ...(this.data.sessions[sessionId] || { id: sessionId }), threadId };
    this.data.topics[String(threadId)] = sessionId;
    this.save();
  }

  sessionForTopic(threadId) {
    const id = this.data.topics[String(threadId)];
    return id ? this.data.sessions[id] : undefined;
  }

  markEnded(sessionId) {
    const s = this.data.sessions[sessionId];
    if (!s) return undefined;
    s.ended = true;
    s.endedAt = Date.now();
    this.save();
    return s;
  }

  /**
   * Whether a session is in the middle of a turn, from the hook events as they
   * arrive: a prompt starts one, a Stop ends one.
   *
   * It decides which way a queued message should be delivered. A busy session
   * will reach a Stop on its own and take the message for free; an idle one
   * never will, so there is nothing to wait for and the courier should go at
   * once rather than after a grace period.
   */
  setBusy(sessionId, busy) {
    const s = this.data.sessions[sessionId];
    if (!s) return;
    s.busy = !!busy;
    this.save();
  }

  isBusy(sessionId) {
    const s = this.data.sessions[sessionId];
    return !!(s && s.busy);
  }

  markLive(sessionId) {
    const s = this.data.sessions[sessionId];
    if (!s) return;
    delete s.ended;
    delete s.endedAt;
    this.save();
  }

  /** Queued Telegram instructions, delivered at the session's next turn boundary. */
  enqueue(sessionId, text) {
    const queue = (this.queues[sessionId] = this.queues[sessionId] || []);
    queue.push(text);
    // When the oldest waiting message was queued, so a session that never ends
    // a turn can be woken another way instead of waiting forever (courier.js).
    // Set before saving: persisting the queue without its clock would leave
    // restored messages looking as though they had never waited at all, and the
    // courier sweep would never pick them up.
    if (!this.queuedSince[sessionId]) this.queuedSince[sessionId] = Date.now();
    this.saveQueues();
    return queue.length;
  }

  drain(sessionId) {
    const queued = this.queues[sessionId] || [];
    this.queues[sessionId] = [];
    delete this.queuedSince[sessionId];
    this.saveQueues();
    return queued;
  }

  /** Puts drained messages back at the front, for a delivery that failed. */
  requeue(sessionId, messages) {
    if (!messages || !messages.length) return;
    const queue = (this.queues[sessionId] = this.queues[sessionId] || []);
    queue.unshift(...messages);
    if (!this.queuedSince[sessionId]) this.queuedSince[sessionId] = Date.now();
    this.saveQueues();
  }

  /** How long the oldest waiting message has waited, or 0 when none is. */
  queuedForMs(sessionId) {
    const since = this.queuedSince[sessionId];
    return since ? Date.now() - since : 0;
  }

  noteCouriered(sessionId, text) {
    this.lastCouriered[sessionId] = { text: text, at: Date.now() };
  }

  /**
   * Whether `prompt` is just a message this bridge delivered coming back round.
   *
   * A couriered message reaches the session as a peer message, which starts a
   * turn, which fires UserPromptSubmit -- so without this the text you sent
   * from Telegram is mirrored back into the same topic, wrapped in the
   * peer-message boilerplate.
   */
  isCourieredEcho(sessionId, prompt, withinMs = 120000) {
    const last = this.lastCouriered[sessionId];
    if (!last || Date.now() - last.at > withinMs) return false;
    const needle = String(last.text || '').trim();
    if (needle.length < 3) return false;
    return String(prompt || '').indexOf(needle) !== -1;
  }

  sessionsWithQueue() {
    return Object.keys(this.queues).filter((id) => (this.queues[id] || []).length > 0);
  }

  queueDepth(sessionId) {
    return (this.queues[sessionId] || []).length;
  }

  liveSessions() {
    return Object.values(this.data.sessions)
      .filter((s) => !s.ended)
      .sort((a, b) => (b.lastSeen || 0) - (a.lastSeen || 0));
  }
}

module.exports = { State };
