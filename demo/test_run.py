import urllib.request, json, time

BASE = 'http://127.0.0.1:8765'

def post(p, d=None):
    r = urllib.request.Request(BASE + p, method='POST',
        data=json.dumps(d or {}, ensure_ascii=False).encode('utf-8'),
        headers={'Content-Type': 'application/json'})
    return urllib.request.urlopen(r, timeout=5).read().decode()

def state():
    return json.loads(urllib.request.urlopen(BASE + '/api/state', timeout=5).read())

for i in range(15):
    try:
        state()
        break
    except Exception:
        time.sleep(0.4)

print('delay off:', post('/api/delay', {'on': False}))
print('submit:', post('/api/submit', {'op': 'gray', 'priority': 'normal'}))
time.sleep(0.2)
s = state()
print('busy workers:', [w['slot'] for w in s['workers'] if w['state'] == 'busy'])
print('running tiles:', [t['id'] for t in s['tiles'] if t['state'] == 'running'])
print('attempts:', [(t['id'], t['attempt']) for t in s['tiles'] if t['attempt'] > 0])
print('kill:', post('/api/kill'))
time.sleep(0.4)
s = state()
print('fails:', s['fails'])
print('recent events:')
for e in s['events'][:10]:
    print('  ', e['t'], e['type'], e['detail'])
time.sleep(2.5)
s = state()
print('progress:', s['job']['done'], '/', s['job']['total'], 'state:', s['job']['state'])
print('result exists:', bool(s['result']))
print('retried tiles:', [(t['id'], t['attempt']) for t in s['tiles'] if t['attempt'] > 1])
