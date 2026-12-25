#!/usr/bin/env python3
"""LaplaceDB acceptance checks 2-4 (SPEC §15) against a compose stack.
usage (from deploy/): scripts/acceptance.py http://localhost:13000/api localhost 15433 $PWD <demo_password> [--destructive]
--destructive exhausts the demo budget and temporarily tampers with one audit row: local stacks only.
"""
import json, os, re, subprocess, sys, time, urllib.request, urllib.error

API, PGH, PGP, CDIR, PW = sys.argv[1:6]
DESTRUCTIVE = '--destructive' in sys.argv
DOM = 'demo.laplacedb.local'
results = []

def ok(name, cond, detail=''):
    results.append((name, bool(cond)))
    print(f"[{'PASS' if cond else 'FAIL'}] {name} {detail}", flush=True)

def http(method, path, tok=None, body=None):
    req = urllib.request.Request(API + path, method=method,
                                 data=json.dumps(body).encode() if body is not None else None)
    req.add_header('Content-Type', 'application/json')
    if tok: req.add_header('Authorization', 'Bearer ' + tok)
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read() or b'null')
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b'null')

def login(user):
    s, b = http('POST', '/auth/login', body={'email': f'{user}@{DOM}', 'password': PW})
    assert s in (200, 201), (s, b)
    return b['accessToken']

owner, analyst, dpo = login('owner'), login('analyst'), login('dpo')
s, b = http('POST', '/tokens', analyst, {'name': 'acceptance', 'expiresInDays': 1})
PGTOKEN = b['token']
ds = next(d for d in http('GET', '/datasets', owner)[1] if d['name'] == 'hospital')['id']

def psql(sql):
    env = dict(os.environ, PGPASSWORD=PGTOKEN, LC_MESSAGES='C', LANG='C')
    r = subprocess.run(['psql', f'host={PGH} port={PGP} user=analyst dbname=hospital sslmode=disable',
                        '-X', '-v', 'VERBOSITY=verbose', '-f', '-'],
                       input=sql, capture_output=True, text=True, env=env, timeout=60)
    return r.stdout + r.stderr

Q = 'SELECT dept, COUNT(*) FROM visits GROUP BY dept;'

def budget():
    s, b = http('GET', f'/datasets/{ds}/budget', owner)
    return int(b['epsilonSpentMicro']), int(b['epsilonTotalMicro'])

def compose(*args):
    return subprocess.run(['docker', 'compose', *args], cwd=CDIR, capture_output=True, text=True)

# 3. LDB03 -> DPO approves -> one-shot use
out = psql(f'SET laplace.epsilon = 3;\n{Q}')
m = re.search(r'LDB03', out)
aid = re.search(r'([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12})', out)
ok('3a expensive query -> LDB03 with approval id', m and aid, out.strip().splitlines()[0] if out.strip() else '')
if aid:
    aid = aid.group(1)
    st, appr = None, None
    for _ in range(20):  # control plane creates the row from the engine event stream
        st, lst = http('GET', '/approvals?status=PENDING', dpo)
        appr = next((a for a in lst if a['id'] == aid), None)
        if appr: break
        time.sleep(1)
    ok('3b approval request visible to DPO', appr is not None)
    s, _ = http('POST', f'/approvals/{aid}/approve', analyst, {'comment': 'self-approve attempt'})
    ok('3c analyst cannot approve', s == 403, f'HTTP {s}')
    s, _ = http('POST', f'/approvals/{aid}/approve', dpo, {'comment': 'acceptance test'})
    ok('3d DPO approves', s == 200, f'HTTP {s}')
    time.sleep(2)  # approval pushed to the engine
    sp0, _ = budget()
    run = f"SET laplace.epsilon = 3;\nSET laplace.approval = '{aid}';\n{Q}"
    out1 = psql(run)
    ok('3e approved retry executes', 'ERROR' not in out1 and 'cardiology' in out1, out1.strip().splitlines()[-1])
    out2 = psql(run)
    ok('3f second use of the approval is refused', 'ERROR' in out2, (re.search(r'ERROR:.*', out2) or [''])[0])
    sp1, _ = budget()
    ok('3g budget charged exactly once (3.0)', sp1 - sp0 == 3_000_000, f'delta={sp1 - sp0}')

# 2. kill -9 coordinator: budget spending survives
psql(f'SET laplace.epsilon = 0.5;\n{Q}')
time.sleep(2)
before, total = budget()
r = compose('kill', '-s', 'SIGKILL', 'coordinator')
compose('start', 'coordinator')
for _ in range(60):
    if 'cardiology' in psql(f'SET laplace.epsilon = 0.000001;\n{Q}'):  # tiny probe once up
        break
    time.sleep(2)
time.sleep(2)
after, _ = budget()
ok('2a after kill -9 of the coordinator spent ε not lost', after >= before, f'before={before} after={after}')
out = psql('SHOW laplace.budget;')
print('   engine budget view:', ' '.join(out.split())[:200])

if DESTRUCTIVE:
    # 2b. exhaust the budget -> LDB02
    got = None
    for _ in range(20):
        out = psql(f'SET laplace.epsilon = 2;\n{Q}')
        if 'LDB02' in out:
            got = out; break
        if 'ERROR' in out:
            print('   unexpected:', re.search(r'ERROR:.*', out)[0]); break
    sp, total = budget()
    ok('2b budget exhausted -> LDB02', got is not None, f'spent={sp}/{total}')
    ok('2c spent never exceeds total', sp <= total)

    # 4. audit chain verify, tamper, verify, restore
    def verify():
        return http('GET', '/audit/verify', dpo)[1]
    v = verify()
    ok('4a audit chain verifies', v.get('ok') is True, json.dumps(v))
    pg = ['docker', 'compose', 'exec', '-T', 'postgres', 'psql', '-U', 'postgres', '-d', 'laplacedb', '-Atc']
    rid = subprocess.run(pg + ['SELECT id FROM audit_event ORDER BY id OFFSET 3 LIMIT 1'],
                         cwd=CDIR, capture_output=True, text=True).stdout.strip()
    orig = subprocess.run(pg + [f'SELECT payload::text FROM audit_event WHERE id={rid}'],
                          cwd=CDIR, capture_output=True, text=True).stdout.strip()
    subprocess.run(pg + [f"UPDATE audit_event SET payload = payload || '{{\"tampered\":true}}' WHERE id={rid}"],
                   cwd=CDIR, capture_output=True, text=True, check=True)
    v = verify()
    ok('4b tampered row detected', v.get('ok') is False and str(v.get('firstBrokenId')) == rid,
       f'row {rid}: ' + json.dumps(v))
    esc = orig.replace("'", "''")
    subprocess.run(pg + [f"UPDATE audit_event SET payload = '{esc}'::jsonb WHERE id={rid}"],
                   cwd=CDIR, capture_output=True, text=True, check=True)
    v = verify()
    ok('4c restored chain verifies again', v.get('ok') is True, json.dumps(v))

print(f"\n{sum(p for _, p in results)}/{len(results)} passed")
sys.exit(0 if all(p for _, p in results) else 1)
