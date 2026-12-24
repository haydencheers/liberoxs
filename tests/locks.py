#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Sharing rules and byte-range locks on the Mac folder, and the same program on Windows' own disk
(NTFS) to say the program is right. tests/locks.py DISK: on a copy, without a window."""
import os, shutil, subprocess, sys, tempfile
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = 'libernt/output-Clang-arm64-debug-liberoxs-O2'
top = tempfile.mkdtemp(prefix='lxlocks-'); disk = top + '/d.img'; share = top + '/share'
os.mkdir(share); subprocess.run(['cp', '-c', sys.argv[1], disk], check=True)
cc = os.environ.get('CC', os.path.expanduser('~/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang'))
subprocess.run([cc, '-O2', '-Wall', '-s', '-o', share + '/locks.exe', 'tests/locks.c'], check=True)
open(share + '/t.cmd', 'w', newline='\r\n').write('''@echo off
md %SystemDrive%\\t
M:\\locks.exe %SystemDrive%\\t > M:\\ntfs.txt 2>&1
M:\\locks.exe M:\\ > M:\\mac.txt 2>&1
''')
e = dict(os.environ, LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1', LIBEROXS_SHARE=share, LIBEROXS_SOUND='none', LIBEROXS_LOG='0',
         LIBEROXS_CLIPBOARD='0', LIBEROXS_TIMEOUT='90', MallocNanoZone='0', LIBEROXS_RUN='cmd /c M:\\t.cmd')
e.pop('LIBEROXS_GUI', None)
subprocess.run(['build/kstart', OUT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms'], env=e, stdin=subprocess.DEVNULL, capture_output=True)
bad = 0
for name, what in (('ntfs', 'on NTFS'), ('mac', 'on the Mac folder')):
    try: lines = open(share + '/%s.txt' % name, errors='replace').read().split('\n')
    except OSError: lines = []
    ok = '0 failed' in lines
    bad += not ok
    print('%-66s %s' % (what, 'ok' if ok else 'FAILED'))
    if not ok: print('\n'.join(l for l in lines if 'FAILED' in l or 'failed' in l))
shutil.rmtree(top); sys.exit(bad != 0)
