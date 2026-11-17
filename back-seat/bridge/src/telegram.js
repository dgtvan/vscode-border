const https = require('https');

/** Minimal Telegram Bot API client: no dependencies, long-polling getUpdates. */
class Telegram {
  constructor(token, log) {
    this.token = token;
    this.log = log;
    this.offset = 0;
  }

  call(method, body, timeoutMs = 20000) {
    const payload = JSON.stringify(body || {});
    const options = {
      hostname: 'api.telegram.org',
      path: `/bot${this.token}/${method}`,
      method: 'POST',
      headers: { 'content-type': 'application/json', 'content-length': Buffer.byteLength(payload) },
      timeout: timeoutMs,
    };
    return new Promise((resolve, reject) => {
      const req = https.request(options, (res) => {
        let raw = '';
        res.on('data', (d) => (raw += d));
        res.on('end', () => {
          let parsed;
          try {
            parsed = JSON.parse(raw);
          } catch {
            return reject(new Error(`${method}: unparseable response (HTTP ${res.statusCode})`));
          }
          if (!parsed.ok) return reject(new Error(`${method}: ${parsed.description || 'not ok'}`));
          resolve(parsed.result);
        });
      });
      req.on('timeout', () => req.destroy(new Error(`${method}: timed out`)));
      req.on('error', reject);
      req.end(payload);
    });
  }

  /** One long-poll cycle. Returns the updates received, after advancing the offset. */
  async poll(timeoutSeconds) {
    const updates = await this.call(
      'getUpdates',
      {
        offset: this.offset,
        timeout: timeoutSeconds,
        allowed_updates: ['message', 'callback_query'],
      },
      (timeoutSeconds + 15) * 1000
    );
    for (const u of updates) if (u.update_id >= this.offset) this.offset = u.update_id + 1;
    return updates;
  }

  send(chatId, text, { threadId, keyboard } = {}) {
    const body = { chat_id: chatId, text, parse_mode: 'HTML', disable_web_page_preview: true };
    if (threadId) body.message_thread_id = threadId;
    if (keyboard) body.reply_markup = { inline_keyboard: keyboard };
    return this.call('sendMessage', body);
  }

  createTopic(chatId, name) {
    return this.call('createForumTopic', { chat_id: chatId, name: name.slice(0, 128) });
  }

  closeTopic(chatId, threadId) {
    return this.call('closeForumTopic', { chat_id: chatId, message_thread_id: threadId });
  }

  reopenTopic(chatId, threadId) {
    return this.call('reopenForumTopic', { chat_id: chatId, message_thread_id: threadId });
  }

  answerCallback(id, text) {
    return this.call('answerCallbackQuery', { callback_query_id: id, text: text || '' });
  }

  editKeyboardAway(chatId, messageId) {
    return this.call('editMessageReplyMarkup', {
      chat_id: chatId,
      message_id: messageId,
      reply_markup: { inline_keyboard: [] },
    });
  }
}

/** Telegram sends HTML; escape anything that came from a tool input or a path. */
function esc(s) {
  return String(s === undefined || s === null ? '' : s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;');
}

module.exports = { Telegram, esc };
