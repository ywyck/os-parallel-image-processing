/* 真实 Linux 联调：自行启动独立服务端，验证并行、非抢占、PID 更换、重试与权限。 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { spawn, execFileSync } = require('node:child_process');
const { model } = require('../web/timeline-view.js');
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
fs.mkdirSync('build/linux-check', { recursive: true });
const work = fs.mkdtempSync('build/linux-check/timeline-');
const port = process.env.TIMELINE_HTTP_PORT || '18110';
const base = 'http://127.0.0.1:' + port;
const log = fs.openSync(work + '/server.out', 'w');
const server = spawn('build/bin/server', ['--image', work + '/disk.img', '--workers', '4', '--tile', '64',
  '--tcp', '0', '--http', port, '--web', 'web', '--delay', '500'], { stdio: ['ignore', log, log] });
let adminToken, aliceToken, bobToken;
async function raw(path, token, options = {}) {
  return fetch(base + path, { ...options, headers: { ...options.headers, Authorization: 'Bearer ' + token },
    signal: AbortSignal.timeout(5000) });
}
async function json(path, token = adminToken, options) {
  const r = await raw(path, token, options); assert.equal(r.status, 200, path); return r.json();
}
async function waitFor(fn, description, timeout = 20000) {
  const until = Date.now() + timeout;
  while (Date.now() < until) { const result = await fn(); if (result) return result; await sleep(40); }
  throw new Error('Timeout: ' + description);
}
async function command(cmd) { return json('/api/admin?cmd=' + cmd, adminToken, { method: 'POST' }); }
async function submit(file, priority, token) {
  return (await json('/api/submit?op=invert&priority=' + priority, token,
    { method: 'POST', body: fs.readFileSync(file) })).job_id;
}
async function main() {
  await waitFor(async () => { try { return (await raw('/api/state', '')).status === 401; } catch { return false; } }, 'server ready');
  adminToken = (await json('/api/login?user=admin&pass=admin123', '')).token;
  aliceToken = (await json('/api/login?user=alice&pass=alice123', '')).token;
  bobToken = (await json('/api/login?user=bob&pass=bob123', '')).token;
  assert.equal((await raw('/api/timeline', '')).status, 401);
  assert.equal((await json('/api/timeline')).attempts.length, 0);
  execFileSync('build/bin/imgtool', ['gen', work + '/normal.ppm', '512', '384', '7']);
  execFileSync('build/bin/imgtool', ['gen', work + '/high.ppm', '128', '128', '3']);
  const normal = await submit(work + '/normal.ppm', 0, aliceToken);
  const initial = await waitFor(async () => {
    const snap = await json('/api/timeline');
    const active = snap.attempts.filter(a => a.job_id === normal && !a.end_ms);
    return active.length === 4 ? snap : null;
  }, 'four parallel worker attempts');
  assert.equal(new Set(initial.attempts.map(a => a.pid)).size, 4);
  assert.ok(model(initial).rows.length >= 4);
  const limitedActive = await json('/api/timeline?limit=1');
  assert.equal(limitedActive.attempts.length, 1); assert.equal(limitedActive.attempts[0].end_ms, 0);
  assert.equal(limitedActive.truncated, true);
  const high = await submit(work + '/high.ppm', 1, bobToken);
  await waitFor(async () => (await json('/api/job?id=' + high)).job.state === 'completed', 'high priority completion');
  const middle = await json('/api/timeline');
  const highs = middle.attempts.filter(a => a.job_id === high);
  assert.equal(highs.length, 4); assert.ok(highs.every(a => a.priority === 1 && a.status === 'ok'));
  for (const a of highs) {
    const previous = middle.attempts.filter(b => b.job_id === normal && b.pid === a.pid && b.dispatch_ms < a.dispatch_ms)
      .sort((a, b) => b.dispatch_ms - a.dispatch_ms)[0];
    assert.ok(previous); assert.equal(previous.status, 'ok'); assert.ok(previous.end_ms <= a.dispatch_ms);
  }
  assert.ok(!middle.attempts.some(a => a.status === 'preempt'));
  const busy = await waitFor(async () => {
    const state = await json('/api/state'); return state.workers.find(w => w.state === 'busy' && w.job_id === normal);
  }, 'normal job busy after high job');
  // 从 Linux 终端路径直接杀进程，验证真实 EOF/回收/重入队路径。
  process.kill(busy.pid, 'SIGKILL');
  const retried = await waitFor(async () => {
    const s = await json('/api/timeline');
    const failed = s.attempts.find(a => a.job_id === normal && a.tile_idx === busy.tile_idx && a.pid === busy.pid && a.status === 'worker_exit');
    const next = s.attempts.find(a => a.job_id === normal && a.tile_idx === busy.tile_idx && a.attempt > busy.attempt);
    return failed && next ? s : null;
  }, 'worker exit and retry');
  const failed = retried.attempts.find(a => a.pid === busy.pid && a.tile_idx === busy.tile_idx && a.status === 'worker_exit');
  assert.ok(failed.end_ms >= failed.dispatch_ms);
  const newWorker = retried.workers.find(w => w.slot === busy.slot);
  assert.ok(newWorker && newWorker.pid !== busy.pid);
  assert.ok(model(retried).rows.some(row => row.pid === busy.pid));
  assert.ok(model(retried).rows.some(row => row.pid === newWorker.pid));
  await command('set_delay&ms=0');
  await waitFor(async () => (await json('/api/job?id=' + normal)).job.state === 'completed', 'normal completion');
  const all = await json('/api/timeline');
  assert.ok(all.attempts.every(a => a.end_ms >= a.dispatch_ms));
  assert.equal(all.window_ms, 0);
  assert.ok(all.since_ms <= Math.min(...all.attempts.map(a => a.dispatch_ms)));
  assert.ok(all.range_end_ms >= Math.max(...all.attempts.map(a => a.end_ms)));
  const mine = await json('/api/timeline', aliceToken);
  assert.ok(mine.attempts.length > 0 && mine.attempts.every(a => a.job_id === normal));
  const theirs = await json('/api/timeline', bobToken);
  assert.equal(theirs.attempts.length, 4); assert.ok(theirs.attempts.every(a => a.job_id === high));
  assert.equal((await raw('/api/timeline?job=' + high, aliceToken)).status, 403);
  const filtered = await json('/api/timeline?job=' + high);
  assert.equal(filtered.attempts.length, 4);
  const limited = await json('/api/timeline?limit=3');
  assert.equal(limited.attempts.length, 3); assert.equal(limited.truncated, true);
  assert.equal(limited.total, all.total);
  for (let i = 1; i < all.attempts.length; i++) assert.ok(all.attempts[i - 1].dispatch_ms <= all.attempts[i].dispatch_ms);
  fs.writeFileSync(work + '/snapshot.json', JSON.stringify(all, null, 2));
  const report = { parallelPids: 4, highPriorityNonPreemptive: true, externalKillRecovered: true,
    oldPid: busy.pid, replacementPid: newWorker.pid, tile: busy.tile_idx, attempts: all.attempts.length,
    userIsolation: true, cappedResponse: true, snapshotAfterRefresh: true };
  fs.writeFileSync(work + '/report.json', JSON.stringify(report, null, 2));
  console.log('PASS', JSON.stringify(report)); console.log('REPORT ' + work + '/report.json');
}
main().catch(err => { console.error(err); process.exitCode = 1; }).finally(async () => {
  server.kill('SIGTERM');
  await Promise.race([new Promise(resolve => server.once('close', resolve)), sleep(5000)]);
  if (server.exitCode === null) server.kill('SIGKILL');
  fs.closeSync(log);
});
