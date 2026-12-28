#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""LiberNT's own API tests in hidden Windows, four at a time, each on a clone of a test disk.

  run.py run [PROGRAM...]   all of them (or some); what fails is run once more with File Explorer started.
                            Writes build/tests/libernt.tsv: program, test, state, state with a desktop.
  run.py compare [FILE]     FILE (build/tests/libernt.tsv) against tests/libernt/baseline.tsv: a test
                            that passed there and fails now is run twice more, alone; passing once is
                            "flaky". Exit 1 if anything is left.
  run.py accept             make the last run the baseline

A run takes about 50 minutes. A boot that goes quiet is killed (only the one this script started); the test
it was in is recorded as hung, or as the one that took Windows down, and the rest go on in a new boot."""
import os, re, shutil, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
WORK = ROOT + '/build/tests'
BUILT = ROOT + '/libernt/output-Clang-arm64-debug-liberoxs-O2'
BASELINE = ROOT + '/tests/libernt/baseline.tsv'
LAST = WORK + '/libernt.tsv'
EXE = r'C:\Windows\bin\%s_apitest.exe'
SUMMARY = re.compile(r'(\d+) tests executed \((\d+) marked as todo, (?:\d+ \w+, )*?(\d+) failures?\), (\d+) skipped')

def environment(disk, share, run, timeout):
    env = {k: v for k, v in os.environ.items() if not k.startswith('LIBEROXS_')}
    env.update(MallocNanoZone='0', LIBEROXS_TIMEOUT=str(timeout), LIBEROXS_LOG='0', LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1',
               LIBEROXS_SOUND='none', LIBEROXS_NET='none', LIBEROXS_CLIPBOARD='0', LIBEROXS_SHARE=share, LIBEROXS_RUN=run)
    return env

KSTART = [ROOT + '/build/kstart', BUILT + '/ntos/ntoskrnl.exe', ROOT + '/build/ntoskrnl-liberoxs.syms']

def base():
    """the test disk: the built image, its desktop started once (Windows sets itself up and makes its user then);
    LIBEROXS_TESTS_DISK=FILE: a copy of that disk instead"""
    disk, image = WORK + '/base.img', os.environ.get('LIBEROXS_TESTS_DISK') or BUILT + '/LiberNT.img'
    stamp = '%d %d' % (os.stat(image).st_mtime, os.stat(image).st_ino)
    if os.path.exists(disk) and os.path.exists(disk + '.built') and open(disk + '.built').read() == stamp:
        return disk
    share = WORK + '/share/base'
    os.makedirs(share, exist_ok=True)
    subprocess.run(['cp', '-c', image, disk], check=True)
    env = environment(disk, share, '', 300)
    del env['LIBEROXS_RUN']
    env.update(LIBEROXS_GUI='headless', LIBEROXS_SCRIPT='wait 60; close')
    subprocess.run(KSTART, cwd=ROOT, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=360)
    r = subprocess.run(KSTART, cwd=ROOT, env=environment(disk, share, 'cmd /c whoami', 300),
                       stdin=subprocess.DEVNULL, capture_output=True, timeout=360)
    if r.returncode or b'administrator' not in r.stdout:
        sys.exit('the test disk did not get its user:\n' + (r.stdout + r.stderr).decode('utf-8', 'replace')[-2000:])
    open(disk + '.built', 'w').write(stamp)
    return disk

def boot(name, lines, watch, quiet=60):
    """run the lines as a batch file; returns when it ends or nothing is written for `quiet` s"""
    share = '%s/share/%s' % (WORK, name)
    os.makedirs(share, exist_ok=True)
    with open(share + '/go.cmd', 'w', newline='') as f:
        # the code page Windows starts with (liberoxs gives programs in a pipe UTF-8), and LiberNT's own Direct3D
        f.write('@echo off\r\nchcp 437 >nul\r\nset LIBEROXS_D3D=libernt\r\nset LIBEROXS_DCOMP=1\r\n' + '\r\n'.join(lines) + '\r\necho done > M:\\done\r\n')
    if os.path.exists(share + '/done'):
        os.remove(share + '/done')
    disk = '%s/run-%s.img' % (WORK, name)
    subprocess.run(['cp', '-c', WORK + '/base.img', disk], check=True)
    with open(share + '/k.out', 'wb') as out, open(share + '/k.err', 'wb') as err:
        p = subprocess.Popen(KSTART, cwd=ROOT, env=environment(disk, share, r'cmd /c M:\go.cmd', 3600),
                             stdin=subprocess.DEVNULL, stdout=out, stderr=err)
        last, since = None, time.time()
        while p.poll() is None:
            time.sleep(1)
            now = [os.path.getsize(share + '/' + w) if os.path.exists(share + '/' + w) else -1 for w in watch]
            if now != last:
                last, since = now, time.time()
            elif time.time() - since > quiet:
                p.kill()
                p.wait()
                break
    for f in os.listdir(WORK):
        if f == 'run-%s.img' % name or f.startswith('run-%s.img.' % name):
            os.remove(WORK + '/' + f)
    return share, os.path.exists(share + '/done')

def read(path):
    return open(path, errors='replace').read() if os.path.exists(path) else ''

def state_of(body, rc):
    found = SUMMARY.findall(body)
    if not found:
        return 'no summary'
    failures = sum(int(x[2]) for x in found)
    return '%d failures' % failures if failures else 'ok' if rc == '0' else 'bad exit'

def listing():
    share, _ = boot('list', [r'for %%f in (C:\Windows\bin\*_apitest.exe) do (echo ===EXE %%~nf>> M:\list.txt & "%%f" --list >> M:\list.txt 2>&1)'], ['list.txt'], 120)
    tests, mod = {}, None
    for l in read(share + '/list.txt').splitlines():
        if l.startswith('===EXE '):
            mod = l.split()[1].removesuffix('_apitest')
            tests[mod] = []
        elif mod and l.startswith('    '):
            tests[mod].append(l.strip())
    os.remove(share + '/list.txt')
    if not tests:
        sys.exit('no test programs on the disk: the image must be built with -DENABLE_ROSTESTS=TRUE')
    return tests

def program(mod, names):
    """{test: state}"""
    todo, result, turn = list(names), {}, 0
    shutil.rmtree('%s/share/%s' % (WORK, mod), ignore_errors=True)
    while todo and turn < 25:
        turn += 1
        lines = []
        for t in todo:
            lines += ['echo ===== %s>> M:\\%d.txt' % (t, turn), '"%s" %s >> M:\\%d.txt 2>&1' % (EXE % mod, t, turn),
                      r'>> M:\%d.txt echo ===== rc %%errorlevel%%' % turn]
        share, done = boot(mod, lines, ['%d.txt' % turn])
        cur, body, finished = None, [], 0
        for l in read('%s/%d.txt' % (share, turn)).splitlines():
            if l.startswith('===== rc '):
                if cur:
                    result[cur] = state_of('\n'.join(body), (l.split() + ['?'])[2])
                    finished, cur = finished + 1, None
            elif l.startswith('===== '):
                cur, body = l[6:].strip(), []
            else:
                body.append(l)
        if done:
            break
        err = read(share + '/k.err')
        shutil.copy(share + '/k.err', '%s/%d.err' % (share, turn))
        if cur:
            result[cur] = 'bugcheck' if 'bugcheck' in err.lower() or 'bug check' in err.lower() else 'hung'
            todo = todo[todo.index(cur) + 1:]
        elif finished:
            todo = todo[finished:]
        else:
            result[todo[0]] = 'never started'
            todo = todo[1:]
    for t in names:
        result.setdefault(t, 'not run')
    bad = {t: s for t, s in result.items() if s != 'ok'}
    print('%-16s %3d of %3d ok' % (mod, len(names) - len(bad), len(names)), flush=True)
    return result

def alone(key, desktop):
    """one test in a Windows of its own, with File Explorer first if desktop"""
    mod, test = key
    lines = ['start "" C:\\Windows\\explorer.exe', 'ping -n 8 127.0.0.1 >nul'] if desktop else []
    name = 'one-%s-%s' % (mod, test)
    shutil.rmtree('%s/share/%s' % (WORK, name), ignore_errors=True)
    share, done = boot(name, lines + ['"%s" %s > M:\\1.txt 2>&1' % (EXE % mod, test), r'>M:\rc.txt echo %errorlevel%'], ['1.txt', 'rc.txt'], 150)
    return state_of(read(share + '/1.txt'), read(share + '/rc.txt').strip()) if done else 'hung'

def load(path):
    rows = {}
    for l in open(path):
        if l.strip() and not l.startswith('#'):
            mod, test, state, desktop = l.rstrip('\n').split('\t')
            rows[mod, test] = (state, desktop)
    return rows

def run(mods):
    base()
    tests = listing()
    mods = mods or [m for m in tests if tests[m]]
    with ThreadPoolExecutor(4) as pool:
        got = dict(zip(mods, pool.map(lambda m: program(m, tests[m]), mods)))
    failed = [(m, t) for m in mods for t, s in got[m].items() if s != 'ok']
    print('%d tests failed; running them again with a desktop' % len(failed), flush=True)
    with ThreadPoolExecutor(4) as pool:
        again = dict(zip(failed, pool.map(lambda k: alone(k, True), failed)))
    with open(LAST, 'w') as f:
        for m in sorted(mods):
            for t, s in sorted(got[m].items()):
                f.write('%s\t%s\t%s\t%s\n' % (m, t, s, again.get((m, t), '-')))
    passed = sum(s == 'ok' or again.get((m, t)) == 'ok' for m in mods for t, s in got[m].items())
    print('%d of %d pass; written to %s' % (passed, sum(len(got[m]) for m in mods), os.path.relpath(LAST, ROOT)))

def compare(path):
    if not os.path.exists(BASELINE):
        sys.exit('no baseline; after a good run: tests/libernt/run.py accept')
    was, now = load(BASELINE), load(path)
    ok = lambda row: 'ok' in row
    broke = [k for k in sorted(now) if k in was and ok(was[k]) and not ok(now[k])]
    base()
    left, flaky = [], []
    for k in broke:
        (flaky if any(alone(k, d) == 'ok' for d in (False, True, False, True)) else left).append(k)
    def show(title, keys, rows):
        if keys:
            print('%s (%d):' % (title, len(keys)))
            for k in keys:
                print('  %-12s %-32s %s' % (k[0], k[1], ' / '.join(rows[k]) if k in rows else ''))
    show('REGRESSIONS: passed before, fail now', left, now)
    show('flaky: passed on another try', flaky, now)
    show('new tests that fail', [k for k in sorted(now) if k not in was and not ok(now[k])], now)
    show('tests that are gone', [k for k in sorted(was) if k not in now], was)
    show('pass now and did not', [k for k in sorted(now) if k in was and ok(now[k]) and not ok(was[k])], now)
    print('%d of %d pass (baseline: %d of %d), %d regressions' % (sum(map(ok, now.values())), len(now), sum(map(ok, was.values())), len(was), len(left)))
    sys.exit(bool(left))

if __name__ == '__main__':
    os.makedirs(WORK, exist_ok=True)
    cmd, rest = (sys.argv[1], sys.argv[2:]) if len(sys.argv) > 1 else ('', [])
    if cmd == 'run':
        run(rest)
    elif cmd == 'compare':
        compare(rest[0] if rest else LAST)
    elif cmd == 'accept':
        shutil.copy(LAST, BASELINE)
    else:
        sys.exit(__doc__)
