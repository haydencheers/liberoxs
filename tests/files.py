#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Files copied in Windows reach the Mac's clipboard (lxagent.c, kshare.c). tests/files.py DISK: on a copy, without a window.
The clipboard of the Mac is not touched: the host says what it would get."""
import glob, hashlib, os, shutil, subprocess, sys, tempfile
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = 'libernt/output-Clang-arm64-debug-liberoxs-O2'; bad = 0
top = tempfile.mkdtemp(prefix='lxfiles-'); disk = top + '/d.img'; share = top + '/share'; tmp = top + '/tmp'
os.mkdir(share); os.mkdir(tmp); subprocess.run(['cp', '-c', sys.argv[1], disk], check=True)
cc = os.environ.get('CC', os.path.expanduser('~/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang'))
subprocess.run([cc, '-O2', '-Wall', '-s', '-municode', '-o', share + '/files.exe', 'tests/files.c'], check=True)
open(share + '/mac.txt', 'w').write('the Mac\'s own')
big = os.urandom(1 << 20) * 100; open(share + '/big.bin', 'wb').write(big)
stale = tmp + '/liberoxs-copied-99999999-AAAAAA'; os.makedirs(stale + '/1'); open(stale + '/1/x', 'w').write('x'); os.utime(stale, (1, 1))
live = tmp + '/liberoxs-copied-%d-AAAAAA' % os.getpid(); os.makedirs(live + '/1'); os.utime(live, (1, 1))
open(share + '/t.cmd', 'w', newline='\r\n').write('''@echo off
set F=M:\\files.exe
md %SystemDrive%\\t\\dir\\deep & md %SystemDrive%\\t\\two
echo one> "%SystemDrive%\\t\\with space.txt"
echo deep> %SystemDrive%\\t\\dir\\deep\\d.txt
echo other> %SystemDrive%\\t\\two\\same.txt
echo this> %SystemDrive%\\t\\same.txt
type nul > %SystemDrive%\\t\\empty
copy M:\\big.bin %SystemDrive%\\t\\big.bin > nul
M:\\files.exe "%SystemDrive%\\t\\with space.txt" %SystemDrive%\\t\\dir %SystemDrive%\\t\\empty
ping -n 4 127.0.0.1 > nul
%F% %SystemDrive%\\t\\same.txt %SystemDrive%\\t\\two\\same.txt
ping -n 4 127.0.0.1 > nul
%F% M:\\mac.txt
ping -n 3 127.0.0.1 > nul
%F% %SystemDrive%\\t\\nothing.txt
ping -n 3 127.0.0.1 > nul
%F% %SystemDrive%\\t\\big.bin
echo ready> M:\\ready
ping -n 9 127.0.0.1 > nul
for %%i in (1 2 3 4 5 6) do %F% %SystemDrive%\\t\\same.txt & ping -n 2 127.0.0.1 > nul
%F% %SystemDrive%\\t\\big.bin
%F% %SystemDrive%\\t\\empty
ping -n 5 127.0.0.1 > nul
''')
def run(script, **more):
    e = dict(os.environ, TMPDIR=tmp, LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1', LIBEROXS_GUI='headless', LIBEROXS_SCRIPT=script, LIBEROXS_SHARE=share,
             LIBEROXS_SOUND='none', LIBEROXS_LOG='0', LIBEROXS_TIMEOUT='90', MallocNanoZone='0', LIBEROXS_RUN='cmd /c M:\\t.cmd', **more)
    return subprocess.run(['build/kstart', OUT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms'], env=e, stdin=subprocess.DEVNULL, capture_output=True).stderr.decode('utf-8', 'replace')
def check(what, ok, more=''):
    global bad
    bad += not ok; print('%-66s %s' % (what, 'ok' if ok else 'FAILED ' + repr(more)[-1200:]), flush=True)
p = sys.argv[2] if len(sys.argv) > 2 else 'until %s/ready; wait 2; leave; wait 1' % share
err = run(p); lines = [l for l in err.split('\n') if l.startswith('clipboard: ')]
groups = []
for l in lines:
    if l.startswith('clipboard: Windows has files'): groups.append([] if l.endswith(':') else ['later'])
    elif groups: groups[-1].append(l[len('clipboard: file '):])
names = [[os.path.basename(f) for f in g] for g in groups]
check('a file with a space, a folder, an empty file', names[:1] == [['dir', 'empty', 'with space.txt']], lines)
check('two of the same name: both', len(names) > 1 and len(set(names[1])) == 2, lines)
check('the Mac\'s own file: itself, not a copy', len(groups) > 2 and groups[2] == [os.path.realpath(share) + '/mac.txt'], lines)
check('a file that is not there: nothing given', 'nothing.txt' not in str(names), lines)
i = groups.index(['later'], 4) if ['later'] in groups[4:] else -1
check('100 MB: not at once', i > 0, lines)
check('100 MB: when the user leaves, and only then', i > 0 and names[i + 1:i + 2] == [['big.bin']], lines)
check('a stale copy is not given after a newer one', names[-1:] == [['empty']], lines)
left = [d for d in glob.glob(tmp + '/liberoxs-copied-*') if d not in (stale, live)]
kept = sorted(os.listdir(left[0]), key=int) if left else []
check('the last copy stays for the Mac, the others are gone', len(kept) == 1 and os.path.exists(left[0] + '/' + kept[0] + '/empty'), (left, kept))
check('what an earlier run left is removed, a running one\'s is not', not os.path.exists(stale) and os.path.exists(live))
open(share + '/t.cmd', 'w', newline='\r\n').write('M:\\files.exe %SystemDrive%\\t\\dir %SystemDrive%\\t\\same.txt\r\nping -n 5 127.0.0.1 > nul\r\n')
err = run('wait 1'); f = [l[len('clipboard: file '):] for l in err.split('\n') if l.startswith('clipboard: file ')]
check('contents, and folders within folders', len(f) == 2 and open(f[0] + '/deep/d.txt').read() == 'deep\n' and open(f[1]).read() == 'this\n', (f, err[-500:]))
err = run('wait 1', LIBEROXS_CLIPBOARD='0'); check('--no-clipboard: nothing', 'clipboard: ' not in err, err[-600:])
shutil.rmtree(top); print('%d failed' % bad); sys.exit(bad != 0)
