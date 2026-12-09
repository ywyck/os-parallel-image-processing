/* node --test tests/test_tile_view.js：无需 Linux 服务端的图块协议回归测试。 */
const { test } = require('node:test');
const assert = require('node:assert/strict');
const { decodeTile, createTileLoader } = require('../web/tile-view.js');
const flush = () => new Promise(resolve => setImmediate(resolve));
const tile = idx => ({ idx, attempt: 1, crc: idx, w: 1, h: 1, state: 'done', committed: 1 });
const response = (bytes = [15], w = 1, h = 1, ch = 1) => ({
  ok: true, headers: new Map([['X-Tile-W', String(w)], ['X-Tile-H', String(h)], ['X-Tile-Channels', String(ch)]]),
  arrayBuffer: async () => Uint8Array.from(bytes).buffer
});

test('灰度与 RGB 原始字节转换为不透明 RGBA，拒绝残缺数据', () => {
  assert.deepEqual([...decodeTile(Uint8Array.from([0, 255]), 2, 1, 1)], [0, 0, 0, 255, 255, 255, 255, 255]);
  assert.deepEqual([...decodeTile(Uint8Array.from([4, 20, 250]), 1, 1, 3)], [4, 20, 250, 255]);
  assert.throws(() => decodeTile(Uint8Array.from([1, 2]), 1, 1, 3));
  assert.throws(() => decodeTile(new Uint8Array(4), 1, 1, 4));
});

test('只请求已提交图块，缓存命中不重复读取；失败可在下次轮询重试', async () => {
  let calls = 0, completed = 0;
  const loader = createTileLoader(async () => {
    calls++;
    if (calls === 1) return { ok: false, status: 404 };
    return response();
  }, () => completed++);
  const tiles = [tile(0), { ...tile(1), committed: 0 }, { ...tile(2), state: 'running' }];
  loader.update(12, tiles); await flush();
  assert.equal(calls, 1); assert.equal(completed, 0);
  loader.update(12, tiles); await flush();
  assert.equal(calls, 2); assert.equal(completed, 1);
  loader.update(12, tiles); await flush();
  assert.equal(calls, 2);
  assert.deepEqual([...loader.get(tiles[0]).rgba], [15, 15, 15, 255]);
});

test('并发最多四个，切换作业后即使旧请求晚到也不接纳', async () => {
  const pending = [], accepted = [];
  const loader = createTileLoader((url, opts) => new Promise(resolve => pending.push({ url, opts, resolve })),
    t => accepted.push(t.idx));
  loader.update(12, Array.from({ length: 10 }, (_, i) => tile(i)));
  await flush(); assert.equal(pending.length, 4);
  loader.reset(); assert.ok(pending.every(p => p.opts.signal.aborted));
  loader.update(13, [tile(20)]);
  await flush(); assert.equal(pending.length, 5, 'new job does not wait for four obsolete requests');
  pending.slice(0, 4).forEach(p => p.resolve(response()));
  await flush(); assert.deepEqual(accepted, []); assert.equal(pending.length, 5);
  assert.match(pending[4].url, /job=13&idx=20/);
  pending[4].resolve(response()); await flush();
  assert.deepEqual(accepted, [20]);
  assert.equal(loader.get(tile(0)), undefined);
});

test('拒绝响应尺寸不匹配及截断负载，不能当作已显示结果', async () => {
  let changed = 0;
  const loader = createTileLoader(async () => response([5, 6], 2, 1), () => changed++);
  loader.update(1, [tile(0)]); await flush();
  assert.equal(changed, 0); assert.equal(loader.get(tile(0)), undefined);
  const broken = createTileLoader(async () => response([], 1, 1), () => changed++);
  broken.update(1, [tile(0)]); await flush(); assert.equal(changed, 0);
});

test('控制台接入：实时像素及历史轮询、结束时间、慢请求和切换隔离', async () => {
  const fs = require('node:fs'), vm = require('node:vm'), path = require('node:path');
  const elements = new Map(), draws = [];
  function element(id) {
    if (elements.has(id)) return elements.get(id);
    const el = { id, width: 720, height: 480, value: '', checked: id === 'showGrid',
      listeners: {}, hidden: false, textContent: '', innerHTML: '',
      addEventListener(name, fn) { this.listeners[name] = fn; },
      querySelector() { return element(id + '-tbody'); }, querySelectorAll() { return []; },
      getBoundingClientRect() { return { left: 0, top: 0, width: this.width, height: this.height }; },
      getContext() { return new Proxy({}, { get(target, key) {
        if (key === 'drawImage') return (...args) => draws.push({ id, args });
        return () => {};
      } }); }
    };
    elements.set(id, el); return el;
  }
  const html = fs.readFileSync(path.join(__dirname, '../web/index.html'), 'utf8');
  for (const match of html.matchAll(/id="([^"]+)"/g)) element(match[1]);
  const job = { id: 12, owner: 'alice', op: 'gray', state: 'running', w: 2, h: 1, total: 2, committed: 1 };
  const detail = { job, tiles: [tile(0), { ...tile(1), x: 1, y: 0, state: 'running', committed: 0 }] };
  detail.tiles[0].x = 0; detail.tiles[0].y = 0;
  let poll, historyCalls = 0, eventFailure = false, historyFailure = false, deferHistory = false;
  const pendingHistory = [];
  let attempts = [];
  let stored = { oslab_token: 'test', oslab_user: 'alice', oslab_role: 'user' };
  const context = {
    console, AbortController, Uint8ClampedArray, Uint8Array, Map, Promise,
    TileView: { createTileLoader },
    QueueView: require('../web/queue-view.js'),
    TimelineView: { render: () => ({ rows: [], attempts: [] }), describe() {} },
    localStorage: { getItem: key => stored[key], removeItem: key => delete stored[key] },
    document: { getElementById: id => { assert.ok(elements.has(id), 'HTML 中缺失 ' + id); return element(id); },
      createElement: () => element('offscreen-' + elements.size), activeElement: { id: '' } },
    Image: class { set src(value) { queueMicrotask(() => this.onload && this.onload()); } },
    ImageData: class { constructor(data, w, h) { this.data = data; this.width = w; this.height = h; } },
    setInterval: fn => { poll = fn; return 1; }, clearInterval: () => {}, requestAnimationFrame: fn => queueMicrotask(fn),
    fetch: async url => {
      if (url.startsWith('/api/tile?')) return response();
      let data;
      if (url === '/api/state') data = { start_ms: 1, jobs: [job], workers: [],
        queue: { high: 0, normal: 0 }, metrics: {}, fs: {}, cache: {} };
      else if (url.startsWith('/api/job?')) data = detail;
      else if (url.startsWith('/api/events?')) {
        if (eventFailure) throw new Error('events unavailable');
        data = { events: [] };
      }
      else if (url.startsWith('/api/timeline?')) data = { attempts: [], now_ms: 5000 };
      else if (url.startsWith('/api/history?')) {
        historyCalls++;
        if (historyFailure) throw new Error('history unavailable');
        data = { job_id: 12, tile_idx: Number(new URL(url, 'http://test').searchParams.get('tile')),
          attempts: structuredClone(attempts), state: 'running', retries: attempts.length - 1 };
        if (deferHistory) return new Promise(resolve => pendingHistory.push(() =>
          resolve({ status: 200, ok: true, json: async () => data })));
      }
      else throw new Error('Unexpected URL ' + url);
      return { status: 200, ok: true, json: async () => data };
    }
  };
  vm.runInNewContext(fs.readFileSync(path.join(__dirname, '../web/app.js'), 'utf8'), context);
  for (let i = 0; i < 5; i++) await flush();
  assert.equal(element('pixelProgress').textContent, '已显示 1/2 块');
  assert.ok(draws.some(call => call.id === 'tileCanvas'), '运行中已绘制图块');
  assert.equal(job.state, 'running');
  element('tileCanvas').listeners.click({ clientX: 0.5, clientY: 0.5 });
  await flush();
  assert.equal(element('tilePreview').hidden, false);
  assert.match(element('tilePixelStatus').textContent, /已提交/);
  assert.ok(draws.some(call => call.id === 'tileAfter'));
  assert.equal(element('tileStorageLink').hidden, false);
  assert.equal(element('tileStorageLink').href, 'filesystem.html?job=12&tile=0#p2');
  const attempt = { attempt: 1, slot: 0, pid: 100, dispatch_ms: 1000,
    end_ms: 0, elapsed_ms: 0, status: 'running' };
  attempts = [attempt]; eventFailure = true;
  poll(); await flush(); await flush();
  assert.match(element('tileHistory').innerHTML, /结束 进行中/);
  // Without another click, exit, retry and completion replace the panel.
  attempts = [{ ...attempt, status: 'worker_exit', end_ms: 2000, elapsed_ms: 1000 }];
  poll(); await flush(); await flush();
  assert.match(element('tileHistory').innerHTML, /worker_exit/);
  assert.doesNotMatch(element('tileHistory').innerHTML, /结束 进行中/);
  attempts.unshift({ ...attempt, attempt: 2, pid: 101, dispatch_ms: 2200 });
  poll(); await flush(); await flush();
  assert.match(element('tileHistory').innerHTML, /第 2 次尝试/);
  attempts[0] = { ...attempts[0], status: 'ok', end_ms: 3000, elapsed_ms: 800 };
  poll(); await flush(); await flush();
  assert.match(element('tileHistory').innerHTML, /800 ms/);
  assert.match(element('historyStatus').textContent, /最近更新/);
  const completed = element('tileHistory').innerHTML;
  historyFailure = true; poll(); await flush(); await flush();
  assert.equal(element('tileHistory').innerHTML, completed);
  assert.match(element('historyStatus').textContent, /下一轮自动重试/);
  historyFailure = false; deferHistory = true;
  poll(); await flush();
  const calls = historyCalls;
  poll(); poll(); await flush();
  assert.equal(historyCalls, calls, 'slow history request is not superseded each tick');
  // Switch to tile 1 while the old tile 0 request remains unresolved.
  element('tileCanvas').listeners.click({ clientX: 2, clientY: .5 });
  assert.match(element('tileHistory').textContent, /正在加载/);
  assert.equal(pendingHistory.length, 2);
  pendingHistory[1](); await flush();
  assert.match(element('tileInfo').textContent, /图块 1/);
  pendingHistory[0](); await flush();
  assert.match(element('tileInfo').textContent, /图块 1/, 'old tile response is ignored');
  // Logout invalidates even a response which ignores abort.
  poll(); await flush();
  element('btnLogout').listeners.click();
  pendingHistory[2](); await flush();
  assert.equal(element('tileInfo').textContent, '');
  assert.equal(element('historyStatus').textContent, '');
});
