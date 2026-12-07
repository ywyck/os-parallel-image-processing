#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
并行图像处理系统 - 最小可运行原型
用途：直观演示 图块切分 / 4 进程并行 / 优先级调度 / 故障检测与恢复
运行：python os_demo.py   然后浏览器打开 http://127.0.0.1:8765
说明：这是概念验证原型，核心用 Python；正式提交仍需按任务书用 C/C++ 与自建文件系统。
"""
import os, sys, time, json, base64, io, threading, queue as tqueue
import multiprocessing as mp
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from PIL import Image

BASE = os.path.dirname(os.path.abspath(__file__))
COLS, ROWS = 4, 3
DEMO_DELAY = [0.35]
ctx = mp.get_context('spawn')
task_q = None
result_q = None
procs = {}
state = {
    'jobs': {}, 'tiles': {}, 'workers': {}, 'high': [], 'normal': [],
    'events': [], 'results': {}, 'current': None, 'fails': 0, 'src': {},
}
lock = threading.RLock()
seq = [0]

def now():
    return time.strftime('%H:%M:%S')

def emit(t, detail):
    with lock:
        state['events'].insert(0, {'t': now(), 'type': t, 'detail': detail})
        del state['events'][60:]

def make_test_image(w=512, h=384):
    img = Image.new('RGB', (w, h))
    p = img.load()
    for y in range(h):
        for x in range(w):
            v = int(255 * x / w)
            g = int(255 * y / h)
            if (x // 32 + y // 32) % 2 == 0:
                v, g = 255 - v, 255 - g
            p[x, y] = (v, g, 128)
    return img

def getpx(flat, PW, x, y, ch):
    return flat[(y * PW + x) * 3 + ch]

def process(op, flat, PW, PH, halo, w, h):
    out = []
    for y in range(halo, halo + h):
        for x in range(halo, halo + w):
            if op == 'gray':
                v = int(0.299 * getpx(flat, PW, x, y, 0) + 0.587 * getpx(flat, PW, x, y, 1) + 0.114 * getpx(flat, PW, x, y, 2))
                out.extend([v, v, v])
            elif op == 'invert':
                out.extend([255 - getpx(flat, PW, x, y, c) for c in range(3)])
            elif op == 'blur':
                acc = [0, 0, 0]
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        for c in range(3):
                            acc[c] += getpx(flat, PW, x + dx, y + dy, c)
                out.extend([a // 9 for a in acc])
            else:
                out.extend([getpx(flat, PW, x, y, c) for c in range(3)])
    return out

def worker_loop(slot, tq, rq, delay):
    while True:
        task = tq.get()
        if task is None:
            return
        jid, tid, attempt, op, w, h, halo, px = task
        time.sleep(delay[0] if isinstance(delay, list) else delay)
        try:
            res = process(op, px, w + 2 * halo, h + 2 * halo, halo, w, h)
            rq.put({'ok': True, 'jid': jid, 'tid': tid, 'attempt': attempt, 'px': res, 'w': w, 'h': h})
        except Exception as e:
            import traceback
            rq.put({'ok': False, 'jid': jid, 'tid': tid, 'attempt': attempt, 'err': str(e) + ' | ' + traceback.format_exc()[-300:]})

def spawn_worker(slot):
    p = ctx.Process(target=worker_loop, args=(slot, task_q, result_q, DEMO_DELAY))
    p.start()
    procs[slot] = p
    with lock:
        state['workers'][slot] = {'slot': slot, 'pid': p.pid, 'state': 'idle', 'hold': None, 'done': 0}
    emit('WORKER_SPAWNED', 'worker %d 启动，PID %d' % (slot, p.pid))

def pick_tile():
    for qname in ('high', 'normal'):
        q = state[qname]
        while q:
            tid = q.pop(0)
            t = state['tiles'].get(tid)
            if t and t['state'] == 'queued':
                return tid
    return None

def dispatch(wk):
    tid = pick_tile()
    if tid is None:
        return
    t = state['tiles'][tid]
    t['attempt'] += 1
    t['state'] = 'running'
    t['pid'] = wk['pid']
    t['start'] = now()
    t['ts'] = time.time()
    wk['state'] = 'busy'
    wk['hold'] = tid
    jid = t['job']
    halo = 1 if state['jobs'][jid]['op'] == 'blur' else 0
    src = state['src'][jid]
    PW, PH = state['jobs'][jid]['w'], state['jobs'][jid]['h']
    x0, y0 = max(0, t['x'] - halo), max(0, t['y'] - halo)
    x1, y1 = min(PW, t['x'] + t['w'] + halo), min(PH, t['y'] + t['h'] + halo)
    flat = []
    for y in range(y0, y1):
        for x in range(x0, x1):
            flat.extend(src[(y * PW + x) * 3:(y * PW + x) * 3 + 3])
    pad = []
    for y in range(y0, y1):
        for x in range(x0, x1):
            sx = min(PW - 1, max(0, x)); sy = min(PH - 1, max(0, y))
            pad.extend(src[(sy * PW + sx) * 3:(sy * PW + sx) * 3 + 3])
    task_q.put((jid, tid, t['attempt'], state['jobs'][jid]['op'], t['w'], t['h'], halo, pad))
    emit('TILE_DISPATCHED', '%s 尝试 #%d → PID %d（%s）' % (tid, t['attempt'], wk['pid'], '高优先' if t['priority'] == 'high' else '普通'))

def handle_result(r):
    raw = r['tid']
    tid = raw if isinstance(raw, str) and ':' in raw else r['jid'] + ':' + str(raw)
    t = state['tiles'].get(tid)
    if not t:
        return
    if r['attempt'] != t['attempt'] or t['state'] != 'running':
        emit('ATTEMPT_STALE', '%s 过期结果被丢弃' % tid)
        return
    if not r['ok']:
        emit('ATTEMPT_INVALID', '%s 校验失败：%s' % (tid, r.get('err', '未知')))
        requeue(t)
        return
    t['state'] = 'done'
    t['pixels'] = r['px']
    t['end'] = now()
    for wk in state['workers'].values():
        if wk['hold'] == tid:
            wk['hold'] = None; wk['state'] = 'idle'; wk['done'] += 1
    j = state['jobs'][r['jid']]
    j['done'] += 1
    emit('TILE_COMMITTED', '%s 尝试 #%d 成功提交，完成数只加 1' % (tid, r['attempt']))
    if j['done'] == j['total']:
        assemble(r['jid'])

def requeue(t):
    t['state'] = 'queued'
    t['pid'] = None
    state['high' if t['priority'] == 'high' else 'normal'].append(t['id'])
    emit('TILE_REQUEUED', '%s 按原优先级重新入队' % t['id'])

def handle_death(wk):
    tid = wk['hold']
    emit('WORKER_EXITED', 'worker %d（PID %d）退出' % (wk['slot'], wk['pid']))
    emit('WORKER_REAPED', '回收 PID %d' % wk['pid'])
    state['fails'] += 1
    if tid and tid in state['tiles']:
        t = state['tiles'][tid]
        emit('ATTEMPT_FAILED', '%s 尝试 #%d 失败（进程退出）' % (tid, t['attempt']))
        requeue(t)
    old = procs.pop(wk['slot'], None)
    if old:
        old.join(timeout=0.2)
    spawn_worker(wk['slot'])

def assemble(jid):
    j = state['jobs'][jid]
    w, h = j['w'], j['h']
    img = Image.new('RGB', (w, h))
    p = img.load()
    for t in state['tiles'].values():
        if t['job'] != jid or t['state'] != 'done' or 'pixels' not in t:
            continue
        px = t['pixels']
        for yy in range(t['h']):
            for xx in range(t['w']):
                i = (yy * t['w'] + xx) * 3
                if t['x'] + xx < w and t['y'] + yy < h:
                    p[t['x'] + xx, t['y'] + yy] = tuple(px[i:i + 3])
    buf = io.BytesIO(); img.save(buf, format='PNG')
    state['results'][jid] = base64.b64encode(buf.getvalue()).decode('ascii')
    j['state'] = 'completed'
    emit('JOB_COMPLETED', '%s 全部 %d 块完成，最终图像已生成' % (jid, j['total']))

def scheduler():
    while True:
        try:
            while True:
                handle_result(result_q.get_nowait())
        except tqueue.Empty:
            pass
        with lock:
            for wk in list(state['workers'].values()):
                p = procs.get(wk['slot'])
                if wk['state'] == 'busy' and p is not None and not p.is_alive():
                    handle_death(wk)
            nowt = time.time()
            for t in list(state['tiles'].values()):
                if t['state'] == 'running' and t.get('ts') and nowt - t['ts'] > 5:
                    emit('ATTEMPT_TIMEOUT', '%s 尝试 #%d 超时，重新入队' % (t['id'], t['attempt']))
                    for wk in state['workers'].values():
                        if wk['hold'] == t['id']:
                            wk['state'] = 'idle'; wk['hold'] = None
                    requeue(t)
            for wk in list(state['workers'].values()):
                if wk['state'] == 'idle':
                    dispatch(wk)
        time.sleep(0.04)

def snapshot():
    with lock:
        tiles = []
        for tid, t in state['tiles'].items():
            tiles.append({k: v for k, v in t.items() if k not in ('pixels',)})
        jid = state['current']
        return {
            'tiles': tiles,
            'workers': list(state['workers'].values()),
            'high': list(state['high']), 'normal': list(state['normal']),
            'events': state['events'][:12],
            'fails': state['fails'],
            'job': state['jobs'].get(jid),
            'result': state['results'].get(jid),
            'jobs': list(state['jobs'].values()),
        }

PAGE = r'''<!DOCTYPE html><html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>并行图像处理系统 · 原型</title>
<style>
*{box-sizing:border-box}body{margin:0;font-family:-apple-system,"Segoe UI","PingFang SC","Microsoft YaHei",sans-serif;background:#faf9f6;color:#1f1f1c;font-size:14px}
.wrap{max-width:1080px;margin:0 auto;padding:22px}
h1{font-size:19px;margin:0}h2{font-size:14px;margin:0 0 10px;font-weight:600}
.sub{color:#6b6a63;font-size:12px;margin:4px 0 0}
.card{background:#fff;border:1px solid #e4e3de;border-radius:12px;padding:14px 16px}
.row{display:grid;gap:12px}.g4{grid-template-columns:repeat(4,1fr)}.g2{grid-template-columns:1fr 1fr}
.metric{background:#fff;border:1px solid #e4e3de;border-radius:10px;padding:12px}
.metric .l{font-size:12px;color:#6b6a63}.metric .v{font-size:22px;font-weight:600;margin-top:2px}
button{border:1px solid #cfcec7;background:#fff;border-radius:8px;padding:7px 11px;font-size:12px;cursor:pointer;color:#1f1f1c}
button:hover{background:#f1efe8}button.p{background:#eeedfe;border-color:#7f77dd;color:#3c3489}
select{border:1px solid #cfcec7;border-radius:8px;padding:6px 9px;font-size:12px;background:#fff}
.tab{border:1px solid #e4e3de;background:#fff;border-radius:8px;padding:6px 12px;font-size:12px;cursor:pointer;color:#6b6a63}
.tab.on{background:#e6f1fb;border-color:#378add;color:#0c447c}
.grid{display:grid;grid-template-columns:repeat(4,1fr);gap:6px}
.tile{aspect-ratio:4/3;border-radius:6px;border:1px solid #d3d1c7;display:flex;flex-direction:column;align-items:center;justify-content:center;font-size:11px;position:relative;overflow:hidden}
.tile.done{background:#eaf3de;border-color:#639922;color:#27500a}.tile.run{background:#e6f1fb;border-color:#378add;color:#0c447c}
.tile.wait{background:#f1efe8;color:#6b6a63}.tile.retry{background:#faeeda;border-color:#ef9f27;color:#633806}
.tile img{width:100%;height:100%;object-fit:cover;opacity:.9}
.badge{position:absolute;top:2px;right:4px;font-size:10px;background:#fff9;padding:0 3px;border-radius:3px}
.wk{border:1px solid #e4e3de;border-radius:8px;padding:8px 10px}.wk.busy{background:#e6f1fb;border-color:#85b7eb}.wk.dead{background:#fcebeb;border-color:#f09595}
.bar{height:8px;background:#378add;border-radius:3px}
.ev{font-family:ui-monospace,Consolas,monospace;font-size:11.5px;line-height:1.9;color:#444441}
.ev b{color:#185fa5;font-weight:500}
img.thumb{max-width:100%;border:1px solid #e4e3de;border-radius:8px}
.lg{display:inline-block;width:9px;height:9px;border-radius:2px;margin-right:4px}
</style></head><body><div class="wrap">
<h1>并行图像处理系统 · 可运行原型</h1>
<p class="sub">4 个真实 worker 进程 · 优先级调度 · 图块故障恢复　|　服务地址 <span id="addr"></span></p>
<div style="margin:16px 0;display:flex;gap:8px;flex-wrap:wrap;align-items:center">
<select id="op"><option value="gray">灰度化</option><option value="invert">反色</option><option value="blur">模糊 3×3（邻域）</option></select>
<select id="pri"><option value="normal">普通优先级</option><option value="high">高优先级</option></select>
<button class="p" onclick="submit()">提交作业</button>
<button onclick="kill()">终止 worker 2</button>
<button onclick="reset()">重置</button>
<label style="font-size:12px;color:#6b6a63"><input type="checkbox" id="delay" checked> 演示延时</label>
</div>
<div class="row g4" style="margin-bottom:14px">
<div class="metric"><div class="l">当前作业</div><div class="v" id="mJob">—</div></div>
<div class="metric"><div class="l">图块进度</div><div class="v" id="mProg">0 / 12</div></div>
<div class="metric"><div class="l">故障恢复次数</div><div class="v" id="mFail">0</div></div>
<div class="metric"><div class="l">运行状态</div><div class="v" id="mState" style="font-size:17px">空闲</div></div>
</div>
<div style="display:flex;gap:6px;margin-bottom:12px">
<button class="tab on" data-v="a" onclick="tab(this)">图块画布</button>
<button class="tab" data-v="b" onclick="tab(this)">队列与进程</button>
<button class="tab" data-v="c" onclick="tab(this)">事件与结果</button>
</div>
<div id="a">
<div class="row g2">
<div class="card"><h2>图块画布 <span style="font-size:11px;color:#6b6a63;font-weight:400">512×384 → 4×3 块</span></h2><div class="grid" id="grid"></div>
<p style="font-size:11px;color:#6b6a63;line-height:1.9;margin:12px 0 0">
<span class="lg" style="background:#eaf3de;border:1px solid #639922"></span>完成（真实像素）
<span class="lg" style="background:#e6f1fb;border:1px solid #378add"></span>计算中
<span class="lg" style="background:#f1efe8"></span>排队
<span class="lg" style="background:#faeeda;border:1px solid #ef9f27"></span>重试</p></div>
<div class="card"><h2>服务端事件</h2><div class="ev" id="ev"></div></div>
</div></div>
<div id="b" style="display:none">
<div class="card" style="margin-bottom:12px"><h2>就绪队列</h2><div class="row g2">
<div><div style="font-size:12px;margin-bottom:6px">高优先级 <span id="cH"></span></div><div class="ev" id="hq"></div></div>
<div><div style="font-size:12px;margin-bottom:6px">普通优先级 <span id="cN"></span></div><div class="ev" id="nq"></div></div>
</div></div>
<div class="card"><h2>工作进程池</h2><div class="row g4" id="wks"></div></div>
</div>
<div id="c" style="display:none">
<div class="row g2"><div class="card"><h2>原图</h2><img class="thumb" id="src"></div>
<div class="card"><h2>最终图像</h2><img class="thumb" id="res"><p class="sub" id="resNote">完成后显示</p></div></div>
<div class="card" style="margin-top:12px"><h2>完整事件日志</h2><div class="ev" id="ev2"></div></div>
</div>
<script>
document.getElementById('addr').textContent=location.host;
function tab(b){document.querySelectorAll('.tab').forEach(x=>x.classList.remove('on'));b.classList.add('on');['a','b','c'].forEach(v=>document.getElementById(v).style.display=v===b.dataset.v?'block':'none')}
function api(u,opt){return fetch(u,opt).then(r=>r.json())}
function submit(){api('/api/submit',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({op:document.getElementById('op').value,priority:document.getElementById('pri').value})}).then(()=>refresh())}
function kill(){api('/api/kill',{method:'POST'}).then(()=>refresh())}
function reset(){api('/api/reset',{method:'POST'}).then(()=>refresh())}
document.getElementById('delay').onchange=e=>api('/api/delay',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({on:e.target.checked})});
function refresh(){api('/api/state').then(s=>{
document.getElementById('mJob').textContent=s.job?('#'+s.job.id):'—';
document.getElementById('mProg').textContent=(s.job?s.job.done:0)+' / '+(s.job?s.job.total:12);
document.getElementById('mFail').textContent=s.fails;
document.getElementById('mState').textContent=s.job?(s.job.state==='completed'?'已完成':'运行中'):'空闲';
var byId={};s.tiles.forEach(t=>byId[t.id]=t);
var resImg=s.result?'data:image/png;base64,'+s.result:null;
document.getElementById('grid').innerHTML=s.tiles.map(t=>{var c=t.state==='done'?'done':(t.state==='running'?'run':(t.state==='queued'?'wait':'retry'));
var inner=c==='done'&&resImg?'<img src="'+resImg+'" style="object-position:'+(-t.x/5.12)+'% '+(-t.y/3.84)+'%;width:512%;height:384%">':'t'+t.id;
return '<div class="tile '+c+'" title="'+t.id+' · 尝试'+t.attempt+'次">'+inner+(t.attempt>1?'<span class="badge">×'+t.attempt+'</span>':'')+'</div>'}).join('');
document.getElementById('ev').innerHTML=s.events.slice(0,8).map(e=>'<div><b>'+e.t+'</b> '+e.type+' · '+e.detail+'</div>').join('');
document.getElementById('ev2').innerHTML=s.events.map(e=>'<div><b>'+e.t+'</b> '+e.type+' · '+e.detail+'</div>').join('');
document.getElementById('hq').textContent=s.high.length?s.high.join(' → '):'空';
document.getElementById('nq').textContent=s.normal.length?s.normal.join(' → '):'空';
document.getElementById('cH').textContent=s.high.length+' 块';
document.getElementById('cN').textContent=s.normal.length+' 块';
document.getElementById('wks').innerHTML=s.workers.map(w=>'<div class="wk '+(w.state==='dead'?'dead':(w.state==='busy'?'busy':''))+'"><div style="font-size:12px;font-weight:600">worker '+w.slot+'</div><div style="font-size:11px;color:#6b6a63">PID '+w.pid+'</div><div style="font-size:11px;margin-top:3px">'+(w.state==='dead'?'已退出':(w.state==='busy'?'处理 '+w.hold:'空闲'))+'</div><div style="font-size:11px;color:#6b6a63">已完成 '+w.done+' 块</div></div>').join('');
if(s.job&&s.job.src){document.getElementById('src').src='data:image/png;base64,'+s.job.src}
document.getElementById('res').src=resImg||'';
document.getElementById('resNote').textContent=resImg?'已完成，逐块拼接':'完成后显示';
})}
refresh();setInterval(refresh,400);
</script></div></body></html>'''

class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass
    def send(self, code, body, ctype='application/json'):
        b = body.encode('utf-8') if isinstance(body, str) else body
        self.send_response(code); self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(b))); self.end_headers(); self.wfile.write(b)
    def do_GET(self):
        if self.path == '/':
            self.send(200, PAGE, 'text/html; charset=utf-8')
        elif self.path == '/api/state':
            self.send(200, json.dumps(snapshot()))
        else:
            self.send(404, '{}')
    def do_POST(self):
        n = int(self.headers.get('Content-Length', 0))
        raw = self.rfile.read(n).decode('utf-8') if n else '{}'
        try:
            data = json.loads(raw)
        except Exception:
            data = {}
        if self.path == '/api/submit':
            seq[0] += 1
            jid = 'job%d' % seq[0]
            op = data.get('op', 'gray')
            pri = data.get('priority', 'normal')
            img = make_test_image()
            buf = io.BytesIO(); img.save(buf, format='PNG')
            src_b64 = base64.b64encode(buf.getvalue()).decode('ascii')
            px = list(img.getdata()); flat = [c for p in px for c in p]
            w, h = img.size
            tw, th = w // COLS, h // ROWS
            with lock:
                state['src'][jid] = flat
                state['jobs'][jid] = {'id': jid, 'op': op, 'priority': pri, 'w': w, 'h': h,
                                      'total': COLS * ROWS, 'done': 0, 'state': 'running', 'src': src_b64}
                for r in range(ROWS):
                    for c in range(COLS):
                        tid = '%s:%d' % (jid, r * COLS + c)
                        state['tiles'][tid] = {'id': tid, 'job': jid, 'x': c * tw, 'y': r * th,
                            'w': tw, 'h': th, 'state': 'queued', 'attempt': 0, 'pid': None,
                            'priority': pri, 'start': None, 'end': None}
                        state['high' if pri == 'high' else 'normal'].append(tid)
                state['current'] = jid
            emit('JOB_SUBMITTED', '%s %s %s，切分 %d 块' % (jid, op, pri, COLS * ROWS))
            self.send(200, '{"ok":true}')
        elif self.path == '/api/kill':
            with lock:
                targets = [w for w in state['workers'].values() if w['slot'] == 2]
                p = procs.get(2)
            if p and p.is_alive():
                p.kill()
                self.send(200, '{"ok":true}')
            else:
                self.send(200, '{"ok":false}')
        elif self.path == '/api/delay':
            DEMO_DELAY[0] = 0.0 if data.get('on') is False else 0.35
            self.send(200, '{"ok":true}')
        elif self.path == '/api/reset':
            with lock:
                for p in procs.values():
                    try: p.kill()
                    except Exception: pass
            procs.clear()
            state.update({'jobs': {}, 'tiles': {}, 'high': [], 'normal': [], 'events': [],
                          'results': {}, 'current': None, 'fails': 0, 'src': {}})
            for i in range(4):
                spawn_worker(i)
            emit('SYSTEM_RESET', '系统重置，4 个 worker 重新启动')
            self.send(200, '{"ok":true}')
        else:
            self.send(404, '{}')

def main():
    global task_q, result_q
    task_q = ctx.Queue(); result_q = ctx.Queue()
    for i in range(4):
        spawn_worker(i)
    threading.Thread(target=scheduler, daemon=True).start()
    srv = ThreadingHTTPServer(('0.0.0.0', 8765), H)
    print('原型已启动：http://127.0.0.1:8765  (按 Ctrl+C 退出)')
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        for p in procs.values():
            try: p.kill()
            except Exception: pass
        print('\n已退出')

if __name__ == '__main__':
    main()
