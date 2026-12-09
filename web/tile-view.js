/* 将 /api/tile 的原始灰度/RGB 字节解码成可绘制的像素。 */
(function (root) {
  'use strict';
  function decodeTile(bytes, width, height, channels) {
    if (!Number.isSafeInteger(width) || !Number.isSafeInteger(height) || width <= 0 || height <= 0 ||
        (channels !== 1 && channels !== 3) || bytes.length !== width * height * channels) {
      throw new Error('图块像素长度或格式不正确');
    }
    var rgba = new Uint8ClampedArray(width * height * 4);
    for (var i = 0, n = width * height; i < n; i++) {
      rgba[i * 4] = bytes[i * channels];
      rgba[i * 4 + 1] = bytes[i * channels + (channels === 3 ? 1 : 0)];
      rgba[i * 4 + 2] = bytes[i * channels + (channels === 3 ? 2 : 0)];
      rgba[i * 4 + 3] = 255;
    }
    return rgba;
  }

  function createTileLoader(request, onChange) {
    var generation = 0, active = 0, queue = [], entries = new Map(), controller = new AbortController();
    function reset() {
      generation++;
      controller.abort();
      controller = new AbortController();
      active = 0;
      queue = [];
      entries = new Map();
    }
    function key(t) { return t.idx + ':' + t.attempt + ':' + t.crc; }
    function pump() {
      while (active < 4 && queue.length) {
        (function (task) {
          active++;
          Promise.resolve().then(function () {
            if (task.generation !== generation) throw new Error('旧作业');
            return request('/api/tile?job=' + task.job + '&idx=' + task.tile.idx,
                           { signal: task.signal });
          }).then(function (r) {
            if (!r.ok) throw new Error('图块读取失败 (' + r.status + ')');
            var w = Number(r.headers.get('X-Tile-W'));
            var h = Number(r.headers.get('X-Tile-H'));
            var ch = Number(r.headers.get('X-Tile-Channels'));
            if (w !== task.tile.w || h !== task.tile.h) throw new Error('图块尺寸不匹配');
            return r.arrayBuffer().then(function (b) {
              return { width: w, height: h, rgba: decodeTile(new Uint8Array(b), w, h, ch) };
            });
          }).then(function (pixels) {
            if (task.generation !== generation) return;
            entries.set(task.key, { pixels: pixels });
            onChange(task.tile, pixels);
          }).catch(function () {
            if (task.generation === generation) entries.delete(task.key); // 下一轮轮询重试
          }).finally(function () {
            if (task.generation === generation) active--;
            pump();
          });
        })(queue.shift());
      }
    }
    return {
      reset: reset,
      update: function (job, tiles) {
        tiles.forEach(function (t) {
          if (t.state !== 'done' || !t.committed || entries.has(key(t))) return;
          var k = key(t);
          entries.set(k, { pending: true });
          queue.push({ job: job, tile: t, key: k, generation: generation, signal: controller.signal });
        });
        pump();
      },
      get: function (t) { var entry = entries.get(key(t)); return entry && entry.pixels; }
    };
  }
  var exported = { decodeTile: decodeTile, createTileLoader: createTileLoader };
  if (typeof module !== 'undefined' && module.exports) module.exports = exported;
  else root.TileView = exported;
})(typeof window !== 'undefined' ? window : globalThis);
