const fs = require('fs');

/**
 * Reads the assistant's prose out of a session transcript.
 *
 * Notification hooks carry events, not Claude's answer, so the only way to put
 * what Claude actually said into Telegram is to read the transcript jsonl the
 * hook payload points at. Each session's byte offset is remembered so a Stop
 * only reports what is new.
 */
function readNewAssistantText(transcriptPath, fromOffset) {
  const out = { text: '', offset: fromOffset || 0 };
  let stat;
  try {
    stat = fs.statSync(transcriptPath);
  } catch {
    return out;
  }
  // A transcript that shrank was rotated or replaced; start over rather than
  // reading from a stale offset into the middle of a line.
  if (stat.size < out.offset) out.offset = 0;
  if (stat.size === out.offset) return out;

  let chunk;
  const fd = fs.openSync(transcriptPath, 'r');
  try {
    const length = stat.size - out.offset;
    const buf = Buffer.alloc(length);
    fs.readSync(fd, buf, 0, length, out.offset);
    chunk = buf.toString('utf8');
  } finally {
    fs.closeSync(fd);
  }

  const lastNewline = chunk.lastIndexOf('\n');
  if (lastNewline === -1) return out; // no complete line yet
  const complete = chunk.slice(0, lastNewline);
  out.offset += Buffer.byteLength(complete, 'utf8') + 1;

  const parts = [];
  for (const line of complete.split('\n')) {
    if (!line.trim()) continue;
    let entry;
    try {
      entry = JSON.parse(line);
    } catch {
      continue;
    }
    if (entry.type !== 'assistant') continue;
    const content = entry.message && entry.message.content;
    if (!Array.isArray(content)) continue;
    for (const block of content) {
      if (block && block.type === 'text' && block.text && block.text.trim()) parts.push(block.text.trim());
    }
  }
  out.text = parts.join('\n\n');
  return out;
}

module.exports = { readNewAssistantText };
