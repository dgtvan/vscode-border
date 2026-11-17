const { esc } = require('./telegram');

const VERDICT_PREFIX = 'v';
const ANSWER_PREFIX = 'a';

/** Shortens a tool input for a chat message without hiding what matters. */
function describeToolInput(toolName, input) {
  if (!input || typeof input !== 'object') return '';
  if (typeof input.command === 'string') return input.command;
  if (typeof input.file_path === 'string') return input.file_path;
  if (typeof input.pattern === 'string') return input.pattern;
  const json = JSON.stringify(input);
  return json.length > 900 ? `${json.slice(0, 900)}...` : json;
}

function isQuestion(toolName) {
  return toolName === 'AskUserQuestion';
}

/**
 * Renders a pending permission request as a Telegram message plus buttons.
 *
 * Callback data carries the prompt id, which Claude Code generates per request
 * (`prompt_id` in the hook payload). Binding the verdict to that id is what
 * stops a stale "yes" tapped minutes later from approving a different prompt.
 */
function renderPrompt(pending) {
  const { payload, id } = pending;
  const tool = payload.tool_name || 'tool';
  const folder = (payload.cwd || '').split(/[\/]/).filter(Boolean).pop() || '?';

  if (isQuestion(tool)) {
    const questions = (payload.tool_input && payload.tool_input.questions) || [];
    const q = questions[0] || {};
    const lines = [
      `<b>Question</b> &middot; ${esc(folder)}`,
      '',
      esc(q.question || '(no question text)'),
    ];
    if (questions.length > 1) {
      lines.push('', `<i>${questions.length} questions; answering the first one here.</i>`);
    }
    const keyboard = (q.options || []).map((opt, optIdx) => [
      {
        text: String(opt.label || `Option ${optIdx + 1}`).slice(0, 64),
        callback_data: `${ANSWER_PREFIX}:${id}:0:${optIdx}`,
      },
    ]);
    const described = (q.options || [])
      .map((opt) => `&bull; <b>${esc(opt.label)}</b>${opt.description ? ` &mdash; ${esc(opt.description)}` : ''}`)
      .join('\n');
    if (described) lines.push('', described);
    return { text: lines.join('\n'), keyboard };
  }

  const text = [
    `<b>Approve ${esc(tool)}?</b> &middot; ${esc(folder)}`,
    '',
    `<pre>${esc(describeToolInput(tool, payload.tool_input))}</pre>`,
  ].join('\n');
  const keyboard = [
    [
      { text: 'Allow', callback_data: `${VERDICT_PREFIX}:${id}:allow` },
      { text: 'Deny', callback_data: `${VERDICT_PREFIX}:${id}:deny` },
    ],
  ];
  return { text, keyboard };
}

/** The hook's stdout for an allow, optionally rewriting the tool input. */
function allowOutput(updatedInput) {
  const decision = { behavior: 'allow' };
  if (updatedInput) decision.updatedInput = updatedInput;
  return { hookSpecificOutput: { hookEventName: 'PermissionRequest', decision } };
}

function denyOutput(message) {
  return {
    hookSpecificOutput: {
      hookEventName: 'PermissionRequest',
      decision: { behavior: 'deny', message: message || 'Denied from Telegram.' },
    },
  };
}

/**
 * Answering an AskUserQuestion means allowing the call with the original
 * questions echoed back and an `answers` map of question text -> chosen label.
 */
function answerOutput(toolInput, questionIndex, optionIndex) {
  const questions = (toolInput && toolInput.questions) || [];
  const q = questions[questionIndex];
  if (!q) return undefined;
  const option = (q.options || [])[optionIndex];
  if (!option) return undefined;
  return {
    output: allowOutput({ ...toolInput, answers: { [q.question]: option.label } }),
    label: option.label,
  };
}

module.exports = {
  VERDICT_PREFIX,
  ANSWER_PREFIX,
  renderPrompt,
  allowOutput,
  denyOutput,
  answerOutput,
  isQuestion,
  describeToolInput,
};
