#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Windows records what the microphone hears. Here the microphone is a file, a 1000 Hz tone: the Mac's own is
not opened, and nothing is heard. tests/mic.py DISK: on a copy, without a window."""
import math, os, re, shutil, struct, subprocess, sys, tempfile, wave
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = 'libernt/output-Clang-arm64-debug-liberoxs-O2'; bad = 0
top = tempfile.mkdtemp(prefix='lxmic-'); disk = top + '/d.img'; share = top + '/share'
os.mkdir(share); subprocess.run(['cp', '-c', sys.argv[1], disk], check=True)
cc = os.environ.get('CC', os.path.expanduser('~/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang'))
subprocess.run([cc, '-O2', '-Wall', '-s', '-o', share + '/mic.exe', 'tests/mic.c', '-lwinmm'], check=True)
with wave.open(top + '/tone.wav', 'wb') as w:
    w.setnchannels(2); w.setsampwidth(2); w.setframerate(48000)
    w.writeframes(b''.join(struct.pack('<hh', v, v) for v in (int(10000 * math.sin(i * math.pi / 24)) for i in range(48000))))
e = dict(os.environ, LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1', LIBEROXS_SHARE=share, LIBEROXS_SOUND=top + '/played.wav',
         LIBEROXS_LOG='0', LIBEROXS_CLIPBOARD='0', LIBEROXS_TIMEOUT='90', MallocNanoZone='0', LIBEROXS_RUN='M:\\mic.exe')
e.pop('LIBEROXS_GUI', None)

def run(microphone):
    r = subprocess.run(['build/kstart', OUT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms'],
                       env=dict(e, LIBEROXS_MICROPHONE=microphone), stdin=subprocess.DEVNULL, capture_output=True, timeout=120)
    return r.stdout.decode('utf-8', 'replace').replace('\r', '')

def check(what, ok, more=''):
    global bad
    bad += not ok
    print('%-66s %s' % (what, 'ok' if ok else 'FAILED ' + repr(more)[-800:]), flush=True)

out = run(top + '/tone.wav')
m = re.search(r'frames (\d+) in (\d+) ms\ntone (\d+) Hz peak (\d+) gaps (\d+)', out)
check('a microphone, and two seconds from it', 'devices 1' in out and m and int(m[1]) == 96000 and 1800 <= int(m[2]) <= 2600, out)
check('the tone as it was: 1000 Hz, its loudness, no gaps', m and 990 <= int(m[3]) <= 1010 and 9000 <= int(m[4]) <= 11000 and m[5] == '0', out)
out = run('0')
check('LIBEROXS_MICROPHONE=0: none', 'devices 0' in out, out)
shutil.rmtree(top)
sys.exit(bad != 0)
