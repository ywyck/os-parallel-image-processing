const {test}=require('node:test');
const assert=require('node:assert/strict');
const {interval,init,esc}=require('../web/fs-workspace.js');
const {simulate}=require('../web/cache-demo.js');
const snapshot=require('../docs/mock/fs-cache.json');
test('缓存区间按 BigInt 差分，拒绝代次变更、回退和重复快照',()=>{
  const a={...snapshot,hits:'90071992547409930',misses:'90071992547409930'};
  const b={...a,snapshot_ms:a.snapshot_ms+1000,hits:'90071992547409933',misses:'90071992547409931',backend_reads:'31'};
  assert.equal(interval(a,b).hit_rate,.75);assert.equal(interval(a,b).reads,'4');
  assert.equal(interval(a,{...b,stats_generation:'2'}),null);
  assert.equal(interval(a,{...b,mount_generation:'2'}),null);
  assert.equal(interval(a,{...b,hits:'1'}),null);assert.equal(interval(a,a),null);
  assert.equal(interval(a,{...a,snapshot_ms:a.snapshot_ms+1}).hit_rate,null);
});
test('相同序列区分 LRU 与 FIFO，零号块和独立队列不混淆',()=>{
  const seq=[0,1,0,2,0],lru=simulate(seq,2,'LRU'),fifo=simulate(seq,2,'FIFO');
  assert.equal(lru.at(-1).hits,2);assert.equal(fifo.at(-1).hits,1);
  assert.equal(lru[3].evicted,1);assert.equal(fifo[3].evicted,0);
  assert.deepEqual(seq,[0,1,0,2,0]);assert.deepEqual(lru[0].queue,[0]);
  assert.throws(()=>simulate(seq,0,'LRU'));assert.throws(()=>simulate(seq,2,'random'));
});
test('路径及目录名转义 HTML 属性',()=>assert.equal(esc('<a "x">&'), '&lt;a &quot;x&quot;&gt;&amp;'));
function fixture(){
  const elements=new Map(),pending=[],events={},timers=new Map();let tid=0;
  const el=id=>{if(!elements.has(id))elements.set(id,{value:id==='fsPath'?'/':'',checked:false,disabled:false,hidden:false,textContent:'',innerHTML:'',events:{},addEventListener(k,fn){this.events[k]=fn;}});return elements.get(id);};
  const doc={hidden:false,getElementById:el,addEventListener(k,f){events[k]=f;}};
  const win={localStorage:{getItem:()=> 'session'},location:{hash:''},addEventListener(k,f){events[k]=f;},
    setTimeout(fn,ms){const id=++tid;timers.set(id,{fn,ms});return id;},clearTimeout(id){timers.delete(id);},
    fetch(path,options){return new Promise(resolve=>pending.push({path,options,resolve}));}};
  return {win,doc,el,pending,events,timers};
}
const flush=()=>new Promise(r=>setImmediate(r));
test('页面切换丢弃旧文件响应；缓存轮询不重叠，隐藏页停止请求',async()=>{
  const f=fixture(),api=init(f.win,f.doc);api.activate({page:'p2',job:null,invalid:false});
  const old=f.pending[0];api.activate({page:'p3',job:null});
  assert.equal(old.options.signal.aborted,true);
  old.resolve({ok:true,json:async()=>({schema_version:1,path:'/stale'})});await flush();
  assert.equal(f.el('fsPath').value,'/');
  assert.equal(f.pending.length,2);assert.equal([...f.timers.values()].filter(t=>t.ms===1000).length,0);
  f.pending[1].resolve({ok:true,json:async()=>snapshot});await flush();
  assert.equal([...f.timers.values()].filter(t=>t.ms===1000).length,1);
  f.doc.hidden=true;f.events.visibilitychange();assert.equal(f.timers.size,0);
});
test('会话切换立即清除数据，延迟缓存响应不能恢复旧账号视图',async()=>{
  const f=fixture(),api=init(f.win,f.doc);api.activate({page:'p3',job:null});
  f.win.localStorage.getItem=()=> 'new-session';f.events.storage({key:'oslab_token'});
  f.pending[0].resolve({ok:true,json:async()=>snapshot});await flush();
  assert.equal(f.el('cacheStats').innerHTML,'');assert.equal(f.timers.size,0);
  assert.match(f.el('cacheStatus').textContent,/会话已变化/);
});
