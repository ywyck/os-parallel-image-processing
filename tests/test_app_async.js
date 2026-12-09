const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const TileView = require('../web/tile-view.js');
const flush = async () => { for (let i = 0; i < 5; i++) await new Promise(resolve => setImmediate(resolve)); };
function deferred() { let resolve, reject; const promise = new Promise((a, b) => { resolve = a; reject = b; }); return { promise, resolve, reject }; }
function detail(id) {
  return { job: { id, owner: 'alice', op: 'gray', state: 'running', w: 1, h: 1, total: 1, committed: 0 },
    tiles: [{ idx: 0, x: 0, y: 0, w: 1, h: 1, state: 'running', committed: 0, attempt: 1, crc: id }] };
}
function snapshot(ids = [1, 2]) {
  return { start_ms: 1, jobs: ids.map(id => detail(id).job), workers: [], policy: 'priority',
    queue: { high: 0, normal: 0, len: 0, items: [] }, metrics: {}, fs: {}, cache: {}, event_seq: 0 };
}
function response(data, status = 200) { return { ok: status === 200, status, json: async () => data }; }
function fixture() {
  const elements = new Map(), calls = [], images = [], draws = [], frames = [], storage = {
    oslab_token: 'alice-token', oslab_user: 'alice', oslab_role: 'admin'
  };
  let poll, handler = () => null;
  const windowEvents = {};
  function el(id) {
    if (elements.has(id)) return elements.get(id);
    let content = '';
    const n = { id, width: 20, height: 20, hidden: false, checked: id === 'showGrid', value: '', files: [], listeners: {},
      get textContent() { return content; }, set textContent(v) { content = v; },
      get innerHTML() { return content; }, set innerHTML(v) { content = v; },
      addEventListener(k, fn) { this.listeners[k] = fn; },
      querySelector() { return el(id + '-tbody'); }, querySelectorAll() { return []; },
      getBoundingClientRect() { return { left: 0, top: 0, width: n.width, height: n.height }; },
      getContext() { return new Proxy({}, { get(target, key) {
        if (key === 'drawImage') return image => draws.push({ id, image });
        if (key === 'clearRect') return () => draws.push({ id, cleared: true });
        return () => {};
      } }); }
    };
    elements.set(id, n); return n;
  }
  for (const match of fs.readFileSync('web/index.html', 'utf8').matchAll(/id="([^"]+)"/g)) el(match[1]);
  const context = {
    window: { addEventListener(k, fn) { windowEvents[k] = fn; } },
    console, AbortController, Uint8Array, Uint8ClampedArray, Promise, Map, Set,
    TileView, QueueView: require('../web/queue-view.js'),
    TimelineView: { render: () => ({ rows: [], attempts: [] }), describe() {} },
    localStorage: { getItem: k => storage[k], setItem: (k, v) => { storage[k] = v; }, removeItem: k => delete storage[k] },
    document: { getElementById: el, createElement: () => el('offscreen-' + elements.size), activeElement: { id: '' } },
    setInterval(fn) { poll = fn; return 1; }, clearInterval() {}, requestAnimationFrame(fn) { frames.push(fn); },
    Image: class { constructor() { images.push(this); } set src(v) { this.url = v; } },
    ImageData: class {}, confirm: () => true,
    async fetch(path, opts) {
      calls.push({ path, opts });
      const result = handler(path, opts); if (result) return result;
      if (path === '/api/state') return response(snapshot());
      if (path.startsWith('/api/job?')) return response(detail(Number(new URL(path, 'http://test').searchParams.get('id'))));
      if (path.startsWith('/api/events?')) return response({ events: [], last_seq: 0 });
      if (path.startsWith('/api/timeline?')) return response({ attempts: [] });
      if (path.startsWith('/api/history?')) return response({ job_id: 2, tile_idx: 0, attempts: [] });
      throw new Error('Unhandled URL ' + path);
    }
  };
  vm.runInNewContext(fs.readFileSync('web/app.js', 'utf8'), context);
  function select(id) {
    el('jobTable').listeners.click({ target: { closest: s => s === 'a' ? null : { getAttribute: () => String(id) } } });
  }
  function login(user = 'bob') {
    el('loginUser').value = user; el('loginPass').value = user + '123';
    el('loginForm').listeners.submit({ preventDefault() {} });
  }
  return { el, calls, images, draws, frames, storage, select, login, windowEvents,
    logout() { el('btnLogout').listeners.click(); }, poll() { poll(); }, set handler(fn) { handler = fn; } };
}

test('快速 A→B→A：旧详情即使忽略取消仍不能覆盖新详情', async () => {
  const f = fixture(); await flush();
  const pending = [];
  f.handler = path => path.startsWith('/api/job?') ? (() => { const d = deferred(); pending.push({ path, d }); return d.promise; })() : null;
  f.select(1); f.select(2); f.select(1);
  assert.equal(pending.length, 3);
  const latest = detail(1); latest.job.op = 'new-view';
  pending[2].d.resolve(response(latest)); await flush();
  pending[1].d.resolve(response(detail(2))); pending[0].d.resolve(response(detail(1))); await flush();
  assert.match(f.el('canvasInfo').textContent, /作业 1 · new-view/);
  assert.ok(f.calls.filter(c => c.path.startsWith('/api/job?')).slice(-3, -1).every(c => c.opts.signal.aborted));
});

test('未完成输入图切换时取消，保存下来的旧 onload/onerror 也不会改变新图', async () => {
  const f = fixture(); await flush();
  const old = f.images.at(-1), oldLoad = old.onload, oldError = old.onerror;
  f.select(1); await flush();
  assert.equal(old.url, ''); assert.equal(old.onload, null);
  const current = f.images.at(-1); current.onload(); await flush();
  oldLoad(); oldError(); await flush();
  assert.match(f.el('canvasInfo').textContent, /作业 1/);
  assert.equal(f.draws.some(d => d.image === old), false);
  assert.ok(f.draws.some(d => d.image === current));
});

test('退出立即清空全部数据和四张画布；旧详情、图片与事件不能重新填回', async () => {
  const f = fixture(); await flush();
  const image = f.images.at(-1), oldLoad = image.onload;
  const events = deferred();
  f.handler = path => path.startsWith('/api/events?') ? events.promise : null;
  f.poll(); await flush();
  f.el('tileCanvas').listeners.click({ clientX: .5, clientY: .5 }); await flush();
  f.logout();
  assert.equal(f.el('appView').hidden, true); assert.equal(f.el('adminPanel').hidden, true);
  for (const id of ['jobCount', 'workerGrid', 'queueBox', 'queueOrder', 'metricsBox', 'storageBox', 'cacheBox', 'eventList', 'submitMsg', 'adminMsg'])
    assert.equal(f.el(id).innerHTML, '', id);
  assert.equal(f.el('jobTable-tbody').innerHTML, '');
  assert.equal(f.el('tilePixelStatus').textContent, ''); assert.equal(f.el('tileStorageLink').href, '');
  for (const id of ['inputCanvas', 'tileCanvas', 'tileBefore', 'tileAfter']) assert.ok(f.draws.some(d => d.id === id && d.cleared));
  oldLoad(); events.resolve(response({ events: [{ type: 'OLD', detail: 'private-old', ts_ms: 1 }], last_seq: 9 }));
  await flush();
  assert.equal(f.el('eventList').innerHTML, ''); assert.equal(f.el('canvasInfo').textContent, '请选择一个作业');
  assert.equal(f.storage.oslab_token, undefined);
});

test('旧会话的延迟 JSON 和 401 不能写入或退出新会话；轮询不重叠', async () => {
  const f = fixture(); await flush();
  const json = deferred(), old = deferred();
  f.handler = path => path === '/api/state' ? { status: 200, json: () => json.promise } :
    path.startsWith('/api/admin?') ? old.promise : null;
  f.poll(); f.poll(); f.poll(); await flush();
  const count = f.calls.filter(c => c.path === '/api/state').length;
  f.poll(); assert.equal(f.calls.filter(c => c.path === '/api/state').length, count);
  f.el('admPause').listeners.click(); f.logout();
  f.handler = path => path.startsWith('/api/login?') ? response({ token: 'bob-token', user: 'bob', role: 'user' }) :
    path === '/api/state' ? response(snapshot([])) : null;
  f.login(); await flush();
  json.resolve(snapshot([99])); old.resolve(response({}, 401)); await flush();
  assert.equal(f.storage.oslab_token, 'bob-token'); assert.equal(f.el('appView').hidden, false);
  assert.doesNotMatch(f.el('jobTable-tbody').innerHTML, /99/); assert.equal(f.el('adminMsg').textContent, '');
});

test('文件读取跨越退出登录时不会在新账号下上传；提交响应也不能选中新账号作业', async () => {
  const f = fixture(); await flush();
  const file = deferred(); f.el('submitFile').files = [{ arrayBuffer: () => file.promise }];
  f.el('submitForm').listeners.submit({ preventDefault() {} });
  f.logout();
  f.handler = path => path.startsWith('/api/login?') ? response({ token: 'bob-token', user: 'bob', role: 'user' }) : null;
  f.login(); await flush(); file.resolve(new ArrayBuffer(1)); await flush();
  assert.equal(f.calls.filter(c => c.path.startsWith('/api/submit?')).length, 0);
  assert.equal(f.el('submitMsg').textContent, '');
  const upload = deferred();
  f.handler = path => path.startsWith('/api/submit?') ? upload.promise : null;
  f.el('submitFile').files = [{ arrayBuffer: async () => new ArrayBuffer(1) }];
  f.el('submitForm').listeners.submit({ preventDefault() {} }); await flush();
  f.logout(); upload.resolve(response({ job_id: 99 })); await flush();
  assert.equal(f.el('submitMsg').textContent, ''); assert.equal(f.el('canvasInfo').textContent, '请选择一个作业');
});

test('较早的登录响应晚到不能取代较新的账号', async () => {
  const f = fixture(); await flush(); f.logout();
  const pending = [];
  f.handler = path => path.startsWith('/api/login?') ? (() => { const d = deferred(); pending.push(d); return d.promise; })() : null;
  f.login('alice'); f.login('bob');
  pending[1].resolve(response({ token: 'bob-token', user: 'bob', role: 'user' })); await flush();
  pending[0].resolve(response({ token: 'alice-token', user: 'alice', role: 'admin' })); await flush();
  assert.equal(f.storage.oslab_token, 'bob-token'); assert.match(f.el('whoami').textContent, /bob/);
});

test('其他标签页更换账号时清理本页，不删除另一个账号的新会话', async () => {
  const f = fixture(); await flush();
  const oldLoad = f.images.at(-1).onload;
  f.storage.oslab_token = 'bob-token';
  f.windowEvents.storage({ key: 'oslab_token' });
  oldLoad(); await flush();
  assert.equal(f.el('appView').hidden, true);
  assert.equal(f.el('jobTable-tbody').innerHTML, '');
  assert.equal(f.storage.oslab_token, 'bob-token');
  const count = f.calls.length; f.poll(); await flush(); assert.equal(f.calls.length, count);
});

test('旧图块的像素和已排队的动画帧不能绘制到新作业', async () => {
  const f = fixture(); await flush();
  const bytes = deferred();
  f.handler = path => {
    if (path === '/api/job?id=2') {
      const d = detail(2); d.job.committed = 1; d.tiles[0].committed = 1; d.tiles[0].state = 'done';
      return response(d);
    }
    if (path.startsWith('/api/tile?')) return { ok: true, status: 200,
      headers: { get: name => ({ 'X-Tile-W': '1', 'X-Tile-H': '1', 'X-Tile-Channels': '1' })[name] },
      arrayBuffer: () => bytes.promise };
    return null;
  };
  f.select(2); await flush();
  f.select(1); await flush();
  bytes.resolve(Uint8Array.from([90]).buffer); await flush();
  assert.equal(f.frames.length, 0, 'late pixels are discarded before scheduling drawing');
  f.select(2); await flush();
  assert.equal(f.frames.length, 1);
  f.select(1); await flush();
  const count = f.draws.length;
  f.frames.shift()();
  assert.equal(f.draws.length, count, 'obsolete animation frame does not redraw the new view');
  assert.match(f.el('canvasInfo').textContent, /作业 1/);
});
