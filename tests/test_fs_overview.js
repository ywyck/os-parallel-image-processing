const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const api = require('../web/fs-overview.js');
const sample = name => JSON.parse(fs.readFileSync('docs/mock/fs-' + name + '.json', 'utf8'));
const flush = async () => { for (let i = 0; i < 6; i++) await new Promise(resolve => setImmediate(resolve)); };
function fixture() {
  let generation = '18446744073709551614', handler;
  const calls = [], timers = new Map(); let timerId = 0;
  function data(path) {
    if (path === '/api/fs/overview') return { ...sample('overview'), mount_generation: generation };
    const u = new URL(path, 'http://localhost'), kind = u.pathname.endsWith('inodes') ? 'inode' : 'block';
    const start = Number(u.searchParams.get('start')), count = Number(u.searchParams.get('count'));
    const used = kind === 'block' ? 36 : 2;
    const allocated = Math.max(0, Math.min(start + count, used) - start);
    const d = { schema_version: 1, mount_generation: generation, kind, mode: u.searchParams.get('mode'),
      start, count, allocated_count: allocated, free_count: count - allocated };
    if (d.mode === 'detail') d.states = Array.from({ length: count }, (_, i) => start + i < used ? 1 : 0);
    else d.buckets = [{ start, count, allocated_count: allocated, free_count: count - allocated }];
    return d;
  }
  const controller = api.create({ token: 'admin-test', onChange() {},
    schedule(fn) { const id = ++timerId; timers.set(id, fn); return id; }, cancel(id) { timers.delete(id); },
    async fetch(path, opts) {
      calls.push({ path, opts });
      if (handler) { const r = await handler(path, opts); if (r) return r; }
      return { ok: true, json: async () => data(path) };
    }
  });
  return { controller, calls, timers, data, set handler(fn) { handler = fn; }, set generation(v) { generation = v; } };
}

test('提供的四份 Mock 符合 Schema 1；整盘和数据区容量严格分开', () => {
  const o = api.overview(sample('overview'));
  assert.equal(o.disk_bytes - o.data_bytes, 35 * 4096);
  assert.equal(o.used_data_blocks, 1); assert.equal(o.data_utilization, 1 / 16349);
  assert.equal(o.allocated_inodes, 2);
  for (const [name, kind] of [['blocks-aggregate', 'block'], ['blocks-detail', 'block'], ['inodes', 'inode']]) {
    const d = sample(name); assert.equal(api.allocation(d, kind, d), d);
  }
  assert.throws(() => api.overview({ ...o, used_data_bytes: 36 * 4096 }));
  assert.throws(() => api.overview({ ...o, mount_generation: 1 }));
});

test('Bearer 请求、超大 generation 保持字符串、选择区间上限和逐块/继续聚合', async () => {
  const f = fixture(), c = f.controller; c.activate(true); await flush();
  assert.equal(c.state.overview.mount_generation, '18446744073709551614');
  assert.ok(f.calls.every(r => r.opts.headers.Authorization === 'Bearer admin-test'));
  assert.ok(f.calls.slice(1).every(r => r.path.includes('generation=18446744073709551614')));
  await c.select('block', 32, 8);
  assert.deepEqual(c.state.blockDetail.states, [1, 1, 1, 1, 0, 0, 0, 0]);
  await c.select('block', 0, 8192); assert.equal(c.state.blockDetail.mode, 'aggregate');
  assert.match(f.calls.at(-1).path, /buckets=256/);
  await c.select('inode', 0, 8); assert.deepEqual(c.state.inodeDetail.states, [1, 1, 0, 0, 0, 0, 0, 0]);
  const count = f.calls.length;
  await c.select('block', 16383, 2); await c.select('inode', -1, 1);
  assert.equal(f.calls.length, count);
  assert.throws(() => api.range(0, 1048577, 2000000));
  c.activate(false); assert.equal(f.timers.size, 0);
});

test('401/403 清除快照并停止轮询；404/503 不以 Mock 代替实时数据', async () => {
  for (const status of [401, 403, 404, 503]) {
    const f = fixture(); f.handler = async () => ({ ok: false, status });
    f.controller.activate(true); await flush();
    assert.equal(f.controller.state.overview, null);
    assert.match(f.controller.state.error, new RegExp(status));
    assert.ok(f.calls.every(r => r.path.startsWith('/api/fs/')));
    if (status === 401 || status === 403) assert.equal(f.timers.size, 0);
    f.controller.activate(false);
  }
});

test('409 清除所有旧图，重新加载后绑定新 generation', async () => {
  const f = fixture(), c = f.controller; c.activate(true); await flush();
  await c.select('block', 32, 8); assert.ok(c.state.blockDetail);
  f.handler = async path => path.includes('mode=detail') ? { ok: false, status: 409 } : null;
  await c.select('inode', 0, 8);
  assert.equal(c.state.overview, null); assert.equal(c.state.blocks, null);
  assert.equal(c.state.blockDetail, null); assert.equal(c.state.inodes, null);
  assert.match(c.state.error, /旧快照已清除/);
  f.handler = null; f.generation = '18446744073709551615';
  await c.refresh(); assert.equal(c.state.overview.mount_generation, '18446744073709551615');
  c.activate(false);
});

test('overview 代次变化时丢弃区间；分配响应代次变化也触发全量重载', async () => {
  const f = fixture(), c = f.controller; c.activate(true); await flush();
  await c.select('block', 32, 8); f.generation = '2';
  await c.refresh(); assert.equal(c.state.blockDetail, null);
  assert.equal(c.state.blocks.mount_generation, '2');
  f.handler = async path => path.includes('mode=detail') ? { ok: true, json: async () => ({ ...f.data(path), mount_generation: '3' }) } : null;
  await c.select('block', 0, 1); assert.equal(c.state.overview, null);
  c.activate(false);
});

test('快速换区间不接纳旧响应；隐藏后丢弃在途响应、取消定时任务', async () => {
  const f = fixture(), c = f.controller; c.activate(true); await flush();
  const pending = [];
  f.handler = (path, opts) => path.includes('mode=detail') ? new Promise(resolve => pending.push({ path, opts, resolve })) : null;
  const first = c.select('block', 0, 8), second = c.select('block', 32, 8);
  assert.equal(pending[0].opts.signal.aborted, true);
  pending[1].resolve({ ok: true, json: async () => f.data(pending[1].path) }); await second;
  pending[0].resolve({ ok: true, json: async () => f.data(pending[0].path) }); await first;
  assert.equal(c.state.blockDetail.start, 32);
  const third = c.select('block', 64, 8); c.activate(false);
  pending[2].resolve({ ok: true, json: async () => f.data(pending[2].path) }); await third;
  assert.equal(c.state.blockDetail, null); assert.equal(f.timers.size, 0);
});

test('位图比例使用实际桶长，末桶及逐项图不会显示文件所有权', () => {
  const map = sample('blocks-aggregate');
  assert.match(api.mapHTML(map, 'block'), /已分配 36\/4096/);
  const d = sample('blocks-detail');
  assert.match(api.mapHTML(d, 'block'), /物理块 32/);
  assert.doesNotMatch(api.mapHTML(d, 'block'), /文件所有权|owner|\/jobs\//);
});

test('慢轮询不重叠，旧响应清除后不会写回；错误 Schema 和空洞桶被拒绝', async () => {
  const f = fixture(), c = f.controller;
  let resolveOverview;
  f.handler = () => new Promise(resolve => { resolveOverview = resolve; });
  c.activate(true); c.refresh(); c.refresh();
  assert.equal(f.calls.length, 1);
  c.activate(false);
  resolveOverview({ ok: true, json: async () => f.data('/api/fs/overview') }); await flush();
  assert.equal(c.state.overview, null); assert.equal(f.timers.size, 0);
  const d = sample('blocks-aggregate'); d.buckets[1].start++;
  assert.throws(() => api.allocation(d, 'block', d));
  assert.throws(() => api.overview({ ...sample('overview'), schema_version: 2 }));
  assert.throws(() => api.overview({ ...sample('overview'), mount_generation: '18446744073709551616' }));
});
