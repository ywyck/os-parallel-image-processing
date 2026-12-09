const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const api = require('../web/fs-overview.js');
const html = fs.readFileSync('web/filesystem.html', 'utf8');
const flush = async () => { for (let i = 0; i < 6; i++) await new Promise(resolve => setImmediate(resolve)); };

function fixture({ mock = true, token = '', status = 503 } = {}) {
  const elements = new Map(), calls = [], docEvents = {}, winEvents = {}, timers = new Map();
  let timer = 0, controller;
  for (const match of html.matchAll(/<[^>]+\bid="([^"]+)"[^>]*>/g)) {
    const tag = match[0], id = match[1];
    elements.set(id, { id, hidden: /\bhidden\b/.test(tag), disabled: /\bdisabled\b/.test(tag),
      innerHTML: '', textContent: '', value: tag.match(/\bvalue="([^"]*)"/)?.[1] || '', attrs: {}, listeners: {},
      addEventListener(name, fn) { this.listeners[name] = fn; },
      setAttribute(key, value) { this.attrs[key] = value; }, removeAttribute(key) { delete this.attrs[key]; } });
  }
  const el = id => { assert.ok(elements.has(id), 'Missing HTML element: ' + id); return elements.get(id); };
  const links = ['p1', 'p2', 'p3', 'p4'].map(page => ({ attrs: {}, listeners: {},
    getAttribute: () => '#' + page, setAttribute(k, v) { this.attrs[k] = v; }, removeAttribute(k) { delete this.attrs[k]; },
    addEventListener(k, fn) { this.listeners[k] = fn; } }));
  const doc = { hidden: false, getElementById: el,
    querySelectorAll: () => links, querySelector: selector => links[Number(selector.match(/p([1-4])/)[1]) - 1],
    addEventListener(k, fn) { docEvents[k] = fn; } };
  const search = mock ? '?fs_mock=1' : '';
  const win = { document: doc, location: { search, hash: '#p1', href: 'http://test/filesystem.html' + search + '#p1' },
    localStorage: { getItem: key => key === 'oslab_token' ? token : '' },
    history: { pushState(a, b, hash) { win.location.hash = hash; } },
    addEventListener(k, fn) { (winEvents[k] ||= []).push(fn); },
    FSOverview: { ...api, create(options) {
      controller = api.create({ ...options, schedule(fn) { timers.set(++timer, fn); return timer; }, cancel(id) { timers.delete(id); } });
      return controller;
    } },
    async fetch(path, opts) {
      calls.push({ path, opts });
      if (path.startsWith('mock/p1/')) return { ok: true, json: async () => JSON.parse(fs.readFileSync('web/' + path, 'utf8')) };
      if (path === '/api/jobs') return { ok: true };
      return { ok: false, status };
    }
  };
  const context = vm.createContext({ window: win, URL, URLSearchParams, console });
  vm.runInContext(fs.readFileSync('web/fs-overview-page.js', 'utf8'), context);
  vm.runInContext(fs.readFileSync('web/filesystem-view.js', 'utf8'), context);
  return { win, doc, el, calls, links, timers, docEvents, winEvents, get controller() { return controller; } };
}

test('P1 页面显式 Mock：五区、容量、聚合图、表单及桶点击均正确接入', async () => {
  const f = fixture(); await flush();
  assert.match(f.el('fsP1Source').textContent, /Mock.*非实时/);
  assert.match(f.el('fsP1Stats').innerHTML, /64 MiB/);
  assert.match(f.el('fsP1Stats').innerHTML, /0\.0061%/);
  assert.match(f.el('fsP1Stats').innerHTML, /1 \/ 16349/);
  for (const name of api.NAMES) assert.ok(f.el('fsRegions').innerHTML.includes(name));
  assert.match(f.el('blocksMap').innerHTML, /36\/64/);
  assert.match(f.el('inodesMap').innerHTML, /2\/4/);
  assert.equal(f.el('blockZoom').disabled, false);
  f.el('blockStart').value = '32'; f.el('blockCount').value = '8';
  f.el('blockForm').listeners.submit({ preventDefault() {} }); await flush();
  assert.deepEqual([...f.controller.state.blockDetail.states], [1, 1, 1, 1, 0, 0, 0, 0]);
  assert.match(f.el('blockDetailStatus').textContent, /按需查询/);
  const attrs = { 'data-map-kind': 'inode', 'data-start': '0', 'data-count': '8' };
  f.el('fs-p1').listeners.click({ target: { closest: () => ({ getAttribute: k => attrs[k] }) } }); await flush();
  assert.deepEqual([...f.controller.state.inodeDetail.states], [1, 1, 0, 0, 0, 0, 0, 0]);
  assert.equal(f.el('inodeCount').value, 8);
  f.el('blockStart').value = '-1'; f.el('blockForm').listeners.submit({ preventDefault() {} }); await flush();
  assert.match(f.el('blockDetailStatus').textContent, /范围无效/);
  assert.ok(f.calls.every(c => c.path.startsWith('mock/p1/')), 'Mock mode never calls a live FS endpoint');
  f.doc.hidden = true; f.docEvents.visibilitychange(); assert.equal(f.timers.size, 0);
});

test('实时请求失败仅显示错误；未登录不请求 FS 数据', async () => {
  const f = fixture({ mock: false, token: 'test', status: 503 }); await flush();
  assert.match(f.el('fsP1Status').textContent, /503/);
  assert.doesNotMatch(f.el('fsP1Stats').innerHTML, /64 MiB/);
  assert.ok(f.calls.every(c => !c.path.startsWith('mock/')));
  assert.equal(f.calls.find(c => c.path === '/api/fs/overview').opts.headers.Authorization, 'Bearer test');
  f.controller.activate(false);
  const loggedOut = fixture({ mock: false }); await flush();
  assert.equal(loggedOut.calls.length, 0);
  assert.match(loggedOut.el('fsP1Status').textContent, /管理员账号/);
});

test('P1 隐藏或切换 P2 后停止请求；回到 P1 重新获取快照', async () => {
  const f = fixture(); await flush();
  f.doc.hidden = true; f.docEvents.visibilitychange();
  assert.equal(f.controller.state.overview, null); assert.equal(f.timers.size, 0);
  f.doc.hidden = false; f.docEvents.visibilitychange(); await flush();
  assert.ok(f.controller.state.overview);
  f.links[1].listeners.click({ preventDefault() {} }); await flush();
  assert.equal(f.el('fs-p1').hidden, true); assert.equal(f.el('fs-p2').hidden, false);
  assert.equal(f.controller.state.overview, null); assert.equal(f.timers.size, 0);
  f.links[0].listeners.click({ preventDefault() {} }); await flush();
  assert.ok(f.controller.state.overview); f.controller.activate(false);
});

test('其他页面更换登录会话时清除数据并停止旧令牌请求', async () => {
  const f = fixture({ mock: false, token: 'admin-old' }); await flush();
  f.win.localStorage.getItem = () => 'user-new';
  f.winEvents.storage[0]({ key: 'oslab_token' });
  assert.equal(f.controller.state.overview, null); assert.equal(f.timers.size, 0);
  assert.match(f.el('fsP1Status').textContent, /会话已变化/);
  const count = f.calls.length;
  await f.controller.refresh(); assert.equal(f.calls.length, count);
});

test('HTML 分区标签闭合；生产静态 Mock 与交付样本一致', () => {
  const stack = [];
  for (const tag of html.matchAll(/<\/?section\b[^>]*>/g)) {
    if (tag[0].startsWith('</')) assert.ok(stack.pop(), 'Extra closing section');
    else stack.push(tag[0]);
  }
  assert.equal(stack.length, 0);
  for (const name of ['overview', 'blocks-aggregate', 'blocks-detail', 'inodes']) {
    assert.equal(fs.readFileSync('web/mock/p1/fs-' + name + '.json', 'utf8'), fs.readFileSync('docs/mock/fs-' + name + '.json', 'utf8'));
  }
});
