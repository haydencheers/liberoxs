#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The rules of an environment (tools/liberoxs --set network=off, files=read, clipboard=off, and the options for one start).
tests/rules.py DISK: about a minute, with environments of its own in a temporary folder, without a window.
A program in Windows tries what the rules are about, in a shared folder and in one whose file was dropped; without the
rules all of it has to work, or a refusal would prove nothing."""
import glob, os, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))); bad = 0
top = os.path.realpath(tempfile.mkdtemp(prefix='lxrules-', dir='/tmp')); home = top + '/home'
pin = [l.split()[2] for l in open('UPSTREAM') if l.startswith('libernt ')][0]
image = os.stat('libernt/output-Clang-arm64-debug-liberoxs-O2/LiberNT.img')
CC = os.path.expanduser('~/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang')
for exe, libs in (('rules', ['-liphlpapi', '-lws2_32']), ('files', ['-municode'])):
    subprocess.run([CC, '-O2', '-Wall', '-s', '-o', top + '/%s.exe' % exe, 'tests/%s.c' % exe] + libs, check=True)
clean = {k: v for k, v in os.environ.items() if not k.startswith('LIBEROXS_')}

def check(what, ok, more=''):
    global bad
    bad += not ok; print('%-74s %s' % (what, 'ok' if ok else 'FAILED ' + repr(more)[-1500:]), flush=True)
def tool(*args, **env):
    r = subprocess.run(['tools/liberoxs', *args], env=dict(clean, LIBEROXS_HOME=home, **env), stdin=subprocess.DEVNULL, capture_output=True, timeout=300)
    return r.returncode, (r.stdout + r.stderr).decode('utf-8', 'replace')
def make(name):
    d = home + '/envs/' + name; os.makedirs(d); subprocess.run(['cp', '-c', sys.argv[1], d + '/disk.img'], check=True)
    open(d + '/disk.img.pin', 'w').write(pin + '\n')
    open(d + '/disk.img.built', 'w').write('%d %d %d\n' % (image.st_ino, image.st_mtime, image.st_size))
def fill(d):
    os.makedirs(d + '/empty')
    for n in ('old', 'gone', 'moved', 'once', 'two'): open('%s/%s.txt' % (d, n), 'w').write('old')
def state(d):
    return {f: (os.stat(f).st_mtime, open(f, 'rb').read() if os.path.isfile(f) else None) for f in sorted(glob.glob(d + '/**', recursive=True))}

def run(name, options=(), **env):
    """what the program could do in the shared folder and in the dropped one, whether anything changed there, what the host said"""
    d = '%s/%s' % (top, name); share, given, tmp = d + '/share', d + '/given', d + '/tmp'
    fill(share + '/a'); fill(given); os.makedirs(tmp)
    for exe in ('rules.exe', 'files.exe'): shutil.copy(top + '/' + exe, share)
    # what it finds goes where files copied in Windows go: Windows may always write there
    open(share + '/t.cmd', 'w', newline='\r\n').write('@echo off\nM:\\rules.exe M:\\a M:\\Dropped\\Copied\\shared.txt\nM:\\rules.exe M:\\Dropped\\given M:\\Dropped\\Copied\\given.txt\n'
        'M:\\files.exe C:\\rules.txt\nping -n 5 127.0.0.1 > nul\n')
    before = state(share), state(given)
    code, text = tool('--env', name, '--share', share, *options, '--window', 'cmd /c M:\\t.cmd', TMPDIR=tmp, LIBEROXS_GUI='headless', LIBEROXS_VERBOSE='1',
                      LIBEROXS_SCRIPT='wait 3; drop %s/old.txt; wait 1' % given, LIBEROXS_SOUND='none', LIBEROXS_TIMEOUT='150', **env)
    log = home + '/envs/%s/liberoxs.log' % name
    if os.path.exists(log): text += open(log, errors='replace').read()
    found = []
    for n in ('shared', 'given'):
        f = glob.glob(tmp + '/liberoxs-copied-*/%s.txt' % n)
        lines = [l.split(': ') for l in open(f[0]).read().splitlines()] if f else []
        found.append({w: r.split() for w, r in lines})
    return found, (state(share), state(given)) == before, text

try:
    for n in ('free', 'ruled', 'once'): make(n)
    # ---- the command
    for bad_one in ('network=maybe', 'files=none', 'clipboard=', 'colour=red'):
        code, text = tool('--env', 'free', '--set', bad_one); check('--set %s: refused' % bad_one, code == 2, text)
    code, text = tool('--env', 'ruled', '--set', 'network=off', '--set', 'files=read', '--set', 'clipboard=off'); check('--set with the three rules', code == 0, text)
    rows = {l.split('\t')[0]: l.split('\t')[10:] for l in tool('--envs', '--plain')[1].splitlines()}
    check('they are listed, for that one only', rows == {'free': ['1', '1', '1'], 'ruled': ['0', '0', '0'], 'once': ['1', '1', '1']}, rows)
    code, text = tool('--env', 'ruled', '--publish', '8099:80', 'cmd /c ver'); check('--publish without a network: refused', code == 2 and 'network' in text, text)
    code, text = tool('--env', 'new', '--new', '--no-network'); check('an option for one start with --new: refused', code == 2 and not os.path.exists(home + '/envs/new'), text)
    code, text = tool('--env', 'copy', '--from', 'ruled', '--new', '--set', 'clipboard=on')
    rows = {l.split('\t')[0]: l.split('\t')[10:] for l in tool('--envs', '--plain')[1].splitlines()}
    check('a copy has the rules, but for the one it was given anew', rows.get('copy') == ['0', '1', '0'], (text, rows))
    with open(home + '/envs/free/disk.img') as held:
        code, text = tool('--env', 'free', '--read-only', 'cmd /c ver'); check('an option for a Windows that runs already: refused', code == 1 and 'running already' in text, text)
    # ---- in Windows, three at a time
    with ThreadPoolExecutor(3) as pool:
        # what is in the environment of the shell cannot lift a rule
        jobs = [pool.submit(run, 'free'), pool.submit(run, 'ruled', LIBEROXS_NET='on', LIBEROXS_CLIPBOARD='1', LIBEROXS_FILES='write'),
                pool.submit(run, 'once', ('--no-network', '--read-only', '--no-clipboard'))]
        free, ruled, once = [j.result() for j in jobs]
    for i, where in enumerate(('shared folder', 'dropped file\'s folder')):
        no = [w for w, r in free[0][i].items() if r[0] != 'yes']
        check('no rules, %s: all of it works' % where, 'end' in free[0][i] and not no, (free[0][i], free[2][-900:]))
        for name, r in (('rules', ruled), ('options', once)):
            f = r[0][i]
            check('%s, %s: it can be read' % (name, where), all(f.get(w, ['no'])[0] == 'yes' for w in ('read', 'copy out', 'end')), (f, r[2][-900:]))
            rest = {w: v for w, v in f.items() if w not in ('read', 'copy out', 'end', 'reach the router')}
            # 5: access denied, what a program expects to hear
            check('%s, %s: %d ways to change it are refused' % (name, where, len(rest)), len(rest) == len(free[0][i]) - 4 and all(v == ['no', '5'] for v in rest.values()), rest)
            check('%s, %s: no network' % (name, where), f.get('reach the router', ['yes'])[0] == 'no', f)
    check('no rules: a copied file reaches the clipboard', 'clipboard: file ' in free[2], free[2][-900:])
    for name, r in (('rules', ruled), ('options', once)):
        check('%s: nothing on the Mac has changed' % name, r[1])
        check('%s: nothing reaches the clipboard' % name, 'clipboard: ' not in r[2], r[2][-900:])
    check('(without them it has)', not free[1])
    # ---- and back; what needs a folder to write to still has it
    code, text = tool('--env', 'ruled', '--set', 'disk=70'); check('a larger disk, with the rules on', code == 0 and '70 GB' in text, text)
    tool('--env', 'ruled', '--set', 'network=on', '--set', 'files=write')
    code, text = tool('--env', 'ruled', 'ping', '-n', '4', '10.0.2.2', LIBEROXS_TIMEOUT='60'); check('network=on again: the router answers', 'TTL=' in text, text)
finally:
    shutil.rmtree(top)
print('%d failed' % bad); sys.exit(bad != 0)
