/* Filesystem 导航、作业上下文核验及真实观测页面生命周期。 */
(function (root) {
  'use strict';
  var PAGES = ['p1', 'p2', 'p3', 'p4'];
  function unsigned(value, allowZero) {
    if (value === null || !/^(0|[1-9]\d*)$/.test(value)) return null;
    var n = Number(value);
    return Number.isSafeInteger(n) && n <= 4294967295 && (allowZero || n > 0) ? n : null;
  }
  function parseRoute(search, hash) {
    var params = new URLSearchParams(search), job = unsigned(params.get('job'), false);
    var tile = unsigned(params.get('tile'), true), page = hash.replace(/^#/, '');
    var invalid = (params.has('job') && job === null) || (params.has('tile') && (tile === null || job === null));
    if (invalid) { job = null; tile = null; }
    return { page: PAGES.includes(page) ? page : (job !== null ? 'p2' : 'p1'), job: job, tile: tile, invalid: invalid };
  }
  function init(win, doc) {
    var token = win.localStorage.getItem('oslab_token') || '';
    var revision = 0;
    var p1 = root.FSOverviewPage ? root.FSOverviewPage.init(win, doc) : null;
    var workspace = root.FSWorkspace ? root.FSWorkspace.init(win, doc) : null;
    function showSession(text, login) {
      doc.getElementById('fsSession').textContent = text;
      doc.getElementById('fsLogin').hidden = !login;
    }
    function render() {
      var route = parseRoute(win.location.search, win.location.hash), version = ++revision;
      PAGES.forEach(function (page) {
        doc.getElementById('fs-' + page).hidden = route.page !== page;
        var link = doc.querySelector('[data-fs-page="' + page + '"]');
        if (route.page === page) link.setAttribute('aria-current', 'page'); else link.removeAttribute('aria-current');
      });
      if (p1) p1.visibility();
      if (workspace) workspace.activate(route);
      var context = doc.getElementById('fsContext'), status = doc.getElementById('fsContextStatus');
      context.hidden = route.job === null && !route.invalid;
      if (route.invalid) {
        doc.getElementById('fsContextLabel').textContent = '存储定位参数无效';
        status.textContent = '请从作业列表或已提交图块重新进入。'; return;
      }
      if (route.job === null) return;
      doc.getElementById('fsContextLabel').textContent = '作业 #' + route.job +
        (route.tile !== null ? ' · 图块 #' + route.tile : ' · 作业存储');
      if (!token) { status.textContent = '请先登录控制台；定位信息会保留在当前链接中。'; return; }
      status.textContent = '正在核对作业访问权限…';
      // 仅利用已存在的作业接口验证上下文；这是业务编号，不是文件/块地址协议。
      win.fetch('/api/job?id=' + route.job, { headers: { Authorization: 'Bearer ' + token } }).then(function (r) {
        if (!r.ok) throw new Error(r.status === 403 ? '无权查看该作业。' : r.status === 401 ? '登录已失效，请重新登录。' : '无法读取该作业。');
        return r.json();
      }).then(function (data) {
        if (version !== revision) return;
        if (!data.job || data.job.id !== route.job) throw new Error('作业返回信息无效。');
        if (route.tile !== null && (!Array.isArray(data.tiles) || !data.tiles.some(function (t) { return t.idx === route.tile; }))) throw new Error('作业中不存在该图块。');
        status.textContent = '已核对作业访问权限。管理员可在 P2 查看真实文件映射。';
      }).catch(function (error) { if (version === revision) status.textContent = error.message; });
    }
    doc.querySelectorAll('[data-fs-page]').forEach(function (link) {
      link.addEventListener('click', function (event) {
        event.preventDefault(); win.history.pushState(null, '', link.getAttribute('href')); render();
      });
    });
    win.addEventListener('popstate', render); win.addEventListener('hashchange', render);
    if (!token) showSession('未登录 · 仅查看页面框架', true);
    else win.fetch('/api/jobs', { headers: { Authorization: 'Bearer ' + token } }).then(function (r) {
      showSession(r.ok ? '已连接控制台会话' : '会话不可用，请重新登录', !r.ok);
    }).catch(function () { showSession('无法连接服务端', true); });
    if (root.CacheDemo) root.CacheDemo.init(doc);
    render();
  }
  var exported = { parseRoute: parseRoute, init: init };
  if (typeof module !== 'undefined' && module.exports) module.exports = exported;
  else { root.FilesystemView = exported; init(root, root.document); }
})(typeof window !== 'undefined' ? window : globalThis);
