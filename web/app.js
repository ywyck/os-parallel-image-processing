/* app.js —— 可视化控制台前端（同学 D）
 *
 * 依赖：服务端 HTTP JSON API（见 src/net/http.c）。
 * 轮询策略：每 500ms 拉一次 /api/state；事件用 /api/events?since= 增量拉取。
 * 画布：把输入图或结果图按比例缩放绘制，再叠加每个图块的状态色块。
 */
(function () {
  'use strict';

  var POLL_MS = 500;
  var token = localStorage.getItem('oslab_token') || '';
  var me = { user: '', role: '' };
  var state = null;
  var events = [];
  var lastSeq = 0;
  var selJob = null;      // 选中的作业号
  var selJobDetail = null; // /api/job 返回的详情
  var selTile = null;     // 选中的图块号
  var baseImg = null;     // 当前底图（Image 对象）
  var baseImgKey = '';    // "job:which"
  var tileRects = [];
  var timer = null;

  var $ = function (id) { return document.getElementById(id); };

  /* ---------------- API ---------------- */

  function api(path, opts) {
    opts = opts || {};
    var headers = opts.headers || {};
    if (token) headers['Authorization'] = 'Bearer ' + token;
    return fetch(path, {
      method: opts.method || 'GET',
      headers: headers,
      body: opts.body
    }).then(function (r) {
      if (r.status === 401) { logout(); throw new Error('未登录或令牌失效'); }
      return r;
    });
  }

  function apiJSON(path, opts) {
    return api(path, opts).then(function (r) { return r.json(); });
  }

  /* ---------------- 登录 ---------------- */

  function showApp() {
    $('loginView').hidden = true;
    $('appView').hidden = false;
    $('btnLogout').hidden = false;
    $('whoami').textContent = me.user + '（' + (me.role === 'admin' ? '管理员' : '普通用户') + '）';
    $('adminPanel').hidden = (me.role !== 'admin');
    lastSeq = 0; events = [];
    /* 先画一次「请选择一个作业」提示，避免首屏画布空白；
       若已有作业，renderState 里的自动选中会立刻接手。 */
    drawCanvas();
    if (!timer) timer = setInterval(tick, POLL_MS);
    tick();
  }

  function logout() {
    token = '';
    me = { user: '', role: '' };
    localStorage.removeItem('oslab_token');
    localStorage.removeItem('oslab_user');
    localStorage.removeItem('oslab_role');
    if (timer) { clearInterval(timer); timer = null; }
    $('loginView').hidden = false;
    $('appView').hidden = true;
    $('btnLogout').hidden = true;
    $('whoami').textContent = '未登录';
  }

  $('loginForm').addEventListener('submit', function (e) {
    e.preventDefault();
    $('loginErr').textContent = '';
    var u = $('loginUser').value.trim();
    var p = $('loginPass').value;
    fetch('/api/login?user=' + encodeURIComponent(u) + '&pass=' + encodeURIComponent(p))
      .then(function (r) { return r.json().then(function (j) { return { ok: r.ok, j: j }; }); })
      .then(function (res) {
        if (!res.ok) { $('loginErr').textContent = res.j.error || '登录失败'; return; }
        token = res.j.token;
        me = { user: res.j.user, role: res.j.role };
        localStorage.setItem('oslab_token', token);
        localStorage.setItem('oslab_user', me.user);
        localStorage.setItem('oslab_role', me.role);
        showApp();
      })
      .catch(function (err) { $('loginErr').textContent = String(err); });
  });

  $('btnLogout').addEventListener('click', logout);

  /* ---------------- 轮询 ---------------- */

  function tick() {
    apiJSON('/api/state').then(function (s) {
      state = s;
      renderState();
      return apiJSON('/api/events?since=' + lastSeq);
    }).then(function (e) {
      if (e && e.events && e.events.length) {
        events = events.concat(e.events);
        if (events.length > 400) events = events.slice(events.length - 400);
        lastSeq = e.last_seq || lastSeq;
        renderEvents();
      }
      if (selJob !== null) refreshJobDetail();
    }).catch(function () { /* 网络抖动时忽略，下一轮重试 */ });
  }

  /* ---------------- 渲染：全局 ---------------- */

  function fmtMs(ms) {
    if (!ms) return '-';
    if (ms < 1000) return ms + ' ms';
    return (ms / 1000).toFixed(2) + ' s';
  }

  function fmtTime(ms) {
    var d = new Date(ms);
    return pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
  }
  function pad(n) { return (n < 10 ? '0' : '') + n; }

  function badge(text, cls) {
    return '<span class="badge ' + cls + '">' + text + '</span>';
  }

  function renderState() {
    if (!state) return;

    /* 作业表 */
    var tb = $('jobTable').querySelector('tbody');
    var html = '';
    state.jobs.forEach(function (j) {
      html += '<tr data-id="' + j.id + '" class="' + (selJob === j.id ? 'sel' : '') + '">' +
        '<td>' + j.id + '</td>' +
        '<td>' + esc(j.owner) + '</td>' +
        '<td>' + esc(j.op) + '</td>' +
        '<td>' + badge(j.priority ? '高' : '普通', j.priority ? 'high' : 'normal') + '</td>' +
        '<td>' + badge(j.state, j.state) + (j.resumed ? ' <span class="muted">续跑</span>' : '') + '</td>' +
        '<td>' + j.w + '×' + j.h + '×' + j.channels + '</td>' +
        '<td>' + j.total + '</td>' +
        '<td>' + j.committed + '</td>' +
        '<td>' + j.queued + '</td>' +
        '<td>' + j.running + '</td>' +
        '<td>' + j.retries + '</td>' +
        '<td>' + fmtMs(j.turnaround_ms) + '</td>' +
        '</tr>';
    });
    if (!html) html = '<tr><td colspan="12" class="muted">暂无作业，先在上方提交一个吧。</td></tr>';
    tb.innerHTML = html;
    $('jobCount').textContent = '（' + state.jobs.length + ' 个）';

    /* 自动选中：没有选中作业、或选中的作业已不存在（例如服务端重启后被清空）时，
       选中编号最大的作业，这样打开页面就能直接看到图块画布，而不是一片空白。 */
    var jobExists = selJob !== null && state.jobs.some(function (j) { return j.id === selJob; });
    if (!jobExists && state.jobs.length) {
      var newest = state.jobs.reduce(function (a, b) { return b.id > a.id ? b : a; });
      selectJob(newest.id);
    }

    /* worker */
    var wh = '';
    state.workers.forEach(function (w) {
      var busy = (w.state === 'busy');
      var pct = busy ? Math.min(100, Math.round(w.busy_ms / 20)) : 0;
      wh += '<div class="worker">' +
        '<div class="whead"><span class="wtitle">worker #' + w.slot + '</span>' +
        badge(w.state, w.state) + '</div>' +
        '<div class="wrow"><span>PID</span><b>' + w.pid + '</b></div>' +
        '<div class="wrow"><span>当前任务</span><b>' +
        (busy ? ('作业 ' + w.job_id + ' · 图块 ' + w.tile_idx + ' · 第 ' + w.attempt + ' 次') : '—') +
        '</b></div>' +
        '<div class="wrow"><span>已完成 / 重启</span><b>' + w.tasks_done + ' / ' + w.respawns + '</b></div>' +
        '<div class="bar"><i style="width:' + pct + '%"></i></div>' +
        (me.role === 'admin'
          ? '<button class="ghost danger" data-kill="' + w.slot + '">终止该进程</button>' : '') +
        '</div>';
    });
    $('workerGrid').innerHTML = wh;

    /* 队列 */
    var q = state.queue;
    var tot = Math.max(1, q.high + q.normal);
    $('queueBox').innerHTML =
      '<div class="qbar">' +
      '<div class="high" style="width:' + (q.high * 100 / tot) + '%"></div>' +
      '<div class="normal" style="width:' + (q.normal * 100 / tot) + '%"></div>' +
      '</div>' +
      '<div class="qnums">' +
      '<span>队列长度 <b>' + q.len + '</b></span>' +
      '<span>高优先级 <b>' + q.high + '</b></span>' +
      '<span>普通 <b>' + q.normal + '</b></span>' +
      '<span>策略 <b>' + esc(state.policy) + '</b></span>' +
      '<span>调度 <b>' + (state.paused ? '已暂停' : '运行中') + '</b></span>' +
      '</div>';

    /* 指标 */
    var m = state.metrics;
    $('metricsBox').innerHTML = kv([
      ['作业 提交/完成/失败/续跑', m.jobs_submitted + ' / ' + m.jobs_completed + ' / ' + m.jobs_failed + ' / ' + m.jobs_resumed],
      ['图块 派发/提交', m.tiles_dispatched + ' / ' + m.tiles_committed],
      ['图块 失败/重试', m.tiles_failed + ' / ' + m.tiles_retried],
      ['过期结果丢弃', m.stale_results],
      ['进程 死亡/补充', m.worker_deaths + ' / ' + m.worker_respawns],
      ['抢占次数', m.preemptions],
      ['高优先级平均等待', fmtMs(m.avg_wait_high_ms)],
      ['普通平均等待', fmtMs(m.avg_wait_normal_ms)],
      ['作业平均周转', fmtMs(m.avg_turnaround_ms)]
    ]);

    /* 存储 */
    var f = state.fs;
    $('storageBox').innerHTML = kv([
      ['块大小', f.block_size + ' B'],
      ['数据块 空闲/总量', f.free_blocks + ' / ' + f.total_blocks],
      ['inode 空闲/总量', f.free_inodes + ' / ' + f.inode_count],
      ['已用容量', ((f.total_blocks - f.free_blocks) * f.block_size / 1048576).toFixed(2) + ' MB']
    ]);
    var c = state.cache;
    $('cacheBox').innerHTML = kv([
      ['容量 / 已用', c.capacity + ' / ' + c.used + ' 块'],
      ['命中 / 未命中', c.hits + ' / ' + c.misses],
      ['淘汰', c.evictions],
      ['命中率', (c.hit_rate * 100).toFixed(1) + '%']
    ]);

    /* 同步管理员面板的当前值（不打断输入） */
    if (me.role === 'admin' && document.activeElement.id !== 'admDelay') {
      $('admPolicy').value = state.policy;
      $('admDelay').value = state.demo_delay_ms;
    }
  }

  function kv(pairs) {
    return pairs.map(function (p) {
      return '<span>' + p[0] + '</span><b>' + p[1] + '</b>';
    }).join('');
  }

  function esc(s) {
    return String(s).replace(/[&<>"]/g, function (c) {
      return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c];
    });
  }

  /* ---------------- 渲染：事件流 ---------------- */

  function renderEvents() {
    var html = '';
    for (var i = events.length - 1; i >= 0; i--) {
      var e = events[i];
      html += '<div class="ev ' + esc(e.type) + '">' +
        '<span class="t">' + fmtTime(e.ts_ms) + '</span>' +
        '<span class="ty">' + esc(e.type) + '</span>' +
        '<span class="d">' + esc(e.detail || '') +
        (e.job_id ? ' <span class="muted">[作业 ' + e.job_id +
          (e.tile_idx ? ' 图块 ' + e.tile_idx : '') +
          (e.attempt ? ' 第' + e.attempt + '次' : '') + ']</span>' : '') +
        '</span></div>';
    }
    $('eventList').innerHTML = html || '<div class="muted">暂无事件</div>';
    $('eventCount').textContent = '（累计 ' + (state ? state.event_seq : events.length) + ' 条）';
  }

  /* ---------------- 作业详情与画布 ---------------- */

  function refreshJobDetail() {
    apiJSON('/api/job?id=' + selJob).then(function (d) {
      if (d.error) { selJob = null; selJobDetail = null; return; }
      selJobDetail = d;
      drawCanvas();
    }).catch(function () {});
  }

  function currentWhich() {
    var r = document.querySelector('input[name=imgWhich]:checked');
    return r ? parseInt(r.value, 10) : 0;
  }

  function loadBaseImage(jobId, which, cb) {
    var key = jobId + ':' + which;
    if (baseImg && baseImgKey === key) { cb(baseImg); return; }
    var img = new Image();
    img.onload = function () {
      baseImg = img;
      baseImgKey = key;
      cb(img);
    };
    img.onerror = function () { cb(null); };
    img.src = '/api/image?job=' + jobId + '&which=' + which + '&token=' + encodeURIComponent(token);
  }

  var STATE_COLOR = {
    queued: 'rgba(201,206,214,0.55)',
    running: 'rgba(240,162,2,0.60)',
    committing: 'rgba(47,111,237,0.55)',
    done: 'rgba(26,127,75,0.28)'
  };

  function drawCanvas() {
    var cv = $('tileCanvas');
    var ctx = cv.getContext('2d');
    var d = selJobDetail;
    if (!d || !d.job) {
      ctx.clearRect(0, 0, cv.width, cv.height);
      ctx.fillStyle = '#9aa3ad';
      ctx.font = '14px sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText('请在作业列表中选择一个作业', cv.width / 2, cv.height / 2);
      $('canvasInfo').textContent = '请选择一个作业';
      return;
    }
    var j = d.job;
    var which = currentWhich();
    $('canvasInfo').textContent = '作业 ' + j.id + ' · ' + j.op + ' · ' + j.w + '×' + j.h +
      ' · ' + j.grid_x + '×' + j.grid_y + ' = ' + j.total + ' 块 · 已提交 ' + j.committed + '/' + j.total;

    if (which === 1 && j.state !== 'completed') {
      ctx.clearRect(0, 0, cv.width, cv.height);
      ctx.fillStyle = '#9aa3ad';
      ctx.font = '14px sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText('结果图尚未生成（作业状态：' + j.state + '）', cv.width / 2, cv.height / 2);
      tileRects = [];
      return;
    }

    loadBaseImage(j.id, which, function (img) {
      var maxW = 720, maxH = 460;
      var scale = 1;
      if (img) scale = Math.min(maxW / img.width, maxH / img.height, 1.5);
      var W = Math.max(1, Math.round((img ? img.width : j.w) * scale));
      var H = Math.max(1, Math.round((img ? img.height : j.h) * scale));
      cv.width = W; cv.height = H;
      ctx.clearRect(0, 0, W, H);
      if (img) ctx.drawImage(img, 0, 0, W, H);
      else { ctx.fillStyle = '#eef1f4'; ctx.fillRect(0, 0, W, H); }

      var sx = W / j.w, sy = H / j.h;
      tileRects = [];
      var showGrid = $('showGrid').checked;
      ctx.lineWidth = 1;
      ctx.font = '10px sans-serif';
      ctx.textAlign = 'left';
      ctx.textBaseline = 'top';
      d.tiles.forEach(function (t) {
        var x = t.x * sx, y = t.y * sy, w = t.w * sx, h = t.h * sy;
        tileRects.push({ idx: t.idx, x: x, y: y, w: w, h: h });
        if (showGrid) {
          ctx.fillStyle = STATE_COLOR[t.state] || 'rgba(0,0,0,0.1)';
          ctx.fillRect(x, y, w, h);
          ctx.strokeStyle = 'rgba(20,30,45,0.35)';
          ctx.strokeRect(x + 0.5, y + 0.5, w - 1, h - 1);
          if (w > 26 && h > 14) {
            ctx.fillStyle = 'rgba(20,30,45,0.75)';
            ctx.fillText(String(t.idx), x + 3, y + 2);
          }
        }
        if (selTile === t.idx) {
          ctx.strokeStyle = '#2f6fed';
          ctx.lineWidth = 2;
          ctx.strokeRect(x + 1, y + 1, w - 2, h - 2);
          ctx.lineWidth = 1;
        }
      });
    });
  }

  $('tileCanvas').addEventListener('click', function (e) {
    var cv = $('tileCanvas');
    var r = cv.getBoundingClientRect();
    var px = (e.clientX - r.left) * (cv.width / r.width);
    var py = (e.clientY - r.top) * (cv.height / r.height);
    for (var i = 0; i < tileRects.length; i++) {
      var t = tileRects[i];
      if (px >= t.x && px < t.x + t.w && py >= t.y && py < t.y + t.h) {
        selTile = t.idx;
        drawCanvas();
        loadTileHistory();
        return;
      }
    }
  });

  document.querySelectorAll('input[name=imgWhich]').forEach(function (r) {
    r.addEventListener('change', function () { baseImg = null; baseImgKey = ''; drawCanvas(); });
  });
  $('showGrid').addEventListener('change', drawCanvas);

  function loadTileHistory() {
    if (selJob === null || selTile === null) return;
    apiJSON('/api/history?job=' + selJob + '&tile=' + selTile).then(function (h) {
      if (h.error) { $('tileHistory').innerHTML = '<div class="muted">未找到该图块</div>'; return; }
      $('tileInfo').textContent = '作业 ' + h.job_id + ' · 图块 ' + h.tile_idx +
        ' · (' + h.x + ',' + h.y + ') ' + h.w + '×' + h.h + ' · ' + h.state +
        ' · 重试 ' + h.retries + ' 次';
      var html = '';
      (h.attempts || []).forEach(function (a) {
        html += '<div class="attempt">' +
          '<div class="head"><b>第 ' + a.attempt + ' 次尝试</b>' +
          badge(a.status, a.status) +
          '<span class="muted">worker #' + a.slot + ' · PID ' + a.pid + '</span></div>' +
          '<div class="meta">派发 ' + fmtTime(a.dispatch_ms) +
          ' · 耗时 ' + fmtMs(a.elapsed_ms) +
          (a.reason ? ' · 原因：' + esc(a.reason) : '') + '</div>' +
          '</div>';
      });
      if (!html) html = '<div class="muted">该图块还没有任何尝试记录。</div>';
      $('tileHistory').className = 'history';
      $('tileHistory').innerHTML = html;
    }).catch(function () {});
  }

  /* ---------------- 交互：选作业 / 提交 / 管理 ---------------- */

  /* 选中一个作业：重置图块选择与底图缓存，清空历史面板，拉取详情并重绘画布。
     供「点击作业行」和「自动选中最新作业」共用。 */
  function selectJob(id) {
    selJob = id;
    selTile = null;
    baseImg = null; baseImgKey = '';
    $('tileHistory').className = 'history empty';
    $('tileHistory').textContent = '点击画布中的图块查看它的每一次尝试。';
    $('tileInfo').textContent = '';
    /* 同步高亮（不整表重绘，避免打断滚动位置） */
    var rows = $('jobTable').querySelectorAll('tbody tr[data-id]');
    for (var i = 0; i < rows.length; i++) {
      var rid = parseInt(rows[i].getAttribute('data-id'), 10);
      rows[i].className = (rid === id) ? 'sel' : '';
    }
    refreshJobDetail();
  }

  $('jobTable').addEventListener('click', function (e) {
    var tr = e.target.closest('tr[data-id]');
    if (!tr) return;
    selectJob(parseInt(tr.getAttribute('data-id'), 10));
  });

  $('workerGrid').addEventListener('click', function (e) {
    var b = e.target.closest('button[data-kill]');
    if (!b) return;
    var slot = b.getAttribute('data-kill');
    adminCall('kill_worker&slot=' + slot, '已请求终止 worker #' + slot);
  });

  $('submitForm').addEventListener('submit', function (e) {
    e.preventDefault();
    var f = $('submitFile').files[0];
    if (!f) { $('submitMsg').textContent = '请先选择图像文件'; return; }
    var op = $('submitOp').value;
    var pr = $('submitPrio').value;
    $('submitMsg').textContent = '上传中…';
    f.arrayBuffer().then(function (buf) {
      return api('/api/submit?op=' + op + '&priority=' + pr, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: buf
      });
    }).then(function (r) { return r.json(); }).then(function (j) {
      if (j.error) { $('submitMsg').textContent = '提交失败：' + j.error; return; }
      $('submitMsg').textContent = '已提交，作业号 ' + j.job_id;
      selectJob(j.job_id);
      tick();
    }).catch(function (err) { $('submitMsg').textContent = '提交失败：' + err; });
  });

  function adminCall(query, okMsg) {
    $('adminMsg').textContent = '执行中…';
    api('/api/admin?cmd=' + query).then(function (r) { return r.json(); }).then(function (j) {
      $('adminMsg').textContent = j.error ? ('失败：' + j.error) : (okMsg || j.msg || '完成');
      tick();
    }).catch(function (err) { $('adminMsg').textContent = '失败：' + err; });
  }

  $('admApply').addEventListener('click', function () {
    adminCall('set_policy&policy=' + $('admPolicy').value, '策略已更新');
    adminCall('set_delay&ms=' + $('admDelay').value, '策略与延时已更新');
  });
  $('admPause').addEventListener('click', function () { adminCall('pause', '调度已暂停'); });
  $('admResume').addEventListener('click', function () { adminCall('resume', '调度已恢复'); });
  $('admCacheBtn').addEventListener('click', function () {
    adminCall('cache&blocks=' + $('admCache').value, '缓存容量已更新');
  });
  $('admBackup').addEventListener('click', function () {
    adminCall('backup&path=' + encodeURIComponent($('admBackupPath').value), '备份完成');
  });
  $('admRestore').addEventListener('click', function () {
    if (!confirm('恢复会覆盖当前镜像并重建全部作业状态，确定继续？')) return;
    adminCall('restore&path=' + encodeURIComponent($('admBackupPath').value), '恢复完成');
  });

  /* ---------------- 启动 ---------------- */

  if (token) {
    me = {
      user: localStorage.getItem('oslab_user') || '',
      role: localStorage.getItem('oslab_role') || 'user'
    };
    apiJSON('/api/state').then(function () { showApp(); }).catch(function () { logout(); });
  } else {
    logout();
  }
})();
