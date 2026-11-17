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
    this.queues = {}; // session id -> [text]; deliberately not persisted
    this.queuedSince = {}; // session id -> when its oldest waiting message arrived
    this.prompts = new Map(); // prompt id -> pending permission request
    this.couriersInFlight = new Set(); // sessions a courier is currently delivering to
  }

  load() {
    try {
      if (fs.existsSync(this.file)) {
        const parsed = JSON.parse(fs.readFileSync(this.file, 'utf8'));
        this.data = { sessions: {}, topics: {}, ...parsed };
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
    if (!this.queuedSince[sessionId]) this.queuedSince[sessionId] = Date.now();
    return queue.length;
  }

  drain(sessionId) {
    const queued = this.queues[sessionId] || [];
    this.queues[sessionId] = [];
    delete this.queuedSince[sessionId];
    return queued;
  }

  /** Puts drained messages back at the front, for a delivery that failed. */
  requeue(sessionId, messages) {
    if (!messages || !messages.length) return;
    const queue = (this.queues[sessionId] = this.queues[sessionId] || []);
    queue.unshift(...messages);
    if (!this.queuedSince[sessionId]) this.queuedSince[sessionId] = Date.now();
  }

  /** How long the oldest waiting message has waited, or 0 when none is. */
  queuedForMs(sessionId) {
    const since = this.queuedSince[sessionId];
    return since ? Date.now() - since : 0;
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
