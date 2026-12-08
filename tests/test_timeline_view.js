const { test } = require('node:test');
const assert = require('node:assert/strict');
const { model, key } = require('../web/timeline-view.js');
const attempt = (extra = {}) => ({ job_id: 1, tile_idx: 0, attempt: 1, slot: 0, pid: 100,
  dispatch_ms: 2000, end_ms: 4000, status: 'ok', priority: 0, ...extra });
const snapshot = (attempts, workers = []) => ({ since_ms: 1000, now_ms: 11000, attempts, workers });

test('执行区间按真实毫秒比例定位，多个 PID 同时运行保留重叠', () => {
  const m = model(snapshot([attempt(), attempt({ pid: 101, slot: 1, dispatch_ms: 3000, end_ms: 6000 })]));
  assert.equal(m.rows.length, 2);
  assert.equal(m.rows[0].bars[0].left, 10);
  assert.equal(m.rows[0].bars[0].width, 20);
  assert.equal(m.rows[1].bars[0].left, 20);
  assert.equal(m.rows[1].bars[0].width, 30);
});

test('长任务裁切到时间窗边界，运行中只延伸至服务端快照时间', () => {
  const bar = model(snapshot([attempt({ dispatch_ms: 500, end_ms: 0, status: 'running' })])).rows[0].bars[0];
  assert.equal(bar.left, 0); assert.equal(bar.width, 100);
  assert.equal(bar.elapsed, 10500); assert.equal(bar.clipped, true); assert.equal(bar.running, true);
});

test('同槽位的新旧 PID 独立成行，零号图块和不同 attempt 可区分', () => {
  const first = attempt({ end_ms: 3500, status: 'worker_exit' });
  const second = attempt({ pid: 120, attempt: 2, dispatch_ms: 3800, end_ms: 6000 });
  const m = model(snapshot([second, first], [{ slot: 0, pid: 120, state: 'idle' }]));
  assert.equal(m.rows.length, 2); assert.equal(m.rows[0].bars[0].failed, true);
  assert.equal(m.rows[1].bars[0].retry, true);
  assert.deepEqual(m.attempts.map(key), ['1:0:1', '1:0:2']);
  assert.equal(m.rows[1].current, 'idle');
});

test('同一 PID 执行多个作业，正常/高优先级信息均保留', () => {
  const m = model(snapshot([attempt(), attempt({ job_id: 2, tile_idx: 3, priority: 1, dispatch_ms: 4200, end_ms: 7000 })]));
  assert.equal(m.rows.length, 1); assert.equal(m.rows[0].bars.length, 2);
  assert.equal(m.rows[0].bars[1].record.priority, 1);
});

test('零毫秒记录保留为瞬时事件，窗外及错误时间不渲染', () => {
  const m = model(snapshot([attempt({ dispatch_ms: 4000, end_ms: 4000 }),
    attempt({ dispatch_ms: 100, end_ms: 200 }), attempt({ dispatch_ms: 5000, end_ms: 3000 })]));
  assert.equal(m.attempts.length, 1); assert.equal(m.rows[0].bars[0].width, 0);
  assert.throws(() => model({ since_ms: 100, now_ms: 100 }));
});

test('自适应视图锚定历史记录范围，不将空闲后的当前时间当作执行时长', () => {
  const m = model({ since_ms: 1000, range_end_ms: 5000, now_ms: 999999, attempts: [attempt()], workers: [] });
  assert.equal(m.rows[0].bars[0].left, 25);
  assert.equal(m.rows[0].bars[0].width, 50);
  assert.equal(m.rows[0].bars[0].elapsed, 2000);
  assert.equal(m.until, 5000);
});
