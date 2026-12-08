const { test } = require('node:test');
const assert = require('node:assert/strict');
const view = require('../web/queue-view.js');
test('隐藏的队首不会把我的首项误标为下一派发对象', () => {
  const html = view.html({ policy: 'priority', paused: true, queue: { next_hidden: true,
    items: [{ job_id: 1, tile_idx: 0, priority: 0, enqueue_seq: 9, next: false }] } }, false);
  assert.match(html, /其他用户的任务/); assert.match(html, /仅列出我的/);
  assert.match(html, /T0/); assert.doesNotMatch(html, /queue-first/);
  assert.match(html, /非抢占/); assert.match(html, /调度已暂停/);
});
test('策略解释区分 FIFO、非抢占和抢占', () => {
  assert.match(view.explanation({ policy: 'fifo' }), /忽略优先级/);
  assert.match(view.explanation({ policy: 'priority' }), /正在执行的图块继续运行/);
  assert.match(view.explanation({ policy: 'preempt' }), /可抢占普通图块/);
});
