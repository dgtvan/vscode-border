/** Turning what a hook hands the bridge into something worth reading in Telegram. */

/**
 * A prompt as it should read in a topic.
 *
 * A turn started by a message from another session gets a prompt that is a raw
 * `<cross-session-message>` block -- a socket path, the sender's name and the
 * mode, wrapped around the few words that actually matter. Mirroring that
 * verbatim fills the topic with markup. Everything else passes through
 * untouched.
 */
function readablePrompt(prompt) {
  const match = /<cross-session-message\b([^>]*)>([\s\S]*?)<\/cross-session-message>/.exec(prompt);
  if (!match) return prompt;
  const name = /from-name="([^"]*)"/.exec(match[1]);
  const body = match[2].trim();
  return (name ? 'Message from ' + name[1] + ': ' : 'Message from another session: ') + body;
}

module.exports = { readablePrompt };
