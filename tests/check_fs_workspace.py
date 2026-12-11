"""Real P2/P3/P4 integration against an isolated server; BASE and BROWSER_BIN configurable."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import urllib.error
import urllib.request
import check_filesystem_ui as ui

ui.BASE = os.environ.get('FS_WORKSPACE_BASE', 'http://127.0.0.1:18085')
ui.DEBUG_PORT = int(os.environ.get('FS_WORKSPACE_DEBUG_PORT', '19225'))
ui.WORK = ui.ROOT / 'build/linux-check/fs-workspace'
ui.WORK.mkdir(parents=True, exist_ok=True)

def call(path, token='', method='GET', data=None, status=200):
    request=urllib.request.Request(ui.BASE+path, data=data, method=method, headers={'Authorization':'Bearer '+token})
    try:
        response=ui.HTTP.open(request, timeout=30)
    except urllib.error.HTTPError as error:
        response=error
    with response:
        body=response.read()
        assert response.status==status,(path,response.status,body)
        return json.loads(body)

class Browser(ui.Browser):
    def navigate(self,path):
        # Force a real document navigation even when only the hash changes.
        import time
        base,sep,fragment=path.partition('#')
        base+=('&' if '?' in base else '?')+'_ui_check='+str(time.time_ns())
        super().navigate(base+(sep+fragment if sep else ''))


def main():
    admin=ui.eventually(lambda:call('/api/login?user=admin&pass=admin123'),60)['token']
    alice=call('/api/login?user=alice&pass=alice123')['token']
    for method,query,token,status in [('GET','action=check',admin,405),('POST','action=check',alice,403),('POST','action=check','',401),('POST','action=repair&extra=1',admin,400),('POST','action=bad',admin,400)]:
        call('/api/fs/check?'+query,token,method,status=status)
    call('/api/admin?cmd=pause',admin,'POST')
    image=b'P6\n129 97\n255\n'+bytes([30,120,210])*(129*97)
    pending=call('/api/submit?op=invert&priority=0',alice,'POST',image)['job_id']
    call('/api/fs/check?action=check',admin,'POST',status=409)
    call('/api/fs/check?action=repair',admin,'POST',status=409)
    call('/api/admin?cmd=resume',admin,'POST')
    ui.eventually(lambda: call('/api/job?id='+str(pending),alice)['job']['state']=='completed')
    clean=call('/api/fs/check?action=check',admin,'POST')
    assert clean['clean'] and not clean['repair'] and clean['backup_path']==''
    # Input crosses both indirect addressing boundaries.
    image=b'P6\n1281 1201\n255\n'+bytes([30,120,210])*(1281*1201)
    existing=[j for j in call('/api/jobs',admin)['jobs'] if j['w']==1281 and j['h']==1201 and j['owner']=='alice' and j['state']=='completed']
    job=existing[0]['id'] if existing else call('/api/submit?op=invert&priority=0',alice,'POST',image)['job_id']
    ui.eventually(lambda: call('/api/job?id='+str(job),alice)['job']['state']=='completed',60)
    locator=call('/api/fs/job-storage?job='+str(job),admin)
    entries=call('/api/fs/directory?path='+locator['path'],admin)['entries']
    files=[]
    for entry in entries:
        if entry['type']=='file':
            path=locator['path']+'/'+entry['name']
            inode=call('/api/fs/inode?path='+path,admin)
            if inode['size_bytes']>4243456: files.append(path)
    assert files,'Need an actual double-indirect file'
    tile=call('/api/fs/job-storage?job='+str(job)+'&tile=0',admin)
    log=(ui.WORK/'browser.out').open('w')
    run=Path(tempfile.mkdtemp(prefix='profile-',dir=ui.WORK))
    browser=None
    proc=subprocess.Popen([os.environ.get('BROWSER_BIN','chromium'),'--headless','--no-sandbox','--disable-gpu',
        '--no-first-run','--no-default-browser-check','--disable-dev-shm-usage',
        '--remote-debugging-address=127.0.0.1','--remote-debugging-port='+str(ui.DEBUG_PORT),
        '--user-data-dir='+str(run),'about:blank'],stdout=log,stderr=log)
    try:
        def target():
            with ui.HTTP.open('http://127.0.0.1:'+str(ui.DEBUG_PORT)+'/json/list',timeout=2) as r:
                return next((t['webSocketDebuggerUrl'] for t in json.load(r) if t['type']=='page'),None)
        browser=Browser(ui.eventually(target))
        for domain in ['Page','Runtime','Network']:browser.call(domain+'.enable')
        browser.call('Emulation.setDeviceMetricsOverride',{'width':1280,'height':900,'deviceScaleFactor':1,'mobile':False})
        browser.navigate('/filesystem.html#p2')
        browser.wait("document.getElementById('filesStatus').textContent.includes('登录')")
        browser.js('localStorage.setItem("oslab_token",'+json.dumps(admin)+')')
        browser.navigate('/filesystem.html?job='+str(job)+'&tile=0#p2')
        browser.wait('document.getElementById("fsPath").value === '+json.dumps(tile['path']))
        browser.wait("document.getElementById('filesStatus').textContent.includes('已加载')")
        assert browser.js("document.getElementById('fsInode').textContent.includes('inode')")
        browser.js('document.getElementById("fsPath").value='+json.dumps(files[0])+';document.getElementById("fsPathForm").requestSubmit()')
        browser.wait('document.getElementById("fsInode").textContent.includes('+json.dumps(files[0])+')')
        browser.js("document.getElementById('fsCounts').click()")
        browser.wait("document.getElementById('fsInode').textContent.includes('inode') && !document.getElementById('fsInode').textContent.includes('未统计') && document.getElementById('filesStatus').textContent.includes('已加载')")
        for level in ['single','double_root','double_child']:
            browser.js('document.getElementById("fsIndexLevel").value='+json.dumps(level)+';document.getElementById("fsIndexForm").requestSubmit()')
            browser.wait("document.querySelectorAll('#fsIndex tbody tr').length > 0 && document.getElementById('fsIndex').textContent.includes("+json.dumps(level)+")")
        browser.js("document.getElementById('fsOffset').value='4243456';document.getElementById('fsMappingForm').requestSubmit()")
        browser.wait("document.getElementById('fsMapping').textContent.includes('double_indirect')")
        browser.screenshot('p2-file-mapping.png')
        browser.js("document.querySelector('#fsMapping [data-physical]').click()")
        browser.wait("location.hash==='#p1' && document.querySelectorAll('#blockDetailMap [data-map-kind]').length === 1")
        browser.screenshot('p1-block-location.png')
        browser.navigate('/filesystem.html#p3')
        browser.wait("document.getElementById('cacheStatus').textContent.includes('统计代次')")
        browser.wait("document.querySelectorAll('#cacheIntervals tbody tr').length > 0")
        browser.js("document.getElementById('demoRun').click()")
        browser.wait("document.getElementById('cacheDemoResult').textContent.includes('FIFO 命中率')")
        browser.js("document.getElementById('fsCacheCapacity').value='0';document.getElementById('fsCacheForm').requestSubmit()")
        browser.wait("document.getElementById('cacheQueueNote').textContent.includes('已关闭')")
        browser.js("document.getElementById('fsCacheCapacity').value='64';document.getElementById('fsCacheForm').requestSubmit()")
        browser.wait("document.getElementById('cacheQueueNote').textContent.includes('写穿透')")
        browser.screenshot('p3-cache.png')
        browser.navigate('/filesystem.html#p4')
        browser.js("document.getElementById('fsCheck').click()")
        browser.wait("document.getElementById('checkStatus').textContent.includes('检查通过')")
        browser.js("document.getElementById('fsRepairConsent').click();document.getElementById('fsRepair').click()")
        browser.wait("document.getElementById('checkBackup').textContent.includes('.pre-repair-')")
        browser.screenshot('p4-check-repair.png')
        browser.call('Emulation.setDeviceMetricsOverride',{'width':390,'height':844,'deviceScaleFactor':1,'mobile':False})
        for page in ['p1','p2','p3','p4']:
            browser.navigate('/filesystem.html#'+page)
            if page=='p2':browser.wait("document.getElementById('filesStatus').textContent.includes('已加载')")
            if page=='p3':browser.wait("document.getElementById('cacheStatus').textContent.includes('统计代次')")
            assert browser.js('document.documentElement.scrollWidth <= innerWidth'),page
        browser.screenshot('mobile.png')
        browser.js('localStorage.setItem("oslab_token",'+json.dumps(alice)+')')
        browser.navigate('/filesystem.html#p2')
        browser.wait("document.getElementById('filesStatus').textContent.includes('403')")
        assert not browser.js("document.getElementById('fsInode').textContent")
        assert not browser.errors,browser.errors
        report={'job':job,'tileZero':True,'doubleIndirect':True,'realCache':True,'teaching':True,'fsck':True,'repairBackup':True,'busyRejected':True,'permissions':True,'mobile':True,'runtimeErrors':browser.errors}
        (ui.WORK/'report.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
        print('PASS',json.dumps(report))
    except BaseException:
        if browser:
            browser.screenshot('failure.png')
            (ui.WORK/"failure.txt").write_text(browser.js("document.body.innerText"),encoding="utf-8")
            print(browser.js("document.body.innerText").encode("ascii","backslashreplace").decode())
            print(browser.requests[-15:])
            print(browser.errors)
        raise
    finally:
        if browser:browser.ws.close()
        proc.terminate()
        try:proc.wait(timeout=10)
        except subprocess.TimeoutExpired:proc.kill()
        log.close()
if __name__=='__main__':main()
