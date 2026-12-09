/* app.js —— 可视化控制台前端（同学 D）
 *
 * 依赖：服务端 HTTP JSON API（见 src/net/http.c）。
 * 轮询策略：每 500ms 拉一次 /api/state；事件用 /api/events?since= 增量拉取。
 * 画布：左右对照输入与已提交的真实图块像素，点击任一画布查看局部对比及历史。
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
  var sessionRevision = 0, loginRequest = 0, submitRequest = 0, adminRequest = 0;
  var requests = new Set(), pollPending = null, detailPending = null, pendingImage = null;
  var viewRevision = 0, detailRequest = 0, historyRequest = 0;
  var historyPending = null, historySelection = '';
  var imageLoading = false, imageError = false;
  var drawPending = false;
  var timelineSnapshot = null, timelineSelected = '', timelineRevision = 0;
  var timelineBusy = false, timelineOptions = '';
  var tileLoader = TileView.createTileLoader(api, function (tile, pixels) {
    var cv = document.createElement('canvas');
    cv.width = pixels.width; cv.height = pixels.height;
    cv.getContext('2d').putImageData(new ImageData(pixels.rgba, pixels.width, pixels.height), 0, 0);
    pixels.canvas = cv;
    pixels.rgba = null;
    if (!drawPending) {
      drawPending = true;
      var revision = viewRevision;
      requestAnimationFrame(function () {
        if (revision !== viewRevision) return;
        drawPending = false; drawCanvas();
      });
    }
  });

  var $ = function (id) { return document.getElementById(id); };

  /* ---------------- API ---------------- */

  function currentSession(revision) { return revision === sessionRevision && !!token; }
  function staleResponse() { return new Error('请求已失效'); }
  function api(path, opts) {
    opts = opts || {};
    var revision = sessionRevision, session = token;
    if (!session) return Promise.reject(staleResponse());
    var controller = new AbortController();
    var abort = function () { controller.abort(); };
    if (opts.signal) {
      if (opts.signal.aborted) controller.abort();
      else opts.signal.addEventListener('abort', abort, { once: true });
    }
    requests.add(controller);
    var headers = Object.assign({}, opts.headers || {}, { Authorization: 'Bearer ' + session });
    return fetch(path, { method: opts.method || 'GET', headers: headers, body: opts.body,
      signal: controller.signal }).then(function (r) {
      if (!currentSession(revision)) throw staleResponse();
      if (r.status === 401) { logout(); throw new Error('未登录或令牌失效'); }
      return r;
    }).finally(function () {
      requests.delete(controller);
      if (opts.signal) opts.signal.removeEventListener('abort', abort);
    });
  }

  function apiJSON(path, opts) {
    var revision = sessionRevision;
    return api(path, opts).then(function (r) { return r.json(); }).then(function (data) {
      if (!currentSession(revision)) throw staleResponse();
      return data;
    });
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

  function logout(keepStoredSession) {
    sessionRevision++; loginRequest++; submitRequest++; adminRequest++;
    requests.forEach(function (controller) { controller.abort(); }); requests.clear();
    pollPending = null;
    resetCanvasView();
    resetTimeline();
    state = null; events = []; lastSeq = 0; selJob = null; selTile = null; selJobDetail = null;
    token = '';
    me = { user: '', role: '' };
    if (keepStoredSession !== true) {
      localStorage.removeItem('oslab_token');
      localStorage.removeItem('oslab_user');
      localStorage.removeItem('oslab_role');
    }
    if (timer) { clearInterval(timer); timer = null; }
    $('loginView').hidden = false;
    $('appView').hidden = true;
    $('btnLogout').hidden = true;
    $('whoami').textContent = '未登录';
    $('adminPanel').hidden = true;
    $('jobTable').querySelector('tbody').innerHTML = '';
    ['jobCount', 'workerGrid', 'queueBox', 'queueOrder', 'metricsBox', 'storageBox', 'cacheBox',
      'eventList', 'eventCount', 'submitMsg', 'adminMsg'].forEach(function (id) { $(id).innerHTML = ''; });
    $('submitFile').value = ''; $('loginPass').value = '';
    $('admBackupPath').value = ''; $('admDelay').value = ''; $('admCache').value = '';
    drawCanvas();
  }

  $('loginForm').addEventListener('submit', function (e) {
    e.preventDefault();
    $('loginErr').textContent = '';
    var request = ++loginRequest;
    var u = $('loginUser').value.trim();
    var p = $('loginPass').value;
    fetch('/api/login?user=' + encodeURIComponent(u) + '&pass=' + encodeURIComponent(p))
      .then(function (r) { return r.json().then(function (j) { return { ok: r.ok, j: j }; }); })
      .then(function (res) {
        if (request !== loginRequest) return;
        if (!res.ok) { $('loginErr').textContent = res.j.error || '登录失败'; return; }
        logout();
        token = res.j.token;
        me = { user: res.j.user, role: res.j.role };
        localStorage.setItem('oslab_token', token);
        localStorage.setItem('oslab_user', me.user);
        localStorage.setItem('oslab_role', me.role);
        showApp();
      })
      .catch(function (err) { if (request === loginRequest) $('loginErr').textContent = String(err); });
  });

  $('btnLogout').addEventListener('click', logout);
  if (typeof window !== 'undefined') window.addEventListener('storage', function (event) {
    if ((event.key === 'oslab_token' || event.key === null) && (localStorage.getItem('oslab_token') || '') !== token) {
      // Do not erase a different tab's newly established session.
      logout(true);
    }
  });

  /* ---------------- 轮询 ---------------- */

  function tick() {
    if (!token || pollPending) return;
    var revision = sessionRevision, pending = {};
    pollPending = pending;
    apiJSON('/api/state').then(function (s) {
      if (!currentSession(revision)) return;
      if (state && state.start_ms !== s.start_ms) {
        resetCanvasView(); selJobDetail = null; selTile = null;
        resetTimeline(); lastSeq = 0; events = []; renderEvents();
      }
      state = s; renderState();
      if (selTile !== null) loadTileHistory();
      if (selJob !== null) refreshJobDetail();
      refreshTimeline();
      return apiJSON('/api/events?since=' + lastSeq);
    }).then(function (e) {
      if (!currentSession(revision) || !e) return;
      if (e.events && e.events.length) {
        if (e.events.some(function (event) { return event.type === 'RESTORE_DONE'; }) && selJob !== null) {
          resetTimeline(); selectJob(selJob);
        }
        events = events.concat(e.events);
        if (events.length > 400) events = events.slice(events.length - 400);
      }
      // A filtered response can be empty while its global cursor has advanced.
      lastSeq = Math.max(lastSeq, e.last_seq || 0);
      renderEvents();
    }).catch(function () { /* 网络抖动时忽略，下一轮重试 */ }).finally(function () {
      if (pollPending === pending) pollPending = null;
    });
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

  /* ---------------- 真实进程时间线 ---------------- */

  function resetTimeline() {
    timelineRevision++; timelineBusy = false; timelineSnapshot = null;
    timelineSelected = ''; timelineOptions = '';
    $('timelineChart').innerHTML = '';
    $('timelineAttempt').innerHTML = '<option value="">请选择执行区间</option>';
    $('timelineDetail').textContent = '点击执行区间查看起止时间。';
    $('timelineSummary').textContent = '';
    $('timelineStatus').textContent = '正在等待执行记录…';
  }

  function refreshTimeline() {
    if (!token || timelineBusy) return;
    if ($('timelineJobOnly').checked && selJob === null) {
      $('timelineStatus').textContent = '请先选择一个作业。'; return;
    }
    var revision = timelineRevision, session = token;
    var path = '/api/timeline?window_ms=' + $('timelineWindow').value + '&limit=800';
    if ($('timelineJobOnly').checked) path += '&job=' + selJob;
    timelineBusy = true;
    apiJSON(path).then(function (snapshot) {
      if (session !== token || revision !== timelineRevision) return;
      if (snapshot.error) throw new Error(snapshot.error);
      // 接口返回真实起止时间，执行中的条形只延伸到服务端本次快照时间。
      timelineSnapshot = snapshot;
      renderTimeline();
    }).catch(function () {
      if (session === token && revision === timelineRevision) {
        $('timelineStatus').textContent = '时间线更新失败，保留上次快照，下一轮自动重试。';
      }
    }).finally(function () { if (revision === timelineRevision) timelineBusy = false; });
  }

  $('queueOrder').addEventListener('click', function (event) {
    var button = event.target.closest('[data-queue-job]');
    if (!button) return;
    selectJob(Number(button.getAttribute('data-queue-job')));
    selTile = Number(button.getAttribute('data-queue-tile'));
    drawCanvas(); loadTileHistory();
  });

  function selectTimelineAttempt(a) {
    timelineSelected = TimelineView.key(a);
    if (selJob !== a.job_id) selectJob(a.job_id);
    selTile = a.tile_idx;
    drawCanvas(); loadTileHistory(); renderTimeline();
  }

  function renderTimeline() {
    if (!timelineSnapshot) return;
    var m = TimelineView.render($('timelineChart'), timelineSnapshot, timelineSelected, selectTimelineAttempt);
    TimelineView.describe($('timelineDetail'), timelineSnapshot, timelineSelected, selectTimelineAttempt);
    $('timelineSummary').textContent = '本次服务运行 · ' + m.rows.length + ' 个 PID · ' + m.attempts.length + ' 次尝试';
    $('timelineStatus').textContent = '服务端快照 ' + fmtTime(m.now) + ' · 横轴为真实时间，空白为无执行记录。' +
      (timelineSnapshot.truncated ? '记录较多，仅显示最近 800 次（含在途尝试），请缩短时间窗或只看选中作业。' : '') +
      '区间包含结果校验及提交时间。';
    var options = '<option value="">请选择执行区间</option>';
    m.attempts.forEach(function (a) {
      options += '<option value="' + TimelineView.key(a) + '">J' + a.job_id + ' / T' + a.tile_idx +
        ' / a' + a.attempt + ' · PID ' + a.pid + ' · ' + esc(a.status) + '</option>';
    });
    if (timelineOptions !== options && document.activeElement.id !== 'timelineAttempt') {
      $('timelineAttempt').innerHTML = options; timelineOptions = options;
    }
    $('timelineAttempt').value = timelineSelected;
  }

  ['timelineWindow', 'timelineJobOnly'].forEach(function (id) {
    $(id).addEventListener('change', function () { resetTimeline(); refreshTimeline(); });
  });
  $('timelineAttempt').addEventListener('change', function () {
    if (!timelineSnapshot) return;
    var k = $('timelineAttempt').value;
    var a = timelineSnapshot.attempts.find(function (item) { return TimelineView.key(item) === k; });
    if (a) selectTimelineAttempt(a);
  });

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
        '<td><a href="filesystem.html?job=' + j.id + '#p2">存储详情</a></td>' +
        '</tr>';
    });
    if (!html) html = '<tr><td colspan="13" class="muted">暂无作业，先在上方提交一个吧。</td></tr>';
    tb.innerHTML = html;
    $('jobCount').textContent = '（' + state.jobs.length + ' 个）';

    /* 自动选中：没有选中作业、或选中的作业已不存在（例如服务端重启后被清空）时，
       选中编号最大的作业，这样打开页面就能直接看到图块画布，而不是一片空白。 */
    var jobExists = selJob !== null && state.jobs.some(function (j) { return j.id === selJob; });
    if (!jobExists && state.jobs.length) {
      var newest = state.jobs.reduce(function (a, b) { return b.id > a.id ? b : a; });
      selectJob(newest.id);
    } else if (!jobExists && selJob !== null) {
      resetCanvasView(); selJob = null; selTile = null; selJobDetail = null; drawCanvas();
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

    $('queueOrder').innerHTML = QueueView.html(state, me.role === 'admin');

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

  function resetCanvasView() {
    viewRevision++;
    drawPending = false;
    if (detailPending) detailPending.controller.abort();
    detailPending = null; detailRequest++;
    if (historyPending) historyPending.controller.abort();
    historyPending = null; historySelection = ''; historyRequest++;
    $('tileInfo').textContent = '';
    $('tileHistory').className = 'history empty';
    $('tileHistory').textContent = '点击画布中的图块查看它的每一次尝试。';
    $('historyStatus').textContent = '';
    tileLoader.reset();
    [baseImg, pendingImage].forEach(function (img) {
      if (!img) return; img.onload = img.onerror = null; img.src = '';
    });
    pendingImage = null;
    baseImg = null; baseImgKey = ''; imageLoading = false; imageError = false;
    tileRects = [];
    ['tileBefore', 'tileAfter'].forEach(function (id) {
      var cv = $(id); cv.getContext('2d').clearRect(0, 0, cv.width, cv.height);
    });
    $('tilePreview').hidden = true; $('tilePixelStatus').textContent = '';
    $('tileStorageLink').hidden = true; $('tileStorageLink').href = '';
  }

  function refreshJobDetail() {
    if (selJob === null || !token || detailPending) return;
    var id = selJob, revision = viewRevision, request = ++detailRequest;
    var pending = { controller: new AbortController() }; detailPending = pending;
    return apiJSON('/api/job?id=' + id, { signal: pending.controller.signal }).then(function (d) {
      if (revision !== viewRevision || id !== selJob || request !== detailRequest) return;
      if (d.error || !d.job || d.job.id !== id) { selJobDetail = null; drawCanvas(); return; }
      selJobDetail = d;
      tileLoader.update(id, d.tiles);
      drawCanvas();
    }).catch(function () {}).finally(function () {
      if (detailPending === pending) detailPending = null;
    });
  }

  function loadInputImage() {
    if (!selJobDetail || imageLoading || baseImgKey === String(selJob)) return;
    var id = selJob, revision = viewRevision, img = new Image();
    pendingImage = img; imageLoading = true;
    img.onload = function () {
      if (revision !== viewRevision || id !== selJob) return;
      pendingImage = null; baseImg = img; baseImgKey = String(id); imageLoading = false; imageError = false;
      drawCanvas();
    };
    img.onerror = function () {
      if (revision !== viewRevision) return;
      pendingImage = null; imageLoading = false; imageError = true;
    };
    img.src = '/api/image?job=' + id + '&which=0&token=' + encodeURIComponent(token);
  }

  function emptyCanvas(cv, text) {
    var ctx = cv.getContext('2d');
    ctx.clearRect(0, 0, cv.width, cv.height);
    ctx.fillStyle = '#6b7480'; ctx.font = '14px sans-serif'; ctx.textAlign = 'center';
    ctx.fillText(text, cv.width / 2, cv.height / 2);
  }

  function checker(ctx, width, height) {
    for (var y = 0; y < height; y += 16) for (var x = 0; x < width; x += 16) {
      ctx.fillStyle = ((x / 16 + y / 16) % 2) ? '#e5e9ee' : '#f7f9fb';
      ctx.fillRect(x, y, 16, 16);
    }
  }

  function drawCanvas() {
    var input = $('inputCanvas'), result = $('tileCanvas'), d = selJobDetail;
    if (!d || !d.job) {
      emptyCanvas(input, '请选择一个作业'); emptyCanvas(result, '请选择一个作业');
      $('canvasInfo').textContent = '请选择一个作业'; $('pixelProgress').textContent = '';
      $('tilePreview').hidden = true; $('canvasStatus').textContent = '';
      $('tileStorageLink').hidden = true; tileRects = []; return;
    }
    var j = d.job, scale = Math.min(720 / j.w, 460 / j.h, 1.5);
    var W = Math.max(1, Math.round(j.w * scale)), H = Math.max(1, Math.round(j.h * scale));
    input.width = result.width = W; input.height = result.height = H;
    var ictx = input.getContext('2d'), ctx = result.getContext('2d');
    checker(ictx, W, H); checker(ctx, W, H);
    if (baseImg && baseImgKey === String(j.id)) ictx.drawImage(baseImg, 0, 0, W, H);
    loadInputImage();
    var sx = W / j.w, sy = H / j.h, loaded = 0;
    tileRects = [];
    d.tiles.forEach(function (t) {
      var x = t.x * sx, y = t.y * sy;
      // 按两端取整，使缩放后的相邻图块没有舍入缝隙。
      var left = Math.round(x), top = Math.round(y);
      var w = Math.round((t.x + t.w) * sx) - left, h = Math.round((t.y + t.h) * sy) - top;
      var pixels = tileLoader.get(t);
      tileRects.push({ idx: t.idx, x: left, y: top, w: w, h: h });
      if (t.committed && t.state === 'done' && pixels && pixels.canvas) {
        ctx.drawImage(pixels.canvas, left, top, w, h); loaded++;
      }
      [ictx, ctx].forEach(function (c) {
        if ($('showGrid').checked) {
          c.strokeStyle = t.state === 'running' ? '#b25e02' :
                          t.state === 'committing' ? '#2f6fed' : 'rgba(31,35,40,.35)';
          c.lineWidth = t.state === 'running' || t.state === 'committing' ? 2 : 1;
          c.setLineDash(t.state === 'running' ? [5, 3] : []);
          c.strokeRect(left + .5, top + .5, Math.max(0, w - 1), Math.max(0, h - 1));
          c.setLineDash([]);
          if (w > 26 && h > 18) {
            c.fillStyle = 'rgba(255,255,255,.85)'; c.fillRect(left + 2, top + 2, 25, 15);
            c.fillStyle = '#1f2328'; c.font = '10px sans-serif';
            c.textAlign = 'left'; c.textBaseline = 'top'; c.fillText(String(t.idx), left + 4, top + 3);
          }
        }
        if (selTile === t.idx) {
          c.strokeStyle = '#2f6fed'; c.lineWidth = 3;
          c.strokeRect(left + 1.5, top + 1.5, Math.max(0, w - 3), Math.max(0, h - 3));
        }
      });
    });
    $('canvasInfo').textContent = '作业 ' + j.id + ' · ' + j.op + ' · ' + j.w + '×' + j.h +
      ' · 已提交 ' + j.committed + '/' + j.total;
    $('pixelProgress').textContent = '已显示 ' + loaded + '/' + j.total + ' 块';
    $('canvasStatus').textContent = (imageError ? '输入图读取失败，正在重试。' : '') +
      (loaded < j.committed ? '正在读取已提交图块；读取失败会自动重试。' :
       '结果来自服务端已提交图块；棋盘格表示尚无结果像素。');
    renderTilePreview();
  }

  function renderTilePreview() {
    var t = selJobDetail && selJobDetail.tiles.find(function (tile) { return tile.idx === selTile; });
    $('tilePreview').hidden = !t;
    $('tileStorageLink').hidden = !t || !t.committed || t.state !== 'done';
    if (!t) return;
    if (t.committed && t.state === 'done') $('tileStorageLink').href = 'filesystem.html?job=' + selJob + '&tile=' + t.idx + '#p2';
    var before = $('tileBefore'), after = $('tileAfter');
    var scale = Math.min(240 / t.w, 160 / t.h, 2);
    before.width = after.width = Math.max(1, Math.round(t.w * scale));
    before.height = after.height = Math.max(1, Math.round(t.h * scale));
    checker(before.getContext('2d'), before.width, before.height);
    checker(after.getContext('2d'), after.width, after.height);
    if (baseImg && baseImgKey === String(selJob)) {
      before.getContext('2d').drawImage(baseImg, t.x, t.y, t.w, t.h, 0, 0, before.width, before.height);
    }
    var pixels = tileLoader.get(t);
    if (t.state === 'done' && t.committed && pixels && pixels.canvas) {
      after.getContext('2d').drawImage(pixels.canvas, 0, 0, after.width, after.height);
      $('tilePixelStatus').textContent = '已提交 · ' + t.w + '×' + t.h + ' · 第 ' + t.attempt + ' 次尝试';
    } else $('tilePixelStatus').textContent = t.committed ? '已提交，正在读取结果像素…' : '尚未提交，结果区域留空';
  }

  ['inputCanvas', 'tileCanvas'].forEach(function (id) {
    $(id).addEventListener('click', function (e) {
      var cv = $(id), r = cv.getBoundingClientRect();
      var px = (e.clientX - r.left) * cv.width / r.width;
      var py = (e.clientY - r.top) * cv.height / r.height;
      var t = tileRects.find(function (tile) {
        return px >= tile.x && px < tile.x + tile.w && py >= tile.y && py < tile.y + tile.h;
      });
      if (t) { selTile = t.idx; drawCanvas(); loadTileHistory(); }
    });
  });
  $('showGrid').addEventListener('change', drawCanvas);

  function loadTileHistory() {
    if (selJob === null || selTile === null) return;
    var id = selJob, tile = selTile, revision = viewRevision;
    var key = revision + ':' + id + ':' + tile;
    // Keep a slow request alive across polling ticks; do not starve it with newer requests.
    if (historyPending && historyPending.key === key) return;
    if (historyPending) historyPending.controller.abort();
    if (historySelection !== key) {
      historySelection = key;
      $('tileInfo').textContent = '作业 ' + id + ' · 图块 ' + tile;
      $('tileHistory').className = 'history empty';
      $('tileHistory').textContent = '正在加载执行历史…';
      $('historyStatus').textContent = '';
    }
    var request = ++historyRequest;
    var pending = { key: key, controller: new AbortController() };
    historyPending = pending;
    apiJSON('/api/history?job=' + id + '&tile=' + tile, { signal: pending.controller.signal }).then(function (h) {
      if (revision !== viewRevision || id !== selJob || tile !== selTile || request !== historyRequest) return;
      if (h.error) throw new Error(h.error);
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
          ' · 结束 ' + (a.end_ms ? fmtTime(a.end_ms) : '进行中') +
          ' · 耗时 ' + (a.end_ms ? (a.elapsed_ms === 0 ? '0 ms' : fmtMs(a.elapsed_ms)) :
            fmtMs(Math.max(0, Date.now() - a.dispatch_ms)) + '（进行中）') +
          (a.reason ? ' · 原因：' + esc(a.reason) : '') + '</div>' +
          '</div>';
      });
      if (!html) html = '<div class="muted">该图块还没有任何尝试记录。</div>';
      $('tileHistory').className = 'history';
      $('tileHistory').innerHTML = html;
      $('historyStatus').textContent = '随轮询自动更新 · 最近更新 ' + fmtTime(Date.now());
    }).catch(function (error) {
      if (revision !== viewRevision || id !== selJob || tile !== selTile || request !== historyRequest) return;
      $('historyStatus').textContent = '历史更新失败，保留当前内容，下一轮自动重试。';
    }).finally(function () {
      if (historyPending === pending) historyPending = null;
    });
  }

  /* ---------------- 交互：选作业 / 提交 / 管理 ---------------- */

  /* 选中一个作业：重置图块选择与底图缓存，清空历史面板，拉取详情并重绘画布。
     供「点击作业行」和「自动选中最新作业」共用。 */
  function selectJob(id) {
    if ($('timelineJobOnly').checked && selJob !== id) resetTimeline();
    resetCanvasView();
    selJob = id;
    selTile = null; selJobDetail = null;
    drawCanvas();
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
    if (e.target.closest('a')) return;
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
    if (!token) return;
    var revision = sessionRevision, request = ++submitRequest;
    var f = $('submitFile').files[0];
    if (!f) { $('submitMsg').textContent = '请先选择图像文件'; return; }
    var op = $('submitOp').value;
    var pr = $('submitPrio').value;
    $('submitMsg').textContent = '上传中…';
    f.arrayBuffer().then(function (buf) {
      if (!currentSession(revision) || request !== submitRequest) throw staleResponse();
      return api('/api/submit?op=' + op + '&priority=' + pr, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: buf
      });
    }).then(function (r) { return r.json(); }).then(function (j) {
      if (!currentSession(revision) || request !== submitRequest) return;
      if (j.error) { $('submitMsg').textContent = '提交失败：' + j.error; return; }
      $('submitMsg').textContent = '已提交，作业号 ' + j.job_id;
      selectJob(j.job_id);
      tick();
    }).catch(function (err) {
      if (currentSession(revision) && request === submitRequest) $('submitMsg').textContent = '提交失败：' + err;
    });
  });

  function adminCall(query, okMsg) {
    if (!token || me.role !== 'admin') return;
    var revision = sessionRevision, request = ++adminRequest;
    $('adminMsg').textContent = '执行中…';
    apiJSON('/api/admin?cmd=' + query).then(function (j) {
      if (!currentSession(revision)) return;
      if (!j.error && query.indexOf('restore&') === 0 && selJob !== null) selectJob(selJob);
      if (request === adminRequest) $('adminMsg').textContent = j.error ? ('失败：' + j.error) : (okMsg || j.msg || '完成');
      tick();
    }).catch(function (err) {
      if (currentSession(revision) && request === adminRequest) $('adminMsg').textContent = '失败：' + err;
    });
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
    var startupRevision = sessionRevision;
    apiJSON('/api/state').then(function () {
      if (currentSession(startupRevision)) showApp();
    }).catch(function () { if (currentSession(startupRevision)) logout(); });
  } else {
    logout();
  }
})();
