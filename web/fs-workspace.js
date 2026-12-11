(function (root) {
  'use strict';
  function esc(s) { return String(s == null ? '—' : s).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c])); }
  function ratio(n) { return n == null ? '暂无读样本' : (n * 100).toFixed(2) + '%'; }
  function interval(a, b) {
    if (!a || a.mount_generation !== b.mount_generation || a.stats_generation !== b.stats_generation || b.snapshot_ms <= a.snapshot_ms) return null;
    const fields = ['hits','misses','evictions','backend_reads','backend_writes'];
    const d = {};
    for (const k of fields) { d[k] = BigInt(b[k]) - BigInt(a[k]); if (d[k] < 0n) return null; }
    const reads = d.hits + d.misses;
    return { hit_rate: reads ? Number(d.hits * 1000000n / reads) / 1000000 : null,
      reads: reads.toString(), backend_reads: d.backend_reads.toString(), backend_writes: d.backend_writes.toString(),
      evictions: d.evictions.toString(), ms: b.snapshot_ms - a.snapshot_ms };
  }
  function init(win, doc) {
    const $ = id => doc.getElementById(id);
    let token = win.localStorage.getItem('oslab_token') || '', page = '', epoch = 0, timer = null;
    let object = null, directory = '/', next = 0, rows = [], previous = null, samples = [], checkBusy = false;
    const controllers = new Set();
    const stale = () => Object.assign(new Error('请求已过期'), { stale: true });
    function valid(e) { return token && e === epoch && !doc.hidden && page; }
    function clear() {
      object = null; previous = null; samples = []; rows = [];
      for (const id of ['fsDirectory','fsInode','fsDirect','fsIndex','fsMapping','cacheStats','cacheQueue','cacheClasses','cacheTrend','cacheIntervals']) $(id).textContent = '';
      $('checkBefore').textContent = '尚无检查报告'; $('checkAfter').textContent = '尚未执行修复';
      $('checkBackup').textContent = ''; $('fsDirectoryMore').hidden = true;
      $('fsPath').value='/'; $('fsDirectoryPath').textContent=''; $('cacheQueueNote').textContent='';
      $('fsOffset').value='0'; $('fsRepairConsent').checked=false; $('fsRepair').disabled=true;
    }
    function cancel() { ++epoch; win.clearTimeout(timer); timer = null; controllers.forEach(c => c.abort()); controllers.clear(); }
    async function request(path, e, method) {
      if (!valid(e)) throw stale();
      const c = new AbortController(); controllers.add(c);
      const timeout = win.setTimeout(() => c.abort(), 30000);
      try {
        const r = await win.fetch(path, { method: method || 'GET', headers: { Authorization: 'Bearer ' + token }, signal: c.signal });
        const data = await r.json();
        if (!valid(e)) throw stale();
        if (!r.ok) {
          if ([401,403,409].includes(r.status)) clear();
          if ([401,403].includes(r.status)) { cancel(); token = ''; }
          throw Object.assign(new Error('HTTP ' + r.status + ' · ' + (data.error || '请求失败') + (r.status === 409 ? '；请重新打开路径或重试。' : '')), { currentHttp: true });
        }
        if (path.startsWith('/api/fs/') && data.schema_version !== 1) throw new Error('不支持的文件系统协议');
        return data;
      } catch (error) {
        if (!valid(e) && !error.currentHttp) throw stale();
        if (error.name === 'AbortError') throw new Error('请求超时，请重试；维护操作可能仍在服务端执行。');
        throw error;
      } finally { controllers.delete(c); win.clearTimeout(timeout); }
    }
    function fail(id, error) { if (!error.stale && error.name !== 'AbortError') $(id).textContent = error.message; }
    function query(route, params) { return '/api/fs/' + route + '?' + new URLSearchParams(params).toString(); }
    function identity() { return { path: object.path, generation: object.mount_generation, inode: object.inode, inode_generation: object.inode_generation }; }
    function table(headers, data) { return '<table><thead><tr>' + headers.map(h => '<th>' + esc(h) + '</th>').join('') + '</tr></thead><tbody>' + data.map(row => '<tr>' + row.map(cell => '<td>' + cell + '</td>').join('') + '</tr>').join('') + '</tbody></table>'; }
    function block(n) { return n == null ? '未分配' : '<button type="button" data-physical="' + n + '">块 ' + n + '</button>'; }
    function showInode(o) {
      const fields = [['路径',o.path],['inode / 代次',o.inode + ' / ' + o.inode_generation],['挂载代次',o.mount_generation],['类型',o.type],['大小',o.size_bytes + ' B'],['逻辑块',o.logical_blocks],['链接数',o.nlink],['提交标记',o.commit_flag],['存储 CRC32',o.checksum],['数据 / 索引 / 总分配块',[o.allocated_data_blocks,o.allocated_index_blocks,o.allocated_total_blocks].map(x => x == null ? '未统计' : x).join(' / ')],['修改时间',new Date(o.mtime * 1000).toLocaleString()]];
      $('fsInode').innerHTML = '<dl class="fs-properties">' + fields.map(([k,v]) => '<dt>' + esc(k) + '</dt><dd>' + esc(v) + '</dd>').join('') + '</dl>';
      $('fsDirect').innerHTML = '<p>12 个直接指针</p>' + o.direct.map((n,i) => '<span class="fs-pointer">' + i + ' → ' + block(n) + '</span>').join('') + '<p>一级根 ' + block(o.indirect) + ' · 二级根 ' + block(o.dindirect) + '</p>';
    }
    async function list(path, start, e) {
      const d = await request(query('directory', { path, start, limit: 64, generation: object.mount_generation }), e);
      if (start === 0) rows = [];
      rows = rows.concat(d.entries); directory = d.path; next = d.next_start;
      $('fsDirectoryPath').textContent = d.path + ' · 已扫描 ' + next + '/' + d.total_slots + ' 个目录槽';
      $('fsDirectory').innerHTML = rows.length ? table(['名称','类型','inode'], rows.map(v => {
        const p = (d.path === '/' ? '' : d.path) + '/' + v.name;
        return ['<button type="button" data-path="' + esc(p) + '">' + esc(v.name) + '</button>',esc(v.type),esc(v.inode)];
      })) : '<p class="hint">此页无有效目录项。</p>';
      $('fsDirectoryMore').hidden = !d.has_more;
    }
    async function open(path) {
      if (!token) { $('filesStatus').textContent='请重新加载页面并登录管理员账号。'; return; }
      cancel(); const e = epoch; object = null;
      for (const id of ['fsInode','fsDirect','fsIndex','fsMapping','fsDirectory']) $(id).textContent = '';
      $('fsDirectoryPath').textContent='';
      $('fsDirectoryMore').hidden = true; $('fsDirectoryMore').disabled = false; $('filesStatus').textContent = '正在读取真实文件系统…';
      try {
        object = await request(query('inode',{path,include_counts:$('fsCounts').checked ? 1 : 0}),e);
        $('fsPath').value = object.path; showInode(object);
        const parent = object.path.slice(0,object.path.lastIndexOf('/')) || '/';
        await list(object.type === 'directory' ? object.path : parent,0,e);
        $('filesStatus').textContent = '已加载 · 各接口独立采样 · ' + new Date().toLocaleTimeString();
      } catch (error) { fail('filesStatus',error); }
    }
    async function enterFiles(route) {
      if (route.invalid) { $('filesStatus').textContent = '存储定位参数无效。'; return; }
      if (route.job !== null) {
        const e = epoch;
        try {
          const p = { job: route.job }; if (route.tile !== null) p.tile = route.tile;
          const d = await request(query('job-storage',p),e); await open(d.path);
        } catch (error) { fail('filesStatus',error); }
      } else await open($('fsPath').value || '/');
    }
    async function index() {
      if (!object) return;
      $('fsIndex').textContent='正在读取索引…';
      const e=epoch;
      try {
        const p = Object.assign(identity(),{level:$('fsIndexLevel').value,start:$('fsIndexStart').value,count:$('fsIndexCount').value});
        if (p.level === 'double_child') p.child=$('fsIndexChild').value;
        const d=await request(query('index',p),e);
        $('fsIndex').innerHTML='<p>'+esc(d.level)+' · 索引块 '+block(d.index_block)+' · '+esc(d.start)+'–'+esc(d.start+d.count)+' / '+esc(d.total_entries)+'</p>' + table(['索引项','目标类型','真实目标块'],d.entries.map(v=>[esc(v.entry),esc(v.target_kind),block(v.target_block)]));
      } catch(error) { fail('filesStatus',error); }
    }
    async function mapping() {
      if (!object) return;
      $('fsMapping').textContent='正在转换地址…';
      try {
        const value=$('fsOffset').value;
        if (!/^\d+$/.test(value) || BigInt(value)>18446744073709551615n) throw new Error('字节偏移必须为 uint64 十进制整数。');
        const d=await request(query('mapping',Object.assign(identity(),{offset:value})),epoch);
        $('fsMapping').innerHTML=table(['逻辑块','块内偏移','寻址方式','索引路径','物理块'],d.mappings.map(v=>[esc(v.logical_block),esc(v.offset_in_block),esc(v.addressing),v.index_path.map(s=>block(s.index_block)+' ['+esc(s.entry)+']').join(' → ') || '直接',block(v.physical_block)]));
      } catch(error) { fail('filesStatus',error); }
    }
    function cacheView(d) {
      const current=interval(previous,d);
      if (!current) samples=[]; else samples.push(current);
      samples=samples.slice(-60); previous=d;
      const stats=[['容量 / 已用',d.capacity+' / '+d.used],['累计读命中率',ratio(d.hit_rate)],['区间读命中率',current?ratio(current.hit_rate):'建立基线'],['后端读 / 写',d.backend_reads+' / '+d.backend_writes],['淘汰数',d.evictions],['读 / 写错误',d.read_errors+' / '+d.write_errors]];
      $('cacheStats').innerHTML=stats.map(([k,v])=>'<div class="card"><span>'+esc(k)+'</span><strong>'+esc(v)+'</strong></div>').join('');
      $('cacheQueue').innerHTML='<span>MRU</span>'+d.queue.head.map(block).join('')+(d.queue.omitted?'<span>…省略 '+d.queue.omitted+' 项…</span>':'')+d.queue.tail.map(block).join('')+'<span>LRU</span>';
      $('cacheQueueNote').textContent=d.enabled?'LRU · 写穿透 / 写分配 · 队列共 '+d.queue.total+' 项；窗口消失不等于淘汰。':'缓存已关闭；本页不会以 Mock 替代真实数据。';
      $('cacheClasses').innerHTML=table(['类别','读取','命中','未命中','读命中率'],Object.entries(d.classes).map(([k,v])=>[esc(k),esc(v.reads),esc(v.hits),esc(v.misses),esc(ratio(v.hit_rate))]));
      const points=samples.map((v,i)=>v.hit_rate==null?'':((i+1)*10)+','+(100-v.hit_rate*100)).filter(Boolean);
      $('cacheTrend').innerHTML='<svg viewBox="0 0 620 110" role="img" aria-label="最近区间读命中率，纵轴 0 到 100 百分比"><path d="M0 0V100H620" fill="none" stroke="#9aa9bb"/>'+samples.map((v,i)=>v.hit_rate==null?'':'<circle cx="'+((i+1)*10)+'" cy="'+(100-v.hit_rate*100)+'" r="2" fill="#367bc5"/>').join('')+'<polyline points="'+points.join(' ')+'" fill="none" stroke="#367bc5" stroke-width="2"/></svg>';
      $('cacheIntervals').innerHTML=table(['最近区间 ms','读命中率','后端读','后端写','淘汰'],samples.slice(-8).reverse().map(v=>[esc(v.ms),esc(ratio(v.hit_rate)),esc(v.backend_reads),esc(v.backend_writes),esc(v.evictions)]));
      $('cacheStatus').textContent='挂载 '+d.mount_generation+' · 统计代次 '+d.stats_generation+' · '+new Date().toLocaleTimeString();
    }
    async function poll() {
      const e=epoch;
      try { cacheView(await request('/api/fs/cache?head_limit=16&tail_limit=16',e)); }
      catch(error) { fail('cacheStatus',error); }
      if (valid(e) && page==='p3') timer=win.setTimeout(poll,1000);
    }
    async function check(repair) {
      if (!token) { $('checkStatus').textContent='请重新加载页面并登录管理员账号。'; return; }
      if (checkBusy || (repair && !$('fsRepairConsent').checked)) return;
      checkBusy=true; $('fsCheck').disabled=$('fsRepair').disabled=true;
      $('checkStatus').textContent=repair?'正在备份镜像并检查修复…':'正在运行磁盘一致性检查…';
      const e=epoch;
      try {
        const d=await request('/api/fs/check?action='+(repair?'repair':'check'),e,'POST');
        $('checkBefore').textContent='发现 '+d.before_errors+' 个问题\n'+(d.before_report || '检查通过');
        $('checkAfter').textContent=d.repair?'剩余 '+d.remaining_errors+' 个问题\n'+(d.after_report || '检查通过'):'尚未执行修复';
        $('checkBackup').textContent=d.backup_path?'修复前备份：'+d.backup_path:'';
        $('checkStatus').textContent=(d.clean?'检查通过':'仍存在一致性问题，请查看报告')+' · '+new Date(d.checked_ms).toLocaleString();
      } catch(error) { fail('checkStatus',error); }
      finally { checkBusy=false; if (valid(e)) { $('fsCheck').disabled=false; $('fsRepair').disabled=!$('fsRepairConsent').checked; } }
    }
    $('fsPathForm').addEventListener('submit',e=>{e.preventDefault();open($('fsPath').value);});
    $('fsParent').addEventListener('click',()=>open(($('fsPath').value || '/').slice(0,($('fsPath').value || '/').lastIndexOf('/')) || '/'));
    $('fsCounts').addEventListener('change',()=>open($('fsPath').value));
    $('fsDirectoryMore').addEventListener('click',async()=>{const e=epoch;$('fsDirectoryMore').disabled=true;try {await list(directory,next,e);}catch(error){fail('filesStatus',error);}finally{if(valid(e))$('fsDirectoryMore').disabled=false;}});
    $('fs-p2').addEventListener('click',e=>{const button=e.target.closest('[data-path]');if(button)open(button.dataset.path);});
    $('fsIndexForm').addEventListener('submit',e=>{e.preventDefault();index();});
    $('fsMappingForm').addEventListener('submit',e=>{e.preventDefault();mapping();});
    doc.addEventListener('click',e=>{const button=e.target.closest('[data-physical]');if(!button)return;
      const target=button.dataset.physical;win.location.hash='p1';
      let tries=0;function focus(){if(page!=='p1'||!token)return;if($('blockZoom').disabled){if(++tries<100)win.setTimeout(focus,50);return;}
        $('blockStart').value=target;$('blockCount').value='1';$('blockForm').requestSubmit();}
      win.setTimeout(focus,50);
    });
    $('fsCacheForm').addEventListener('submit',async e=>{e.preventDefault();const v=$('fsCacheCapacity').value;
      if(!/^\d+$/.test(v)||Number(v)>65536)return;
      const current=epoch;try{await request('/api/admin?cmd=cache&blocks='+v,current,'POST');previous=null;}catch(error){fail('cacheStatus',error);}
    });
    $('fsCheck').addEventListener('click',()=>check(false));$('fsRepair').addEventListener('click',()=>check(true));
    $('fsRepairConsent').addEventListener('change',()=>{$('fsRepair').disabled=checkBusy || !$('fsRepairConsent').checked || !token;});
    let lastRoute=null;
    function activate(route) {
      lastRoute=route; cancel(); page=doc.hidden?'':route.page;
      if (!token) { clear(); ['filesStatus','cacheStatus','checkStatus'].forEach(id=>{$(id).textContent='请先在控制台登录管理员账号。';}); }
      $('fsCheck').disabled=!token || checkBusy;$('fsRepair').disabled=!token || checkBusy || !$('fsRepairConsent').checked;
      if(!token || !page)return;
      if(page==='p2')enterFiles(route);
      if(page==='p3'){previous=null;samples=[];poll();}
    }
    doc.addEventListener('visibilitychange',()=>{if(lastRoute)activate(lastRoute);});
    win.addEventListener('pagehide',()=>{cancel();page='';});
    win.addEventListener('pageshow',()=>{if(lastRoute)activate(lastRoute);});
    win.addEventListener('storage',e=>{if((e.key==='oslab_token'||e.key===null)&&win.localStorage.getItem('oslab_token')!==token){token='';cancel();clear();page='';['filesStatus','cacheStatus','checkStatus'].forEach(id=>{$(id).textContent='登录会话已变化，请重新加载页面。';});}});
    return {activate};
  }
  const api={init,interval,esc};
  if(typeof module!=='undefined'&&module.exports)module.exports=api;else root.FSWorkspace=api;
})(typeof window!=='undefined'?window:globalThis);
