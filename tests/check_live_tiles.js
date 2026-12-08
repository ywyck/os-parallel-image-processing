/* Linux 服务端运行后：node tests/check_live_tiles.js [http://127.0.0.1:8080]
 * 用真实图块接口与串行参考逐字节比较，并留下暂停的半成品作业供浏览器检查。
 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { execFileSync } = require('node:child_process');
const { createTileLoader } = require('../web/tile-view.js');
const base = process.argv[2] || 'http://127.0.0.1:8080';
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
fs.mkdirSync('build/linux-check', { recursive: true });
const work = fs.mkdtempSync('build/linux-check/tiles-');
let token = '';
async function request(url, options = {}) {
  const r = await fetch(base + url, { ...options,
    headers: { ...options.headers, Authorization: 'Bearer ' + token },
    signal: options.signal || AbortSignal.timeout(10000) });
  assert.ok(r.ok, url + ' HTTP ' + r.status);
  return r;
}
async function json(url, options) { return (await request(url, options)).json(); }
async function admin(query) { return json('/api/admin?cmd=' + query, { method: 'POST' }); }
async function waitFor(fn, description, timeout = 45000) {
  const until = Date.now() + timeout;
  while (Date.now() < until) { const value = await fn(); if (value) return value; await sleep(100); }
  throw new Error('Timeout: ' + description);
}
function netpbm(file) {
  const bytes = fs.readFileSync(file);
  const head = /^P([56])\n(\d+) (\d+)\n255\n/.exec(bytes.toString('latin1', 0, 80));
  assert.ok(head); return { width: Number(head[2]), channels: head[1] === '6' ? 3 : 1,
    bytes: bytes.subarray(head[0].length) };
}
async function submit(file, op) {
  return (await json('/api/submit?op=' + op + '&priority=0', {
    method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: fs.readFileSync(file)
  })).job_id;
}
async function main() {
  token = (await json('/api/login?user=admin&pass=admin123')).token;
  assert.ok(token);
  await admin('resume');
  execFileSync('build/bin/imgtool', ['gen', work + '/input.ppm', '257', '193', '7']);
  const report = [];
  for (const op of ['gray', 'invert', 'blur', 'sobel']) {
    await admin('set_delay&ms=200');
    const id = await submit(work + '/input.ppm', op);
    const partial = await waitFor(async () => {
      const d = await json('/api/job?id=' + id);
      return d.job.committed > 0 && d.job.committed < d.job.total ? d : null;
    }, op + ' partial job');
    const t = partial.tiles.find(t => t.committed);
    const early = await request('/api/tile?job=' + id + '&idx=' + t.idx);
    assert.equal(Number(early.headers.get('X-Tile-W')), t.w);
    const channels = Number(early.headers.get('X-Tile-Channels'));
    assert.equal((await early.arrayBuffer()).byteLength, t.w * t.h * channels);
    // 将真实 HTTP 响应送入浏览器所用的同一图块加载器。
    const accepted = new Map();
    const loader = createTileLoader((url, options) => request(url, options), (tile, pixels) => accepted.set(tile.idx, pixels));
    loader.update(id, partial.tiles);
    await waitFor(() => accepted.size === partial.job.committed, 'front-end pixel decode');
    loader.reset();
    let retried = false;
    if (op === 'gray') {
      const state = await json('/api/state');
      const busy = state.workers.find(w => w.state === 'busy' && w.job_id === id);
      assert.ok(busy); await admin('kill_worker&slot=' + busy.slot); retried = true;
    }
    await admin('set_delay&ms=0');
    const completed = await waitFor(async () => {
      const d = await json('/api/job?id=' + id); return d.job.state === 'completed' ? d : null;
    }, op + ' completion');
    if (retried) assert.ok(completed.tiles.some(t => t.retries > 0));
    const refPath = work + '/' + op + '-ref.' + (op === 'gray' || op === 'sobel' ? 'pgm' : 'ppm');
    execFileSync('build/bin/serial_ref', [work + '/input.ppm', op, refPath]);
    const ref = netpbm(refPath);
    for (const tile of completed.tiles) {
      const r = await request('/api/tile?job=' + id + '&idx=' + tile.idx);
      const ch = Number(r.headers.get('X-Tile-Channels'));
      assert.equal(ch, ref.channels);
      const actual = Buffer.from(await r.arrayBuffer());
      const expected = Buffer.alloc(tile.w * tile.h * ch);
      for (let row = 0; row < tile.h; row++) {
        const offset = ((tile.y + row) * ref.width + tile.x) * ch;
        ref.bytes.copy(expected, row * tile.w * ch, offset, offset + tile.w * ch);
      }
      assert.deepEqual(actual, expected, op + ' tile ' + tile.idx);
    }
    const result = await request('/api/image?job=' + id + '&which=1');
    const out = work + '/' + op + '.bmp'; fs.writeFileSync(out, Buffer.from(await result.arrayBuffer()));
    const refBmp = work + '/' + op + '-ref.bmp';
    execFileSync('build/bin/serial_ref', [work + '/input.ppm', op, refBmp]);
    execFileSync('build/bin/imgtool', ['cmp', out, refBmp]);
    report.push({ operation: op, job: id, tiles: completed.job.total, channels,
      partialPixelsAvailable: true, allTilePixelsMatchSerial: true, workerRecovery: retried });
    console.log('PASS', op, completed.job.total, 'tiles; partial pixels, decoder, serial comparison' + (retried ? ', worker recovery' : ''));
  }
  // 保留可观察的半成品，避免人工检查前作业已经全部完成。
  await admin('set_delay&ms=1000');
  execFileSync('build/bin/imgtool', ['gen', work + '/preview.ppm', '768', '512', '7']);
  const preview = await submit(work + '/preview.ppm', 'invert');
  await waitFor(async () => (await json('/api/job?id=' + preview)).job.committed >= 8, 'preview partial');
  await admin('pause');
  await sleep(1500);
  const details = await json('/api/job?id=' + preview);
  assert.ok(details.job.committed > 0 && details.job.committed < details.job.total);
  fs.writeFileSync(work + '/report.json', JSON.stringify({ report, previewJob: preview,
    previewCommitted: details.job.committed, previewTotal: details.job.total }, null, 2));
  console.log('PREVIEW job=' + preview + ' committed=' + details.job.committed + '/' + details.job.total + ' (paused)');
  console.log('REPORT ' + work + '/report.json');
}
main().catch(err => { console.error(err); process.exitCode = 1; });
