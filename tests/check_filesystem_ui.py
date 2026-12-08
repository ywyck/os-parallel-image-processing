"""Linux 独立环境：以无头 Chromium 验证 FS 页面导航、鉴权及作业/图块跳转。"""
import base64
import json
import os
from pathlib import Path
import subprocess
import time
import urllib.request

import websocket  # Debian: python3-websocket

ROOT = Path(__file__).resolve().parents[1]
os.chdir(ROOT)
WORK = ROOT / 'build/linux-check/filesystem-ui'
WORK.mkdir(parents=True, exist_ok=True)
HTTP_PORT = int(os.environ.get('FILESYSTEM_UI_HTTP_PORT', '18120'))
DEBUG_PORT = int(os.environ.get('FILESYSTEM_UI_DEBUG_PORT', '19220'))
BASE = f'http://127.0.0.1:{HTTP_PORT}'
HTTP = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def http(path, token=None, data=None):
    headers = {'Authorization': 'Bearer ' + token} if token else {}
    req = urllib.request.Request(BASE + path, data=data, headers=headers)
    with HTTP.open(req, timeout=5) as r:
        return json.load(r)


def eventually(fn, seconds=15):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        try:
            result = fn()
            if result:
                return result
        except (OSError, KeyError):
            pass
        time.sleep(.1)
    raise AssertionError('Timed out waiting for expected browser/server state')


class Browser:
    def __init__(self, url):
        self.ws = websocket.create_connection(url, timeout=15, suppress_origin=True, http_proxy_host=None)
        self.seq = 0
        self.errors = []
        self.requests = []

    def call(self, method, params=None):
        self.seq += 1
        ident = self.seq
        self.ws.send(json.dumps({'id': ident, 'method': method, 'params': params or {}}))
        while True:
            message = json.loads(self.ws.recv())
            if message.get('method') == 'Runtime.exceptionThrown':
                self.errors.append(message['params'])
            if message.get('method') == 'Network.requestWillBeSent':
                self.requests.append(message['params']['request']['url'])
            if message.get('id') == ident:
                assert 'error' not in message, message
                return message.get('result', {})

    def js(self, source):
        result = self.call('Runtime.evaluate', {'expression': source, 'returnByValue': True, 'awaitPromise': True})
        assert 'exceptionDetails' not in result, result
        return result.get('result', {}).get('value')

    def wait(self, condition):
        return eventually(lambda: self.js(condition))

    def navigate(self, path):
        self.js('window.__fsTestNavigationMarker = true')
        result = self.call('Page.navigate', {'url': BASE + path})
        if 'loaderId' not in result:
            self.call('Page.reload', {'ignoreCache': True})
        self.wait("document.readyState === 'complete' && !window.__fsTestNavigationMarker")

    def screenshot(self, filename):
        self.js('window.scrollTo(0, 0)')
        data = self.call('Page.captureScreenshot', {'format': 'png'})['data']
        (WORK / filename).write_bytes(base64.b64decode(data))


def main():
    server_log = (WORK / 'server.out').open('w')
    chrome_log = (WORK / 'chromium.out').open('w')
    # 每次运行使用独立镜像，保留既有联调服务与数据。
    import tempfile
    run = Path(tempfile.mkdtemp(prefix='run-', dir=WORK))
    server = subprocess.Popen(['build/bin/server', '--image', str(run / 'fs.img'), '--workers', '4',
        '--tile', '64', '--tcp', '0', '--http', str(HTTP_PORT), '--web', 'web'], stdout=server_log, stderr=server_log)
    chrome = None
    browser = None
    try:
        eventually(lambda: http('/api/login?user=alice&pass=alice123'))
        alice = http('/api/login?user=alice&pass=alice123')['token']
        bob = http('/api/login?user=bob&pass=bob123')['token']
        image = run / 'sample.ppm'
        subprocess.run(['build/bin/imgtool', 'gen', str(image), '129', '97', '7'], check=True, capture_output=True)
        job = http('/api/submit?op=gray&priority=0', alice, image.read_bytes())['job_id']
        eventually(lambda: http(f'/api/job?id={job}', alice)['job']['state'] == 'completed')
        chrome = subprocess.Popen(['chromium', '--headless', '--no-sandbox', '--disable-dev-shm-usage',
            '--disable-gpu', '--no-first-run', '--no-default-browser-check',
            '--remote-debugging-address=127.0.0.1', f'--remote-debugging-port={DEBUG_PORT}',
            '--user-data-dir=' + str(run / 'chrome'), 'about:blank'], stdout=chrome_log, stderr=chrome_log)
        def target():
            with HTTP.open(f'http://127.0.0.1:{DEBUG_PORT}/json/list', timeout=2) as r:
                return next((t['webSocketDebuggerUrl'] for t in json.load(r) if t['type'] == 'page'), None)
        browser = Browser(eventually(target))
        for domain in ['Page', 'Runtime', 'Network']:
            browser.call(domain + '.enable')
        browser.call('Emulation.setDeviceMetricsOverride', {'width': 1280, 'height': 900, 'deviceScaleFactor': 1, 'mobile': False})
        browser.navigate('/filesystem.html')
        browser.wait("document.getElementById('fsSession').textContent.includes('未登录')")
        assert browser.js("!document.getElementById('fs-p1').hidden")
        for p in range(1, 5):
            browser.js(f"document.querySelector('[data-fs-page=p{p}]').click()")
            browser.wait(f"!document.getElementById('fs-p{p}').hidden")
            assert browser.js("document.querySelectorAll('.fs-panel:not([hidden])').length") == 1
            assert browser.js("Array.from(document.querySelectorAll('.fs-panel button, .fs-panel input, .fs-panel select, .fs-panel textarea')).every(e => e.disabled)")
            browser.screenshot(f'p{p}-desktop.png')
        browser.js('history.back()')
        browser.wait("location.hash === '#p3' && !document.getElementById('fs-p3').hidden")
        browser.js('history.forward()')
        browser.wait("location.hash === '#p4' && !document.getElementById('fs-p4').hidden")
        assert browser.js("document.getElementById('cacheDemo').dataset.source") == 'teaching-only'
        browser.js('localStorage.setItem("oslab_token", ' + json.dumps(alice) + ')')
        browser.navigate(f'/filesystem.html?job={job}&tile=0#p2')
        browser.wait("document.getElementById('fsContextStatus').textContent.includes('已核对')")
        assert browser.js("document.getElementById('fsContextLabel').textContent.includes('图块 #0')")
        browser.js("document.querySelector('[data-fs-page=p3]').click()")
        assert browser.js('location.search') == f'?job={job}&tile=0'
        assert not any('/api/fs' in u or '/api/filesystem' in u for u in browser.requests)
        browser.js('localStorage.setItem("oslab_user", "alice"); localStorage.setItem("oslab_role", "user")')
        browser.navigate('/index.html')
        browser.wait("!document.getElementById('appView').hidden && document.getElementById('pixelProgress').textContent.includes('6/6')")
        browser.js(f"document.querySelector('#jobTable tr[data-id=\"{job}\"] a').click()")
        browser.wait("location.pathname.endsWith('/filesystem.html') && location.hash === '#p2'")
        assert browser.js('location.search') == f'?job={job}'
        browser.navigate('/index.html')
        browser.wait("document.getElementById('pixelProgress').textContent.includes('6/6')")
        rect = browser.js("document.getElementById('tileCanvas').scrollIntoView({block:'center'}); const r=document.getElementById('tileCanvas').getBoundingClientRect(); ({x:r.left+8,y:r.top+8})")
        for kind in ['mousePressed', 'mouseReleased']:
            browser.call('Input.dispatchMouseEvent', {'type': kind, **rect, 'button': 'left', 'clickCount': 1})
        browser.wait("!document.getElementById('tileStorageLink').hidden")
        browser.js("document.getElementById('tileStorageLink').click()")
        browser.wait("location.pathname.endsWith('/filesystem.html') && document.getElementById('fsContextStatus').textContent.includes('已核对')")
        assert browser.js('location.search') == f'?job={job}&tile=0'
        browser.screenshot('p2-context-desktop.png')
        browser.call('Emulation.setDeviceMetricsOverride', {'width': 390, 'height': 844, 'deviceScaleFactor': 1, 'mobile': False})
        browser.navigate(f'/filesystem.html?job={job}&tile=0#p2')
        browser.wait("document.getElementById('fsContextStatus').textContent.includes('已核对')")
        assert browser.js('document.documentElement.scrollWidth <= window.innerWidth')
        browser.screenshot('p2-mobile.png')
        browser.js('localStorage.setItem("oslab_token", ' + json.dumps(bob) + ')')
        browser.navigate(f'/filesystem.html?job={job}&tile=0#p2')
        browser.wait("document.getElementById('fsContextStatus').textContent.includes('无权')")
        browser.navigate('/filesystem.html?job=-1&tile=0#p2')
        browser.wait("document.getElementById('fsContextLabel').textContent.includes('无效')")
        assert not browser.errors, browser.errors
        report = {'pages': 4, 'backForward': True, 'contextPreserved': True, 'jobLink': True,
            'tileZeroLink': True, 'unauthorizedContextRejected': True, 'invalidContextRejected': True,
            'noInventedFilesystemApi': True, 'pendingControlsDisabled': True, 'mobileNoOverflow': True,
            'runtimeErrors': browser.errors}
        (WORK / 'report.json').write_text(json.dumps(report, ensure_ascii=False, indent=2))
        print('PASS', json.dumps(report, ensure_ascii=False))
        print('REPORT', str(WORK / 'report.json'))
    finally:
        if browser:
            browser.ws.close()
        for proc in [chrome, server]:
            if proc:
                proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill()
        server_log.close()
        chrome_log.close()


if __name__ == '__main__':
    main()
