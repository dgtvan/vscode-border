/**
 * Checks for the parts of the bridge that can be verified without Telegram:
 * the decision shapes Claude Code expects, the transcript reader, and the
 * callback-data binding that stops a stale button from deciding a live prompt.
 *
 * Run with: node test/check.js
 */
const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');

const prompts = require('../src/prompts');
const { readNewAssistantText } = require('../src/transcript');
const { esc, splitForTelegram, MAX_MESSAGE_CHARS } = require('../src/telegram');
const { State } = require('../src/state');
const { readablePrompt } = require('../src/format');


let passed = 0;
function test(name, fn) {
  try {
    fn();
    passed += 1;
    console.log('  ok  ' + name);
  } catch (err) {
    console.log('FAIL  ' + name + '\n      ' + err.message);
    process.exitCode = 1;
  }
}

/* The shapes below are the ones Claude Code documents for a PermissionRequest
 * hook. They are asserted literally because a wrong key here does not fail
 * loudly -- it silently leaves the prompt undecided. */

test('allow output matches the documented PermissionRequest shape', () => {
  assert.deepStrictEqual(prompts.allowOutput(), {
    hookSpecificOutput: { hookEventName: 'PermissionRequest', decision: { behavior: 'allow' } },
  });
});

test('deny output carries behavior and message', () => {
  assert.deepStrictEqual(prompts.denyOutput('nope'), {
    hookSpecificOutput: {
      hookEventName: 'PermissionRequest',
      decision: { behavior: 'deny', message: 'nope' },
    },
  });
});

const askInput = {
  questions: [
    {
      question: 'Which framework?',
      header: 'Framework',
      multiSelect: false,
      options: [
        { label: 'React', description: 'Component library' },
        { label: 'Vue', description: 'Progressive framework' },
      ],
    },
  ],
};

test('answering AskUserQuestion echoes questions and adds an answers map', () => {
  const answered = prompts.answerOutput(askInput, 0, 1);
  assert.strictEqual(answered.label, 'Vue');
  const decision = answered.output.hookSpecificOutput.decision;
  assert.strictEqual(decision.behavior, 'allow');
  assert.deepStrictEqual(decision.updatedInput.questions, askInput.questions);
  assert.deepStrictEqual(decision.updatedInput.answers, { 'Which framework?': 'Vue' });
});

test('answering an option that no longer exists yields nothing rather than a wrong answer', () => {
  assert.strictEqual(prompts.answerOutput(askInput, 0, 9), undefined);
  assert.strictEqual(prompts.answerOutput(askInput, 3, 0), undefined);
  assert.strictEqual(prompts.answerOutput(undefined, 0, 0), undefined);
});

test('a question renders one button per option, bound to the prompt id', () => {
  const rendered = prompts.renderPrompt({
    id: 'p-1',
    payload: { tool_name: 'AskUserQuestion', cwd: 'D:\\Work\\example-service', tool_input: askInput },
  });
  assert.deepStrictEqual(
    rendered.keyboard.map((row) => row[0].callback_data),
    ['a:p-1:0:0', 'a:p-1:0:1']
  );
  assert.ok(rendered.text.includes('Which framework?'));
  assert.ok(rendered.text.includes('example-service'));
});

test('a tool approval renders allow and deny bound to the prompt id', () => {
  const rendered = prompts.renderPrompt({
    id: 'p-2',
    payload: { tool_name: 'Bash', cwd: 'D:\\Work\\example-service', tool_input: { command: 'git status' } },
  });
  assert.deepStrictEqual(
    rendered.keyboard[0].map((b) => b.callback_data),
    ['v:p-2:allow', 'v:p-2:deny']
  );
  assert.ok(rendered.text.includes('git status'));
});

test('tool input from the session is escaped, not interpreted as HTML', () => {
  const rendered = prompts.renderPrompt({
    id: 'p-3',
    payload: { tool_name: 'Bash', cwd: 'C:\\x', tool_input: { command: 'echo "<b>&</b>"' } },
  });
  assert.ok(!rendered.text.includes('<b>&</b>'));
  assert.ok(rendered.text.includes('&lt;b&gt;&amp;&lt;/b&gt;'));
});

/* The transcript reader is the only source of Claude's own prose, since
 * notification hooks carry events rather than what Claude said. */

/* Telegram refuses a message over 4096 characters outright, so a reply that
 * splits wrongly is not a cosmetic problem -- it is a reply that never arrives. */

test('short text stays a single message', () => {
  assert.deepStrictEqual(splitForTelegram('hello'), ['hello']);
});

test('a long reply splits into parts that each fit, and loses nothing', () => {
  const lines = [];
  for (let i = 0; i < 400; i++) lines.push('line ' + i + ' with & < > characters that escape');
  const text = lines.join('\n');
  const parts = splitForTelegram(text);
  assert.ok(parts.length > 1, 'should have split');
  for (const part of parts) assert.ok(esc(part).length <= MAX_MESSAGE_CHARS, 'part over the limit');
  assert.strictEqual(parts.join('\n'), text, 'rejoining the parts should give back the input');
});

test('the limit is measured on the escaped text, not the plain text', () => {
  // Every character expands fivefold, so a plain-length check would let a part
  // through at roughly five times Telegram's limit.
  const parts = splitForTelegram('&'.repeat(4000));
  for (const part of parts) assert.ok(esc(part).length <= MAX_MESSAGE_CHARS);
  assert.strictEqual(parts.join(''), '&'.repeat(4000));
});

test('a single unbroken line longer than the limit is still split', () => {
  const parts = splitForTelegram('x'.repeat(MAX_MESSAGE_CHARS * 2 + 7));
  assert.ok(parts.length >= 2);
  for (const part of parts) assert.ok(esc(part).length <= MAX_MESSAGE_CHARS);
  assert.strictEqual(parts.join('').length, MAX_MESSAGE_CHARS * 2 + 7);
});

test('paragraph breaks are preferred as split points', () => {
  const paragraph = 'y'.repeat(MAX_MESSAGE_CHARS - 100);
  const parts = splitForTelegram(paragraph + '\n\n' + paragraph);
  assert.strictEqual(parts.length, 2);
  assert.strictEqual(parts[0], paragraph);
  assert.strictEqual(parts[1], paragraph);
});

test('empty text yields one empty part rather than nothing to send', () => {
  assert.deepStrictEqual(splitForTelegram(''), ['']);
});

/* The bridge is a supervised child process, restarted whenever it dies or its
 * code is redeployed. A queue that does not survive that loses a message the
 * user was already told had been queued, with no trace. */

test('a queued message survives a bridge restart, with its clock', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'back-seat-queue-'));
  try {
    const first = new State(dir, () => {});
    first.enqueue('sess-1', 'hello from telegram');

    const onDisk = JSON.parse(fs.readFileSync(path.join(dir, 'state.json'), 'utf8'));
    assert.deepStrictEqual(onDisk.queues['sess-1'], ['hello from telegram']);
    // Persisting the queue without its clock would leave a restored message
    // reading as "waited 0ms" forever, so the courier sweep would never take it.
    assert.ok(onDisk.queuedSince['sess-1'], 'the queue clock should be persisted too');

    const restarted = new State(dir, () => {});
    assert.deepStrictEqual(restarted.queues['sess-1'], ['hello from telegram']);
    assert.ok(restarted.queuedSince['sess-1'], 'the clock should come back');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a persisted queue with no clock is given one rather than waiting forever', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'back-seat-queue-'));
  try {
    fs.writeFileSync(
      path.join(dir, 'state.json'),
      JSON.stringify({ sessions: {}, topics: {}, queues: { 'sess-2': ['stuck'] }, queuedSince: {} })
    );
    const state = new State(dir, () => {});
    assert.ok(state.queuedSince['sess-2'], 'should backfill the clock on load');
    assert.deepStrictEqual(state.drain('sess-2'), ['stuck']);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a couriered message is not mirrored back as a prompt', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'back-seat-echo-'));
  try {
    const state = new State(dir, () => {});
    state.upsertSession('sess-4', { cwd: 'D:\\Work\\example-service' });
    state.noteCouriered('sess-4', 'Test again');
    // What the session actually receives: the text wrapped in Claude Code's own
    // peer-message boilerplate, which fires UserPromptSubmit.
    const asDelivered =
      'Another Claude session sent a message:\n<cross-session-message from="uds:...">\n' +
      'Test again\n</cross-session-message>\nThis came from another Claude session...';
    assert.strictEqual(state.isCourieredEcho('sess-4', asDelivered), true);
    assert.strictEqual(state.isCourieredEcho('sess-4', 'please run the tests'), false);
    assert.strictEqual(state.isCourieredEcho('other', asDelivered), false);
    assert.strictEqual(state.isCourieredEcho('sess-4', asDelivered, -1), false, 'should expire');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a peer message mirrors as readable text, not raw markup', () => {
  // A turn started by another session gets a prompt that is a whole
  // <cross-session-message> block; mirroring it verbatim fills the topic with
  // socket paths and attributes around the few words that matter.
  const raw =
    '<cross-session-message from="uds:\\\\.\\pipe\\LOCAL\\cc-msg-453e" from-name="temp-41" ' +
    'from-mode="prompting">\nDoes it work now\n</cross-session-message>';
  assert.strictEqual(readablePrompt(raw), 'Message from temp-41: Does it work now');
  assert.strictEqual(readablePrompt('run the tests please'), 'run the tests please');
  assert.strictEqual(
    readablePrompt('<cross-session-message from="x">\nhi\n</cross-session-message>'),
    'Message from another session: hi'
  );
});

test('a failed delivery puts the message back at the front of the queue', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'back-seat-queue-'));
  try {
    const state = new State(dir, () => {});
    state.enqueue('sess-3', 'first');
    const taken = state.drain('sess-3');
    assert.deepStrictEqual(state.sessionsWithQueue(), []);
    state.enqueue('sess-3', 'arrived while delivering');
    state.requeue('sess-3', taken);
    assert.deepStrictEqual(state.queues['sess-3'], ['first', 'arrived while delivering']);
    assert.ok(state.queuedForMs('sess-3') >= 0);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'back-seat-test-'));
const transcript = path.join(tmp, 't.jsonl');

function line(obj) {
  return JSON.stringify(obj) + '\n';
}

test('transcript reader returns only assistant text and advances the offset', () => {
  fs.writeFileSync(
    transcript,
    line({ type: 'user', message: { content: 'hello' } }) +
      line({ type: 'assistant', message: { content: [{ type: 'text', text: 'First answer.' }] } }) +
      line({ type: 'assistant', message: { content: [{ type: 'tool_use', name: 'Bash' }] } })
  );
  const first = readNewAssistantText(transcript, 0);
  assert.strictEqual(first.text, 'First answer.');
  assert.ok(first.offset > 0);

  const second = readNewAssistantText(transcript, first.offset);
  assert.strictEqual(second.text, '');
  assert.strictEqual(second.offset, first.offset);

  fs.appendFileSync(
    transcript,
    line({ type: 'assistant', message: { content: [{ type: 'text', text: 'Second answer.' }] } })
  );
  const third = readNewAssistantText(transcript, second.offset);
  assert.strictEqual(third.text, 'Second answer.');
});

test('a partial last line is not reported until it is complete', () => {
  const partial = path.join(tmp, 'partial.jsonl');
  fs.writeFileSync(partial, '{"type":"assistant","message":{"content":[{"type":"text","text":"half');
  const read = readNewAssistantText(partial, 0);
  assert.strictEqual(read.text, '');
  assert.strictEqual(read.offset, 0);
});

test('a transcript that shrank is re-read from the start instead of mid-line', () => {
  const rotated = path.join(tmp, 'rotated.jsonl');
  fs.writeFileSync(
    rotated,
    line({ type: 'assistant', message: { content: [{ type: 'text', text: 'after rotation' }] } })
  );
  const read = readNewAssistantText(rotated, 999999);
  assert.strictEqual(read.text, 'after rotation');
});

test('a missing transcript is not an error', () => {
  const read = readNewAssistantText(path.join(tmp, 'nope.jsonl'), 0);
  assert.deepStrictEqual(read, { text: '', offset: 0 });
});

fs.rmSync(tmp, { recursive: true, force: true });
console.log('\n' + passed + ' check(s) passed' + (process.exitCode ? ', with failures above' : ''));
