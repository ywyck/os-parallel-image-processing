/* Pure teaching simulation: no server requests or real cache mutation. */
(function(root){
  'use strict';
  function simulate(sequence,capacity,policy){
    if(!Number.isInteger(capacity)||capacity<1||capacity>128)throw new Error('容量应为 1–128。');
    if(!['LRU','FIFO'].includes(policy))throw new Error('未知算法');
    let queue=[],hits=0;
    return sequence.map(value=>{
      const hit=queue.includes(value);let evicted=null;
      if(hit){hits++;if(policy==='LRU')queue.splice(queue.indexOf(value),1);}
      else if(queue.length===capacity)evicted=queue.pop();
      if(!hit||policy==='LRU')queue.unshift(value);
      return {value,hit,evicted,queue:queue.slice(),hits};
    });
  }
  function init(doc){
    const $=id=>doc.getElementById(id),panel=$('cacheDemo');if(!panel)return;
    panel.setAttribute('data-source','teaching-only');let steps=0,lru=[],fifo=[];
    function render(){
      $('cacheDemoStatus').textContent='已执行 '+steps+' / '+lru.length+' 步 · 队列左端为最近使用 / 最新进入';
      $('demoStep').disabled=$('demoRun').disabled=steps>=lru.length;
      $('cacheDemoResult').innerHTML='<table><thead><tr><th>步骤 / 访问</th><th>LRU · 命中 / 淘汰 / 队列</th><th>FIFO · 命中 / 淘汰 / 队列</th></tr></thead><tbody>'+lru.slice(0,steps).map((a,i)=>{
        const cell=v=>(v.hit?'命中':'缺页')+' / '+(v.evicted===null?'无淘汰':v.evicted)+' / ['+v.queue.join(', ')+']';
        return '<tr><td>'+(i+1)+' / '+a.value+'</td><td>'+cell(a)+'</td><td>'+cell(fifo[i])+'</td></tr>';
      }).join('')+'</tbody></table>'+(steps?'<p>LRU 命中率 '+(lru[steps-1].hits/steps*100).toFixed(2)+'% · FIFO 命中率 '+(fifo[steps-1].hits/steps*100).toFixed(2)+'%</p>':'');
    }
    function reset(){
      try{
        const raw=$('demoSequence').value.trim().split(/[\s,]+/);
        if(!raw.length||raw.length>1000||raw.some(v=>!/^\d+$/.test(v)||!Number.isSafeInteger(Number(v))))throw new Error('输入 1–1000 个非负安全整数块号。');
        const sequence=raw.map(Number),capacity=Number($('demoCapacity').value);
        lru=simulate(sequence,capacity,'LRU');fifo=simulate(sequence,capacity,'FIFO');steps=0;render();
      }catch(error){lru=[];fifo=[];steps=0;$('cacheDemoResult').textContent='';$('cacheDemoStatus').textContent=error.message;$('demoStep').disabled=$('demoRun').disabled=true;}
    }
    $('cacheDemoForm').addEventListener('submit',e=>{e.preventDefault();reset();});
    $('demoStep').addEventListener('click',()=>{steps=Math.min(steps+1,lru.length);render();});
    $('demoRun').addEventListener('click',()=>{steps=lru.length;render();});reset();
  }
  const api={init,simulate};if(typeof module!=='undefined'&&module.exports)module.exports=api;else root.CacheDemo=api;
})(typeof window!=='undefined'?window:globalThis);
