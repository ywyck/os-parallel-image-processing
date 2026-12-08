/* Queue order comes from the server snapshot, shared with dispatch. */
(function (root) {
  'use strict';
  function explanation(state) {
    var rule = state.policy === 'fifo' ? '按入队序号从小到大派发，忽略优先级。' :
      '高优先级优先；同级按入队序号从小到大派发。';
    return rule + (state.policy === 'preempt' ? '高优先级到达时可抢占普通图块。' :
      '非抢占：正在执行的图块继续运行，高优先级等待空闲进程。') +
      (state.paused ? '调度已暂停，恢复后按此顺序选择。' : '有空闲进程时按此顺序选择。') +
      '新作业、重试入队或策略切换会改变后续顺序。';
  }
  function html(state, admin) {
    var q = state.queue, items = q.items || [];
    var next = items.find(function (e) { return e.next; });
    var target = next ? '作业 ' + next.job_id + ' · 图块 ' + next.tile_idx :
      q.next_hidden ? '其他用户的任务（详情不可见）' : '无待派发图块';
    var body = '<p class="queue-next"><strong>下一派发对象：</strong>' +
      (q.available === false ? '队列快照暂不可用' : target) + '</p>' +
      '<p class="hint">' + explanation(state) + '</p>' +
      '<p class="hint">' + (admin ? '全部待派发图块' : '仅列出我的待派发图块；数量统计为全局') +
      ' · 当前可见 ' + items.length + ' 项。入队序号在重试时重新分配。' +
      ' <a href="#timelineTitle">查看执行时间线</a>：同一 PID 的前一区间结束后，才开始下一个图块。</p>';
    if (!items.length) return body + '<p class="muted">暂无可见的待派发图块。</p>';
    return body + '<div class="queue-scroll"><table class="queue-table"><thead><tr>' +
      '<th>可见顺序</th><th>图块</th><th>优先级</th><th>入队序号</th></tr></thead><tbody>' +
      items.map(function (e, i) {
        return '<tr' + (e.next ? ' class="queue-first"' : '') + '><td>' + (i + 1) +
          (e.next ? ' · 下一项' : '') + '</td><td><button class="ghost" data-queue-job="' +
          e.job_id + '" data-queue-tile="' + e.tile_idx + '">J' + e.job_id + ' · T' + e.tile_idx +
          '</button></td><td>' + (e.priority ? '高' : '普通') + '</td><td>' + e.enqueue_seq + '</td></tr>';
      }).join('') + '</tbody></table></div>';
  }
  var api = { html: html, explanation: explanation };
  if (typeof module === 'object' && module.exports) module.exports = api;
  else root.QueueView = api;
})(typeof globalThis !== 'undefined' ? globalThis : this);
