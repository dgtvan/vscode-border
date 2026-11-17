/**
 * Read-only check that the Telegram side of config.json is usable, before any
 * hook starts relying on it. Sends no messages and creates no topics.
 *
 * Run with: node preflight.js
 */
const configModule = require('./src/config');
const { Telegram } = require('./src/telegram');

function line(ok, label, detail) {
  console.log((ok ? '  ok  ' : 'FAIL  ') + label + (detail ? ' - ' + detail : ''));
  if (!ok) process.exitCode = 1;
}

async function main() {
  let cfg;
  try {
    cfg = configModule.load();
  } catch (err) {
    line(false, 'config.json', err.message);
    return;
  }
  line(true, 'config.json', 'loaded, ' + cfg.allowedUserIds.length + ' allowed sender(s)');

  const tg = new Telegram(cfg.botToken, () => {});

  let me;
  try {
    me = await tg.call('getMe', {});
  } catch (err) {
    line(false, 'bot token', err.message);
    return;
  }
  line(true, 'bot token', 'authenticated as @' + me.username);

  let chat;
  try {
    chat = await tg.call('getChat', { chat_id: cfg.chatId });
  } catch (err) {
    line(false, 'chat', err.message + ' (is the bot a member of that group?)');
    return;
  }
  line(true, 'chat', 'reachable, type ' + chat.type);

  // Without Topics on, createForumTopic fails and every session would share
  // one stream, so this is worth catching before the first session starts.
  line(
    chat.is_forum === true,
    'topics enabled',
    chat.is_forum === true ? 'this chat is a forum' : 'turn on Topics in the group settings'
  );

  let member;
  try {
    member = await tg.call('getChatMember', { chat_id: cfg.chatId, user_id: me.id });
  } catch (err) {
    line(false, 'bot rights', err.message);
    return;
  }
  const isAdmin = member.status === 'administrator' || member.status === 'creator';
  line(isAdmin, 'bot is admin', isAdmin ? member.status : 'status is ' + member.status);
  if (isAdmin) {
    line(
      member.can_manage_topics !== false,
      'bot can manage topics',
      member.can_manage_topics === false ? 'grant "Manage topics" to the bot' : 'granted'
    );
  }

  // The allowlist is the only thing standing between a stranger's message and a
  // tool approval, so confirm each id is a real account the bot can see.
  for (const id of cfg.allowedUserIds) {
    try {
      const m = await tg.call('getChatMember', { chat_id: cfg.chatId, user_id: id });
      const name = m.user && (m.user.username ? '@' + m.user.username : m.user.first_name);
      line(true, 'allowed sender ' + id, (name || 'member') + ', status ' + m.status);
    } catch (err) {
      line(false, 'allowed sender ' + id, err.message + ' (not a member of that group?)');
    }
  }
}

main().catch((err) => {
  line(false, 'preflight', err.message);
});
