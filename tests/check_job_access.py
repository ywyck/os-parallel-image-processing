"""Run after make: python3 tests/check_job_access.py (Linux)."""
import json
import sys
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import uuid
import urllib.request
import urllib.error


def http(path, token='', body=None):
    request = urllib.request.Request(BASE + path, data=body,
                                    headers={'Authorization': 'Bearer ' + token})
    try:
        with urllib.request.urlopen(request, timeout=5) as response:
            return response.status, json.load(response)
    except urllib.error.HTTPError as error:
        return error.code, None


def tcp(sock, kind, payload=''):
    data = payload.encode()
    sock.sendall(struct.pack('<IHHI', 0x4F535043, kind, 0, len(data)) + data)
    def read(n):
        result = b''
        while len(result) < n:
            chunk = sock.recv(n - len(result))
            assert chunk, 'TCP connection closed'
            result += chunk
        return result
    magic, reply, flags, length = struct.unpack('<IHHI', read(12))
    assert magic == 0x4F535043
    return reply, read(length)


def check(snapshot, events, ids):
    assert {job['id'] for job in snapshot['jobs']} == set(ids), snapshot['jobs']
    assert all(w['job_id'] in [0, *ids] for w in snapshot['workers'])
    assert events['events'], 'Expected visible job events'
    assert all(e['job_id'] in ids for e in events['events']), events


BASE = 'http://127.0.0.1:18210'
with tempfile.TemporaryDirectory(prefix='job-access-') as work:
    with open(Path(work) / 'server.log', 'w') as log:
        container = "job-access-" + uuid.uuid4().hex
        launcher = []
        disk = work + '/disk.img'
        if '--docker' in sys.argv:
            launcher = ['docker', 'run', '--rm', '--name', container,
                        '-p', '127.0.0.1:18210:18210', '-p', '127.0.0.1:19210:19210',
                        '-v', str(Path.cwd()) + ':/work', '-w', '/work', 'oslab-linux-check:local']
            disk = '/tmp/job-access.img'
        server = subprocess.Popen(launcher + ['build/bin/server', '--image', disk,
            '--tcp', '19210', '--http', '18210', '--workers', '2', '--tile', '64',
            '--delay', '1000', '--web', 'web'], stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    if http('/api/state')[0] == 401:
                        break
                except OSError:
                    time.sleep(.05)
            else:
                raise AssertionError('Server did not start')
            tokens = {}
            for user in ('admin', 'alice', 'bob'):
                status, result = http(f'/api/login?user={user}&pass={user}123')
                assert status == 200
                tokens[user] = result['token']
            # Bob initially has no jobs; global LOGIN messages must stay private.
            assert http('/api/state', tokens['bob'])[1]['jobs'] == []
            assert http('/api/events', tokens['bob'])[1]['events'] == []
            assert http('/api/admin?cmd=pause', tokens['admin'], b'')[0] == 200
            image = b'P6\n128 128\n255\n' + bytes([90, 100, 110]) * (128 * 128)
            ids = {}
            for user in ('alice', 'bob'):
                status, result = http('/api/submit?op=invert&priority=' + ('1' if user == 'bob' else '0'), tokens[user], image)
                assert status == 200
                ids[user] = result['job_id']
            priority_queue = http('/api/state', tokens['admin'])[1]['queue']
            entries = priority_queue['items']
            assert len(entries) == 8
            assert [e['job_id'] for e in entries] == [ids['bob']] * 4 + [ids['alice']] * 4
            assert entries[0]['next'] and sum(e['next'] for e in entries) == 1
            assert [e['enqueue_seq'] for e in entries[:4]] == sorted(e['enqueue_seq'] for e in entries[:4])
            mine = http('/api/state', tokens['alice'])[1]['queue']
            assert mine['next_hidden'] and not any(e['next'] for e in mine['items'])
            assert {e['job_id'] for e in mine['items']} == {ids['alice']}
            assert http('/api/admin?cmd=set_policy&policy=fifo', tokens['admin'], b'')[0] == 200
            fifo = http('/api/state', tokens['admin'])[1]['queue']['items']
            assert [e['enqueue_seq'] for e in fifo] == sorted(e['enqueue_seq'] for e in fifo)
            assert fifo[0]['job_id'] == ids['alice']
            assert http('/api/admin?cmd=set_policy&policy=priority', tokens['admin'], b'')[0] == 200
            for user in ('alice', 'bob', 'admin'):
                visible = list(ids.values()) if user == 'admin' else [ids[user]]
                state = http('/api/state', tokens[user])[1]
                events = http('/api/events?since=0', tokens[user])[1]
                if user == 'admin':
                    assert {j['id'] for j in state['jobs']} == set(visible)
                    assert {e['job_id'] for e in events['events']} >= set(visible)
                else:
                    check(state, events, visible)
                    assert http('/api/job?id=' + str(ids['bob' if user == 'alice' else 'alice']), tokens[user])[0] == 403
                    assert {j['id'] for j in http('/api/jobs?owner=admin', tokens[user])[1]['jobs']} == set(visible)
                with socket.create_connection(('127.0.0.1', 19210), timeout=5) as sock:
                    assert tcp(sock, 1, f'user={user}\npass={user}123\n\n')[0] == 2
                    reply, data = tcp(sock, 13)
                    assert reply == 14
                    tcp_state = json.loads(data)
                    expected = entries if user == 'admin' else [e for e in entries if e['job_id'] == ids[user]]
                    assert tcp_state['queue']['items'] == expected
                    reply, data = tcp(sock, 15, 'since=0\n\n')
                    assert reply == 16
                    tcp_events = json.loads(data)
                    if user != 'admin':
                        check(tcp_state, tcp_events, visible)
                        reply, data = tcp(sock, 15, f"since={tcp_events['last_seq']}\n\n")
                        assert all(e['seq'] > tcp_events['last_seq'] for e in json.loads(data)['events'])
                    else:
                        assert {j['id'] for j in tcp_state['jobs']} == set(visible)
            # Advance the cursor even when all new events are hidden from Alice.
            before = http('/api/events', tokens['alice'])[1]['last_seq']
            http('/api/login?user=bob&pass=bob123')
            after = http(f'/api/events?since={before}', tokens['alice'])[1]
            assert after['last_seq'] > before
            assert http('/api/admin?cmd=resume', tokens['admin'], b'')[0] == 200
            for _ in range(100):
                timeline = http('/api/timeline', tokens['admin'])[1]['attempts']
                if len(timeline) >= 2:
                    break
                time.sleep(.05)
            assert len(timeline) == 2 and all(a['job_id'] == ids['bob'] for a in timeline)
            # Wait until ordinary tiles run, then submit new high-priority work.
            for _ in range(150):
                timeline = http('/api/timeline', tokens['admin'])[1]['attempts']
                ordinary = [a for a in timeline if a['job_id'] == ids['alice'] and a['status'] == 'running']
                if len(ordinary) == 2:
                    break
                time.sleep(.02)
            assert len(ordinary) == 2
            initial = [(a['job_id'], a['tile_idx'], a['attempt'], a['pid']) for a in ordinary]
            http('/api/submit?op=invert&priority=1', tokens['bob'], image)
            running = http('/api/timeline', tokens['admin'])[1]['attempts']
            assert all(any((a['job_id'], a['tile_idx'], a['attempt'], a['pid']) == key and
                           a['status'] == 'running' for a in running) for key in initial)
            print('PASS: ordered priority/FIFO queues, next item, queue privacy, actual dispatch, non-preemption')
            print('PASS: HTTP and TCP job summaries, worker references, events, admin access, empty account, cursor progression')
        finally:
            if launcher:
                subprocess.run(['docker', 'stop', container], stdout=subprocess.DEVNULL, check=True)
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
