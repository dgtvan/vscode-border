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

  /**
   * Sends plain text, split across as many messages as it takes, escaping each
   * part. Use this for anything whose length isn't known in advance -- a turn's
   * reply, a prompt, a pasted log. Parts are numbered when there is more than
   * one, so a long answer doesn't read as several unrelated messages.
   *
   * Sent in order and awaited one at a time: Telegram would otherwise be free
   * to deliver part 3 before part 1.
   */
  async sendPlain(chatId, text, { threadId, prefix } = {}) {
    const parts = splitForTelegram(String(text));
    const results = [];
    for (let i = 0; i < parts.length; i++) {
      const header = parts.length > 1 ? '<i>' + (i + 1) + '/' + parts.length + '</i>\n' : '';
      const lead = i === 0 && prefix ? prefix : '';
      results.push(await this.send(chatId, header + lead + esc(parts[i]), { threadId }));
    }
    return results;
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

// Telegram refuses a sendMessage body over 4096 characters, and a long turn's
// reply or a pasted stack trace goes past that easily. Leave room under the
// limit: escaping expands (& becomes &amp;), a part header may be added, and
// being refused outright is far worse than one extra message.
const MAX_MESSAGE_CHARS = 3600;

/**
 * Splits plain text into chunks whose *escaped* length fits a Telegram message.
 *
 * Splitting happens on the plain text rather than the escaped text on purpose:
 * cutting escaped text could land inside an entity like `&amp;` and Telegram
 * would reject the part. Prefers paragraph breaks, then line breaks, and only
 * cuts mid-line when a single line is itself too long.
 */
function splitForTelegram(text, limit = MAX_MESSAGE_CHARS) {
  const parts = [];
  let current = '';

  const escapedLength = (s) => esc(s).length;
  const flush = () => {
    if (current.length) parts.push(current);
    current = '';
  };
  const pushPiece = (piece, separator) => {
    const candidate = current ? current + separator + piece : piece;
    if (escapedLength(candidate) <= limit) {
      current = candidate;
      return true;
    }
    return false;
  };

  // A line too long to ever fit, cut to the escaped budget a character at a time.
  const hardSplit = (line) => {
    let buffer = '';
    for (const ch of line) {
      if (escapedLength(buffer + ch) > limit) {
        parts.push(buffer);
        buffer = ch;
      } else {
        buffer += ch;
      }
    }
    return buffer;
  };

  for (const paragraph of String(text).split('\n\n')) {
    if (pushPiece(paragraph, '\n\n')) continue;
    flush();
    if (escapedLength(paragraph) <= limit) {
      current = paragraph;
      continue;
    }
    for (const line of paragraph.split('\n')) {
      if (pushPiece(line, '\n')) continue;
      flush();
      if (escapedLength(line) <= limit) {
        current = line;
      } else {
        current = hardSplit(line);
      }
    }
  }
  flush();
  return parts.length ? parts : [''];
}

/** Telegram sends HTML; escape anything that came from a tool input or a path. */
function esc(s) {
  return String(s === undefined || s === null ? '' : s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;');
}

module.exports = { Telegram, esc, splitForTelegram, MAX_MESSAGE_CHARS };
