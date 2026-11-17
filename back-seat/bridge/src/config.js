const fs = require('fs');
const path = require('path');

const ROOT = path.resolve(__dirname, '..', '..');
// BACK_SEAT_CONFIG points the bridge at a different config file, which is how
// a second bridge or a test run stays clear of the real one.
const CONFIG_PATH = process.env.BACK_SEAT_CONFIG
  ? path.resolve(process.env.BACK_SEAT_CONFIG)
  : path.join(ROOT, 'config.json');
const STATE_DIR = process.env.BACK_SEAT_STATE_DIR
  ? path.resolve(process.env.BACK_SEAT_STATE_DIR)
  : path.join(ROOT, 'state');

const DEFAULTS = {
  port: 8477,
  pollTimeoutSeconds: 50,
  permissionTimeoutMs: 540000,
  permissionTimeoutFallback: 'no-decision',
  sendAssistantReplies: true,
  maxReplyChars: 20000,
  // How long a queued message waits for the free path -- the session's own Stop
  // hook -- before a courier is spent on waking it (courier.js). 0 disables the
  // courier, and messages then wait for a turn to end, however long that takes.
  idleCourierAfterMs: 45000,
  courierModel: 'claude-haiku-5-5',
};

/**
 * Loads config.json, applies defaults and rejects a configuration that would
 * leave the bridge ungated.
 */
function load() {
  if (!fs.existsSync(CONFIG_PATH)) {
    throw new Error(
      `No config at ${CONFIG_PATH}. Copy config.example.json to config.json and fill it in ` +
        '(see back-seat/README.md).'
    );
  }
  const cfg = { ...DEFAULTS, ...JSON.parse(fs.readFileSync(CONFIG_PATH, 'utf8')) };

  if (!cfg.botToken || cfg.botToken.includes('PASTE')) throw new Error('config.botToken is not set.');
  if (!cfg.chatId) throw new Error('config.chatId is not set.');

  // N1: an ungated bridge is a prompt-injection channel into a session with
  // filesystem access, and anyone who can reply can approve tool use. Gate on
  // sender id; a chat id is not an identity.
  if (!Array.isArray(cfg.allowedUserIds) || cfg.allowedUserIds.length === 0) {
    throw new Error('config.allowedUserIds must list at least one Telegram user id.');
  }
  cfg.allowedUserIds = cfg.allowedUserIds.map(Number);
  if (cfg.allowedUserIds.some((id) => !Number.isFinite(id))) {
    throw new Error('config.allowedUserIds must be numeric Telegram user ids.');
  }

  if (!['no-decision', 'deny'].includes(cfg.permissionTimeoutFallback)) {
    throw new Error("config.permissionTimeoutFallback must be 'no-decision' or 'deny'.");
  }

  // vscode-border's per-session status files, used to list sessions that were
  // already running when the bridge started. Where they sit relative to us
  // depends on where the bridge runs from: deployed next to the exe
  // (bin\back-seat\ -> bin\claude_status) or straight out of the repo
  // (back-seat\ -> bin\claude_status). Unless the config names one, take
  // whichever exists so neither layout needs a different config file.
  if (cfg.statusDir) {
    cfg.statusDir = path.resolve(ROOT, cfg.statusDir);
  } else {
    const candidates = [path.resolve(ROOT, '../claude_status'), path.resolve(ROOT, '../bin/claude_status')];
    cfg.statusDir = candidates.find((p) => fs.existsSync(p)) || candidates[0];
  }
  cfg.stateDir = STATE_DIR;
  fs.mkdirSync(STATE_DIR, { recursive: true });
  return cfg;
}

module.exports = { load, ROOT, STATE_DIR };
