#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A program in a pipe gets and gives plain bytes: no screen codes, a real end of input, errors apart.
tests/pipes.py DISK: on a copy, without a window."""
import os, shutil, subprocess, sys, tempfile, time
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = 'libernt/output-Clang-arm64-debug-liberoxs-O2'; bad = 0
top = tempfile.mkdtemp(prefix='lxpipes-'); disk = top + '/d.img'; share = top + '/share'
os.mkdir(share); subprocess.run(['cp', '-c', sys.argv[1], disk], check=True)
open(share + '/e.cmd', 'w', newline='\r\n').write('@echo off\necho out\necho err>&2\nexit /b 3\n')
e = dict(os.environ, LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1', LIBEROXS_SHARE=share, LIBEROXS_SOUND='none', LIBEROXS_LOG='0',
         LIBEROXS_CLIPBOARD='0', LIBEROXS_TIMEOUT='90', MallocNanoZone='0', LIBEROXS_QUIET='1', LIBEROXS_HOSTLOG=top + '/host.log')
e.pop('LIBEROXS_GUI', None)
KSTART = ['build/kstart', OUT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms']

def run(command, input=b'', **how):
    return subprocess.run(KSTART, env=dict(e, LIBEROXS_RUN=command), input=input, timeout=120, **(how or {'capture_output': True}))

def check(what, ok, more=''):
    global bad
    bad += not ok
    print('%-66s %s' % (what, 'ok' if ok else 'FAILED ' + repr(more)[-800:]), flush=True)

r = run('cmd /c echo hello')
check('output is the program\'s and nothing else', r.stdout == b'hello\r\n' and not r.stderr, (r.stdout, r.stderr))
r = run('cmd /c M:\\e.cmd')
check('errors come apart, and the exit code', (r.stdout, r.stderr, r.returncode) == (b'out\r\n', b'err\r\n', 3), (r.stdout, r.stderr, r.returncode))
r = run('cmd /c M:\\e.cmd', stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
check('2>&1: both, in order', r.stdout == b'out\r\nerr\r\n', r.stdout)
r = run('sort', b'b\r\nc\r\na\r\n')
check('input has an end', r.stdout == b'a\r\nb\r\nc\r\n', (r.stdout, r.stderr))
lines = b''.join(b'line %d\r\n' % i for i in range(20000))
r = run('findstr /r .', lines)
check('%d bytes through, unchanged' % len(lines), r.stdout == lines, (len(r.stdout), r.stdout[:100], r.stderr[:200]))
r = run('cmd /c chcp')
check('the code page is UTF-8, for programs that go by it', r.stdout == b'Active code page: 65001\r\n', r.stdout)
# a second terminal of the same Windows
first = subprocess.Popen(KSTART, env=dict(e, LIBEROXS_RUN='cmd /c ping -n 25 127.0.0.1'), stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(12)
r = run('cmd /c M:\\e.cmd')
check('in a terminal that joined, too', (r.stdout, r.returncode) == (b'out\r\n', 3) and b'err\r\n' in r.stderr, (r.stdout, r.stderr, r.returncode))
first.wait(timeout=90)
shutil.rmtree(top)
sys.exit(bad != 0)
