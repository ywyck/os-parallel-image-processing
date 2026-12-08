const { test } = require('node:test');
const assert = require('node:assert/strict');
const { parseRoute, init } = require('../web/filesystem-view.js');

test('P1 默认页、四页路由与零号图块定位', () => {
  assert.deepEqual(parseRoute('', ''), { page: 'p1', job: null, tile: null, invalid: false });
  for (const page of ['p1', 'p2', 'p3', 'p4']) assert.equal(parseRoute('', '#' + page).page, page);
  assert.deepEqual(parseRoute('?job=12&tile=0', '#p2'), { page: 'p2', job: 12, tile: 0, invalid: false });
  assert.equal(parseRoute('?job=12', '#unknown').page, 'p2');
});

test('拒绝负数、越界、孤立图块及带标记的定位参数，不解释文件/块地址', () => {
  for (const query of ['?job=0', '?job=-1', '?job=4294967296', '?job=1&tile=-1', '?tile=0', '?job=<script>']) {
    const route = parseRoute(query, '#p2');
    assert.equal(route.invalid, true); assert.equal(route.job, null); assert.equal(route.tile, null);
  }
  assert.equal(parseRoute('?job=5&inode=999&block=222&path=/fake', '#p2').job, 5);
  assert.equal('inode' in parseRoute('?inode=999', ''), false);
});

function fixture(search, token = '') {
  const elements = new Map(), events = {}, calls = [], pending = [];
  function el(id) {
    if (!elements.has(id)) elements.set(id, { hidden: false, textContent: '', attrs: {},
      setAttribute(k, v) { this.attrs[k] = v; }, removeAttribute(k) { delete this.attrs[k]; },
      addEventListener(k, v) { this[k] = v; } });
    return elements.get(id);
  }
  const links = ['p1', 'p2', 'p3', 'p4'].map(p => { const n = el(p); n.getAttribute = () => '#' + p; return n; });
  const win = { location: { search, hash: '#p2' }, localStorage: { getItem: () => token },
    history: { pushState(a, b, hash) { win.location.hash = hash; } },
    addEventListener(k, v) { events[k] = v; },
    fetch(url) { calls.push(url); return new Promise(resolve => pending.push({ url, resolve })); } };
  const doc = { getElementById: el, querySelector(s) { return links[['p1', 'p2', 'p3', 'p4'].indexOf(s.match(/p[1-4]/)[0])]; },
    querySelectorAll() { return links; } };
  return { win, doc, calls, pending, el, links, events };
}

test('未登录只展示框架，不请求数据；切换页面保留业务上下文', () => {
  const f = fixture('?job=12&tile=0'); init(f.win, f.doc);
  assert.deepEqual(f.calls, []);
  assert.match(f.el('fsContextLabel').textContent, /图块 #0/);
  f.links[2].click({ preventDefault() {} });
  assert.equal(f.win.location.search, '?job=12&tile=0');
  assert.equal(f.el('fs-p3').hidden, false); assert.equal(f.el('fs-p2').hidden, true);
});

test('只通过既有接口核验权限，不请求假定 FS 接口；403 明确显示', async () => {
  const f = fixture('?job=12&tile=0', 'test'); init(f.win, f.doc);
  assert.deepEqual(f.calls, ['/api/jobs', '/api/job?id=12']);
  f.pending.find(p => p.url === '/api/jobs').resolve({ ok: true });
  f.pending.find(p => p.url.includes('/api/job?')).resolve({ ok: false, status: 403 });
  await new Promise(resolve => setImmediate(resolve));
  assert.match(f.el('fsContextStatus').textContent, /无权/);
  assert.equal(f.el('fs-p2').hidden, false);
});

test('导航后旧请求的返回结果不能覆盖最新的定位状态', async () => {
  const f = fixture('?job=12&tile=0', 'test'); init(f.win, f.doc);
  const old = f.pending.find(p => p.url.includes('/api/job?'));
  f.win.location.search = '?job=13&tile=0'; f.events.popstate();
  const current = f.pending.filter(p => p.url.includes('/api/job?')).at(-1);
  current.resolve({ ok: true, json: async () => ({ job: { id: 13 }, tiles: [{ idx: 0 }] }) });
  await new Promise(resolve => setImmediate(resolve));
  old.resolve({ ok: false, status: 403 });
  await new Promise(resolve => setImmediate(resolve));
  assert.match(f.el('fsContextLabel').textContent, /作业 #13/);
  assert.match(f.el('fsContextStatus').textContent, /已核对/);
});
