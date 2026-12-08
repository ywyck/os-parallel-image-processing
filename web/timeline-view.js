/* 真实 attempt 快照 -> 按 PID 分行的时间线。不从客户端轮询次数推算执行时长。 */
(function (root) {
  'use strict';
  var STATUS = { running: '执行中', ok: '已提交', worker_exit: '进程退出', timeout: '超时退出',
    stale: '过期结果', invalid: '结果无效', preempt: '抢占退出', aborted: '服务端停止' };
  function key(a) { return a.job_id + ':' + a.tile_idx + ':' + a.attempt; }
  function model(snapshot) {
    var now = Number(snapshot.now_ms), since = Number(snapshot.since_ms);
    var until = snapshot.range_end_ms === undefined ? now : Number(snapshot.range_end_ms);
    if (!Number.isFinite(now) || !Number.isFinite(since) || !Number.isFinite(until) || until <= since) throw new Error('时间窗无效');
    var rows = new Map(), attempts = [];
    function row(slot, pid) {
      var k = slot + ':' + pid;
      if (!rows.has(k)) rows.set(k, { slot: slot, pid: pid, current: null, bars: [] });
      return rows.get(k);
    }
    (snapshot.workers || []).forEach(function (w) { if (w.pid > 0) row(w.slot, w.pid).current = w.state; });
    (snapshot.attempts || []).forEach(function (a) {
      var start = Number(a.dispatch_ms), end = a.end_ms ? Number(a.end_ms) : now;
      if (!Number.isFinite(start) || !Number.isFinite(end) || start > now || end < since || end < start || a.pid <= 0) return;
      var clippedStart = Math.max(start, since), clippedEnd = Math.min(end, until);
      var bar = { record: a, key: key(a), left: (clippedStart - since) * 100 / (until - since),
        width: (clippedEnd - clippedStart) * 100 / (until - since),
        elapsed: end - start, clipped: start < since, running: !a.end_ms,
        failed: a.status !== 'ok' && a.status !== 'running', retry: a.attempt > 1 };
      row(a.slot, a.pid).bars.push(bar); attempts.push(a);
    });
    var result = Array.from(rows.values()).sort(function (a, b) { return a.slot - b.slot || a.pid - b.pid; });
    result.forEach(function (r) { r.bars.sort(function (a, b) { return a.record.dispatch_ms - b.record.dispatch_ms; }); });
    attempts.sort(function (a, b) { return a.dispatch_ms - b.dispatch_ms || a.job_id - b.job_id || a.tile_idx - b.tile_idx || a.attempt - b.attempt; });
    return { now: now, since: since, until: until, rows: result, attempts: attempts };
  }
  function time(ms) {
    var d = new Date(ms);
    return d.toLocaleTimeString('zh-CN', { hour12: false }) + '.' + String(d.getMilliseconds()).padStart(3, '0');
  }
  function label(a) {
    return 'J' + a.job_id + ' · T' + a.tile_idx + ' · a' + a.attempt + ' · PID ' + a.pid +
      ' · ' + (a.priority ? '高优先级' : '普通') + ' · ' + (STATUS[a.status] || a.status);
  }
  function render(container, snapshot, selectedKey, onSelect) {
    var m = model(snapshot), doc = container.ownerDocument;
    var focused = container.contains(doc.activeElement) && doc.activeElement.getAttribute('data-attempt-key');
    var restoreFocus = null;
    function node(tag, cls, text) {
      var n = doc.createElement(tag); if (cls) n.className = cls; if (text !== undefined) n.textContent = text; return n;
    }
    var fragment = doc.createDocumentFragment();
    var scroll = node('div', 'timeline-scroll'), chart = node('div', 'timeline-chart');
    var axis = node('div', 'timeline-axis'), ticks = node('div', 'timeline-ticks');
    axis.appendChild(node('span', 'timeline-pid', '槽位 / PID'));
    for (var i = 0; i <= 4; i++) {
      var tick = node('span', '', time(m.since + (m.until - m.since) * i / 4));
      ticks.appendChild(tick);
    }
    axis.appendChild(ticks); chart.appendChild(axis);
    m.rows.forEach(function (r) {
      var line = node('div', 'timeline-row'), pid = node('div', 'timeline-pid');
      pid.appendChild(node('strong', '', 'PID ' + r.pid));
      var exited = !r.current && r.bars.some(function (b) { return ['worker_exit', 'timeout', 'preempt', 'aborted'].includes(b.record.status); });
      pid.appendChild(node('span', 'muted', '#' + r.slot + ' · ' +
        (r.current === 'busy' ? '忙碌' : r.current === 'idle' ? '空闲' : exited ? '已退出' : r.current || '历史进程')));
      line.appendChild(pid);
      var lane = node('div', 'timeline-lane');
      r.bars.forEach(function (b) {
        var a = b.record, button = node('button', 'timeline-bar ' + (a.priority ? 'high' : 'normal') +
          (b.running ? ' executing' : '') + (b.failed ? ' failed' : '') + (b.retry ? ' retried' : '') +
          (b.width === 0 ? ' instant' : '') + (b.key === selectedKey ? ' selected' : ''),
          b.width * Math.max(516, container.clientWidth - 124) / 100 >= 68 ?
          'J' + a.job_id + '/T' + a.tile_idx + ' · a' + a.attempt : '');
        button.type = 'button'; button.style.left = b.left + '%'; button.style.width = b.width + '%';
        button.setAttribute('data-attempt-key', b.key);
        if (focused === b.key) restoreFocus = button;
        button.setAttribute('aria-label', label(a)); button.setAttribute('aria-pressed', String(b.key === selectedKey));
        button.title = label(a) + '\n派发 ' + time(a.dispatch_ms) + '\n' +
          (a.end_ms ? '结束 ' + time(a.end_ms) : '执行至快照 ' + time(m.now)) +
          '\n' + b.elapsed + ' ms' + (a.reason ? '\n' + a.reason : '') + (b.clipped ? '\n起点早于当前时间窗' : '');
        button.onclick = function () { onSelect(a); };
        lane.appendChild(button);
      });
      line.appendChild(lane); chart.appendChild(line);
    });
    scroll.appendChild(chart); fragment.appendChild(scroll);
    if (!m.attempts.length) fragment.appendChild(node('p', 'hint', '此时间窗内暂无执行记录。可扩大时间窗或提交新作业。'));
    container.replaceChildren(fragment);
    if (restoreFocus) restoreFocus.focus({ preventScroll: true });
    return m;
  }
  function describe(container, snapshot, selectedKey, onSelect) {
    var m = model(snapshot), selected = m.attempts.find(function (a) { return key(a) === selectedKey; });
    container.replaceChildren();
    if (!selected) {
      container.textContent = selectedKey ? '所选记录已离开当前时间窗，可扩大时间窗查看。' : '点击执行区间查看起止时间；同一图块的多次尝试会在这里串联。';
      return;
    }
    var doc = container.ownerDocument, heading = doc.createElement('p');
    heading.textContent = label(selected) + ' · 派发 ' + time(selected.dispatch_ms) + ' → ' +
      (selected.end_ms ? '结束 ' + time(selected.end_ms) : '执行中') + ' · ' +
      ((selected.end_ms || m.now) - selected.dispatch_ms) + ' ms' + (selected.reason ? ' · ' + selected.reason : '');
    container.appendChild(heading);
    var chain = doc.createElement('div'); chain.className = 'timeline-chain';
    m.attempts.filter(function (a) { return a.job_id === selected.job_id && a.tile_idx === selected.tile_idx; })
      .sort(function (a, b) { return a.attempt - b.attempt; }).forEach(function (a, index) {
        if (index) { var arrow = doc.createElement('span'); arrow.textContent = '→ 重试 →'; chain.appendChild(arrow); }
        var button = doc.createElement('button'); button.type = 'button';
        button.textContent = 'a' + a.attempt + ' · PID ' + a.pid + ' · ' + (STATUS[a.status] || a.status);
        button.onclick = function () { onSelect(a); }; chain.appendChild(button);
      });
    container.appendChild(chain);
    if (selected.attempt > 1) {
      var note = doc.createElement('p'); note.className = 'hint';
      note.textContent = '重试记录仅展示当前快照所包含的尝试；完整历史见上方图块执行历史。'; container.appendChild(note);
    }
  }
  var exported = { model: model, key: key, render: render, describe: describe };
  if (typeof module !== 'undefined' && module.exports) module.exports = exported;
  else root.TimelineView = exported;
})(typeof window !== 'undefined' ? window : globalThis);
