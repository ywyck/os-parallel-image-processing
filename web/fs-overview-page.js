(function (root) {
  'use strict';
  function mockSource(win) {
    // Explicit development mode only. The supplied freshly formatted sample has
    // allocated blocks 0..35 and inodes 0/1; it is never used as a live fallback.
    var loaded;
    return async function (path) {
      if (!loaded) loaded = Promise.all(['overview', 'blocks-aggregate', 'blocks-detail', 'inodes'].map(async function (name) {
        var r = await win.fetch('mock/p1/fs-' + name + '.json');
        if (!r.ok) throw new Error('无法读取开发 Mock 文件。'); return r.json();
      })).catch(function (error) { loaded = null; throw error; });
      var samples = await loaded, o = samples[0];
      root.FSOverview.overview(o);
      if (o.used_data_blocks !== 1 || o.regions[4].start_block !== 35 || samples[1].allocated_count !== 36 ||
          samples[3].allocated_count !== 2) throw new Error('开发 Mock 不再符合初始格式化样例，已停止派生区间。');
      if (path === '/api/fs/overview') return o;
      var u = new URL(path, win.location.href), kind = u.pathname.endsWith('inodes') ? 'inode' : 'block';
      var start = Number(u.searchParams.get('start')), count = Number(u.searchParams.get('count')), mode = u.searchParams.get('mode');
      var allocated = kind === 'inode' ? samples[3].allocated_count : samples[1].allocated_count;
      var used = Math.max(0, Math.min(start + count, allocated) - start);
      var result = { schema_version: 1, mount_generation: o.mount_generation, kind: kind, mode: mode,
        start: start, count: count, allocated_count: used, free_count: count - used };
      if (mode === 'detail') result.states = Array.from({ length: count }, function (_, i) { return start + i < allocated ? 1 : 0; });
      else {
        result.buckets = [];
        var width = Math.ceil(count / Number(u.searchParams.get('buckets')));
        for (var s = start; s < start + count; s += width) {
          var n = Math.min(width, start + count - s), a = Math.max(0, Math.min(s + n, allocated) - s);
          result.buckets.push({ start: s, count: n, allocated_count: a, free_count: n - a });
        }
      }
      return result;
    };
  }
  function init(win, doc) {
    var api = root.FSOverview, $ = function (id) { return doc.getElementById(id); };
    var mock = new URLSearchParams(win.location.search).get('fs_mock') === '1';
    var token = win.localStorage.getItem('oslab_token') || '';
    $('fsP1Source').textContent = mock ? 'Mock 开发样例 · 非实时数据' : '实时接口 · Schema 1 · 管理员专用';
    $('fsP1Source').className = mock ? 'fs-demo-badge' : 'fs-status';
    var controller = api.create({ token: token, fetch: win.fetch.bind(win), mock: mock ? mockSource(win) : null,
      onChange: function (s) {
        var o = s.overview;
        $('fsP1Status').textContent = s.error || (!o ? '等待加载磁盘快照。' :
          '挂载代次 ' + o.mount_generation + ' · 最近容量快照 ' + new Date(s.times.overview).toLocaleTimeString() + ' · 各接口独立采样，非跨接口原子快照。');
        $('fsP1Stats').innerHTML = !o ? '<div class="card">暂无容量数据</div>' : [
          ['整盘容量', api.bytes(o.disk_bytes), o.total_blocks + ' 个物理块，含管理区'],
          ['数据区使用率', (o.data_utilization * 100).toFixed(4) + '%', o.used_data_blocks + ' / ' + o.data_blocks + ' 个数据块'],
          ['数据区已用 / 空闲', api.bytes(o.used_data_bytes) + ' / ' + api.bytes(o.free_data_bytes), '数据区总容量 ' + api.bytes(o.data_bytes)],
          ['inode 已分配 / 总数', o.allocated_inodes + ' / ' + o.inode_count, '空闲 ' + o.free_inodes + ' · 含保留 inode 0 和根目录'],
          ['块大小', o.block_size.toLocaleString() + ' B', '管理区不计入数据区使用率']
        ].map(function (v) { return '<div class="card"><span>' + v[0] + '</span><strong>' + v[1] + '</strong><small>' + v[2] + '</small></div>'; }).join('');
        $('fsRegions').innerHTML = !o ? '<p class="muted">尚无布局快照。</p>' : '<div class="fs-region-strip">' + o.regions.map(function (r, i) {
          return '<span class="fs-region r' + i + '" style="flex-grow:' + r.block_count + '" title="' + api.NAMES[i] + ' · ' + r.block_count + ' 块"></span>';
        }).join('') + '</div><p class="hint">色带按物理块数量比例显示，极小区域有最小可见宽度；精确范围见下表。区间均为左闭右开。</p>' +
          '<div class="fs-table-scroll"><table><thead><tr><th>区域</th><th>物理块区间</th><th>块数</th><th>容量</th></tr></thead><tbody>' +
          o.regions.map(function (r, i) { return '<tr><td><i class="fs-region-key r' + i + '"></i>' + api.NAMES[i] + '</td><td>[' + r.start_block + ', ' +
            (r.start_block + r.block_count) + ')</td><td>' + r.block_count + '</td><td>' + api.bytes(r.byte_size) + '</td></tr>'; }).join('') + '</tbody></table></div>';
        ['blocks', 'inodes', 'blockDetail', 'inodeDetail'].forEach(function (key) {
          var kind = key.startsWith('inode') ? 'inode' : 'block';
          $(key + 'Status').textContent = s.errors[key] || (s[key] ?
            '快照时间 ' + new Date(s.times[key]).toLocaleTimeString() + (key.endsWith('Detail') ? ' · 按需查询；再次点击区间可刷新。' : ' · 页面可见时自动刷新。') : '');
          var html = api.mapHTML(s[key], kind), container = $(key + 'Map');
          if (container.innerHTML !== html) container.innerHTML = html;
        });
        ['block', 'inode'].forEach(function (kind) {
          $(kind + 'Zoom').disabled = !o;
          $(kind + 'Start').disabled = $(kind + 'Count').disabled = !o;
          if (o) $(kind + 'Start').max = (kind === 'block' ? o.total_blocks : o.inode_count) - 1;
        });
        $('fsP1Refresh').disabled = !mock && !token;
      }
    });
    $('fsP1Refresh').addEventListener('click', controller.retry);
    ['block', 'inode'].forEach(function (kind) {
      $(kind + 'Form').addEventListener('submit', function (event) {
        event.preventDefault();
        var a = $(kind + 'Start').value, b = $(kind + 'Count').value;
        controller.select(kind, /^\d+$/.test(a) ? Number(a) : NaN, /^\d+$/.test(b) ? Number(b) : NaN);
      });
    });
    $('fs-p1').addEventListener('click', function (event) {
      var button = event.target.closest('[data-map-kind]'); if (!button) return;
      var kind = button.getAttribute('data-map-kind'), start = Number(button.getAttribute('data-start')), count = Number(button.getAttribute('data-count'));
      $(kind + 'Start').value = start; $(kind + 'Count').value = count;
      controller.select(kind, start, count);
    });
    function visible() {
      var permitted = !!token || mock;
      controller.activate(permitted && !doc.hidden && !$('fs-p1').hidden);
      if (!permitted) $('fsP1Status').textContent = '请先返回控制台登录管理员账号。';
    }
    doc.addEventListener('visibilitychange', visible);
    win.addEventListener('pagehide', function () { controller.activate(false); });
    win.addEventListener('pageshow', visible);
    win.addEventListener('storage', function (event) {
      if (!mock && (event.key === 'oslab_token' || event.key === null) && win.localStorage.getItem('oslab_token') !== token) {
        token = ''; controller.activate(false);
        $('fsP1Status').textContent = '控制台会话已变化，旧快照已清除；请重新加载页面。';
      }
    });
    return { visibility: visible, controller: controller };
  }
  root.FSOverviewPage = { init: init };
})(typeof window !== 'undefined' ? window : globalThis);
