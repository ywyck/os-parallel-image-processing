/* P1 / Schema 1. Allocation is not ownership. Generations remain strings. */
(function (root) {
  'use strict';
  var TYPES = ['superblock', 'inode_bitmap', 'block_bitmap', 'inode_table', 'data'];
  var NAMES = ['超级块', 'inode 位图', '块位图', 'inode 表', '数据区'];
  function number(n) { return Number.isSafeInteger(n) && n >= 0; }
  function requireValue(ok) { if (!ok) throw new Error('Schema 1 数据无效，已拒绝展示。'); }
  function envelope(d) {
    requireValue(d && d.schema_version === 1 && typeof d.mount_generation === 'string' && /^(0|[1-9]\d*)$/.test(d.mount_generation) &&
      (d.mount_generation.length < 20 || (d.mount_generation.length === 20 && d.mount_generation <= '18446744073709551615')));
    return d;
  }
  function overview(d) {
    envelope(d);
    ['block_size', 'total_blocks', 'inode_count', 'free_inodes', 'allocated_inodes', 'disk_bytes',
      'data_blocks', 'used_data_blocks', 'free_blocks', 'data_bytes', 'used_data_bytes', 'free_data_bytes'].forEach(function (k) { requireValue(number(d[k])); });
    requireValue(d.block_size > 0 && d.total_blocks > 0 && d.inode_count > 0 &&
      d.disk_bytes === d.block_size * d.total_blocks && d.data_bytes === d.data_blocks * d.block_size &&
      d.used_data_bytes === d.used_data_blocks * d.block_size && d.free_data_bytes === d.free_blocks * d.block_size &&
      d.used_data_blocks + d.free_blocks === d.data_blocks && d.allocated_inodes + d.free_inodes === d.inode_count &&
      Number.isFinite(d.data_utilization) && Math.abs(d.data_utilization - (d.data_blocks ? d.used_data_blocks / d.data_blocks : 0)) < 1e-9);
    var end = 0;
    requireValue(Array.isArray(d.regions) && d.regions.length === 5);
    d.regions.forEach(function (r, i) {
      requireValue(r.type === TYPES[i] && number(r.start_block) && number(r.block_count) &&
        r.start_block === end && r.byte_size === r.block_count * d.block_size);
      end += r.block_count;
    });
    requireValue(end === d.total_blocks && d.regions[4].block_count === d.data_blocks);
    return d;
  }
  function range(start, count, total) {
    requireValue(number(start) && number(count) && count > 0 && start <= 4294967295 && count <= 1048576 && start + count <= total);
    return { start: start, count: count, mode: count <= 4096 ? 'detail' : 'aggregate' };
  }
  function allocation(d, kind, query) {
    envelope(d);
    requireValue(d.kind === kind && d.mode === query.mode && d.start === query.start && d.count === query.count);
    function counts(b) { requireValue(number(b.allocated_count) && number(b.free_count) && b.allocated_count + b.free_count === b.count); }
    counts(d);
    if (d.mode === 'detail') {
      requireValue(d.count <= 4096 && Array.isArray(d.states) && d.states.length === d.count && d.states.every(function (s) { return s === 0 || s === 1; }));
      requireValue(d.states.reduce(function (a, b) { return a + b; }, 0) === d.allocated_count);
    } else {
      requireValue(Array.isArray(d.buckets) && d.buckets.length > 0 && d.buckets.length <= 512);
      var next = d.start, allocated = 0;
      d.buckets.forEach(function (b) {
        requireValue(b.start === next && number(b.count) && b.count > 0); counts(b);
        next += b.count; allocated += b.allocated_count;
      });
      requireValue(next === d.start + d.count && allocated === d.allocated_count);
    }
    return d;
  }
  function bytes(n) { return (n / 1048576).toLocaleString(undefined, { maximumFractionDigits: 3 }) + ' MiB'; }
  function create(options) {
    var state = { source: options.mock ? 'Mock 开发样例 · 非实时数据' : '实时接口', overview: null, blocks: null, inodes: null, blockDetail: null, inodeDetail: null, error: '', errors: {}, times: {} };
    var active = false, stopped = false, epoch = 0, busy = false, timer = null, controllers = new Set(), details = {};
    var schedule = options.schedule || function (fn, ms) { return setTimeout(fn, ms); };
    var cancel = options.cancel || clearTimeout;
    function publish() { options.onChange(state); }
    function clear() {
      epoch++; busy = false; details = {};
      controllers.forEach(function (c) { c.abort(); }); controllers.clear();
      state.overview = state.blocks = state.inodes = state.blockDetail = state.inodeDetail = null;
      state.errors = {}; state.times = {}; publish();
    }
    function later(ms) { if (active && !stopped) { cancel(timer); timer = schedule(refresh, ms); } }
    function fail(error) {
      if (error.status === 409 || error.generation) {
        clear(); state.error = '挂载已变化，旧快照已清除，正在重新加载。'; publish(); later(2000);
      } else if (error.status === 401 || error.status === 403) {
        clear(); stopped = true; cancel(timer);
        state.error = error.status === 403 ? '仅管理员可查看磁盘总览（403）。' : '登录已失效，请返回控制台登录（401）。'; publish();
      }
    }
    async function get(path, version, controller) {
      var c = controller || new AbortController(); controllers.add(c);
      try {
        var d;
        if (options.mock) d = await options.mock(path);
        else {
          var response = await options.fetch(path, { headers: { Authorization: 'Bearer ' + options.token }, signal: c.signal });
          if (!response.ok) { var error = new Error('接口请求失败（HTTP ' + response.status + '），未使用 Mock。'); error.status = response.status; throw error; }
          d = await response.json();
        }
        if (version !== epoch || !active) { var stale = new Error('旧响应'); stale.stale = true; throw stale; }
        envelope(d); return d;
      } finally { controllers.delete(c); }
    }
    function same(d, generation) { if (d.mount_generation !== generation) { var e = new Error('挂载变化'); e.generation = true; throw e; } }
    function url(kind, q, generation) {
      return '/api/fs/' + (kind === 'block' ? 'blocks' : 'inodes') + '?mode=' + q.mode + '&start=' + q.start + '&count=' + q.count +
        (q.mode === 'aggregate' ? '&buckets=256' : '') + '&generation=' + generation;
    }
    async function refresh() {
      if (!active || stopped || busy) return;
      busy = true; cancel(timer); var version = epoch;
      try {
        var d = overview(await get('/api/fs/overview', version));
        if (state.overview && state.overview.mount_generation !== d.mount_generation) {
          clear(); version = epoch; busy = true; state.error = '已清除旧挂载快照。';
        }
        state.overview = d; state.times.overview = Date.now(); state.error = ''; publish();
        await Promise.all(['block', 'inode'].map(async function (kind) {
          var key = kind === 'block' ? 'blocks' : 'inodes';
          var count = Math.min(kind === 'block' ? d.total_blocks : d.inode_count, 1048576);
          var q = { mode: 'aggregate', start: 0, count: count };
          try {
            var map = allocation(await get(url(kind, q, d.mount_generation), version), kind, q);
            same(map, d.mount_generation); state[key] = map; state.times[key] = Date.now(); delete state.errors[key]; publish();
          } catch (e) {
            if (version !== epoch || e.stale) return;
            state[key] = null; state.errors[key] = e.message; fail(e); publish();
          }
        }));
      } catch (e) {
        if (version !== epoch || e.stale) return;
        clear(); state.error = e.message; fail(e); publish(); later(2000);
      } finally { if (version === epoch) { busy = false; later(2000); } }
    }
    async function select(kind, start, count) {
      if (!active || stopped || !state.overview) return;
      var key = kind === 'block' ? 'blockDetail' : 'inodeDetail', version = epoch, d = state.overview;
      var q;
      try { q = range(start, count, kind === 'block' ? d.total_blocks : d.inode_count); }
      catch (e) { state.errors[key] = '范围无效：请输入盘内的整数区间，长度为 1–1048576。'; publish(); return; }
      if (details[key]) details[key].abort();
      // A per-selection identity also protects fetch implementations which ignore abort.
      var identity = new AbortController(); details[key] = identity;
      state[key] = null; state.errors[key] = '正在加载区间…'; publish();
      try {
        var map = allocation(await get(url(kind, q, d.mount_generation), version, identity), kind, q);
        if (details[key] !== identity) return;
        same(map, d.mount_generation); state[key] = map; state.times[key] = Date.now(); delete state.errors[key]; publish();
      } catch (e) {
        if (version !== epoch || e.stale || details[key] !== identity) return;
        state[key] = null; state.errors[key] = e.message; fail(e); publish();
      } finally { if (details[key] === identity) delete details[key]; }
    }
    return { state: state, refresh: refresh, select: select,
      activate: function (value) {
        if (active === value) return;
        active = value; cancel(timer);
        if (active) { stopped = false; refresh(); } else clear();
      }, retry: function () { stopped = false; clear(); refresh(); } };
  }
  function escape(s) { return String(s).replace(/[&<>"']/g, function (c) { return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]; }); }
  function mapHTML(d, kind) {
    if (!d) return '<p class="muted">尚无分配快照。</p>';
    var summary = '<p class="hint">[' + d.start + ', ' + (d.start + d.count) + ') · 已分配 ' + d.allocated_count + ' / ' + d.count +
      (d.mode === 'aggregate' ? ' · 每格为聚合桶，点击放大；大区间会继续细分。' : ' · 每格为一项，1 已分配，0 空闲。') + '</p>';
    var cells = d.mode === 'aggregate' ? d.buckets : d.states.map(function (s, i) { return { start: d.start + i, count: 1, allocated_count: s }; });
    return summary + '<div class="fs-allocation-map">' + cells.map(function (b) {
      var ratio = b.allocated_count / b.count, label = (kind === 'block' ? '物理块 ' : 'inode ') + b.start +
        (b.count > 1 ? '–' + (b.start + b.count - 1) : '') + ' · 已分配 ' + b.allocated_count + '/' + b.count;
      return '<button class="fs-map-cell" style="--fill:' + (ratio * 100).toFixed(4) + '%" title="' + label + '" aria-label="' + label +
        '" data-map-kind="' + kind + '" data-start="' + b.start + '" data-count="' + b.count + '">' +
        (b.count === 1 ? b.start : (ratio * 100).toFixed(1) + '%') + '</button>';
    }).join('') + '</div>';
  }
  var api = { create: create, overview: overview, allocation: allocation, range: range, bytes: bytes, mapHTML: mapHTML, TYPES: TYPES, NAMES: NAMES, escape: escape };
  if (typeof module === 'object' && module.exports) module.exports = api; else root.FSOverview = api;
})(typeof window !== 'undefined' ? window : globalThis);
