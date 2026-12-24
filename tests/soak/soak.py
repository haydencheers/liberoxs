#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""liberoxs kept busy for a long time, on a copy of a disk. Run tools/run-kstart.sh once first (it builds the host).

  soak.py [MINUTES] [--cpus N]            memory, files, threads, new code, Arm/x64/x86 programs, each pass checked
  soak.py [MINUTES] [--cpus N] --web DISK  Firefox (DISK has it, and logs on by itself): computing, video, pages

20 minutes and Windows' own number of processors unless said. Exit 0: it ran to the end, nothing was wrong
and nothing stood still. build/soak/: term.out or web.bmp (what it says), .err (the host's log), .txt (a line a
minute: processor time and memory of the host). The web part plays build/soak/share/v720.webm if there is one."""
import argparse, os, re, shutil, signal, subprocess, sys, time
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)
sys.path.insert(0, 'tests/libernt')
import run as libernt

a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
a.add_argument('minutes', nargs='?', type=float, default=20)
a.add_argument('--cpus', type=int)
a.add_argument('--web', metavar='DISK')
a = a.parse_args()
kind = 'web' if a.web else 'term'
work, share = 'build/soak', 'build/soak/share'
os.makedirs(share, exist_ok=True)
MINGW = os.path.expanduser('~/.local/opt/rosbe/llvm-mingw/bin/')

def build(name, source, chip, cpp=False):
    subprocess.run([MINGW + chip + '-w64-mingw32-clang' + '++' * cpp, '-D_WIN32_WINNT=0x0A00', '-O2', '-w', '-s', '-static',
                    '-o', '%s/%s.exe' % (share, name), source, '-lsynchronization'], check=True)

if kind == 'term':
    build('threads', 'bench/threads.c', 'aarch64')
    for chip in ('aarch64', 'x86_64', 'i686'):
        build('hello-' + chip, 'tests/soak/hello.c', chip)
        build('alert-' + chip, 'tests/soak/alert.c', chip)
    for chip in ('x86_64', 'i686'):    # they make x86 code
        build('jit-' + chip, 'tests/soak/jit.c', chip)
        build('checks-' + chip, 'tests/intel/checks.cpp', chip, cpp=True)
shutil.copy('tests/soak/soak.cmd', share)
shutil.copy('tests/soak/soak.html', share)

disk = '%s/%s.img' % (work, kind)
subprocess.run(['cp', '-c', a.web or libernt.base(), disk], check=True)
env = {k: v for k, v in os.environ.items() if not k.startswith('LIBEROXS_')}
env.update(MallocNanoZone='0', LIBEROXS_SOUND='none', LIBEROXS_CLIPBOARD='0', LIBEROXS_LOG='60000', LIBEROXS_SHARE=share,
           LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1', LIBEROXS_TIMEOUT=str(int(a.minutes * 60) + 120))
if a.cpus:
    env['LIBEROXS_CPUS'] = str(a.cpus)
cpus = a.cpus or 2
if kind == 'web':
    script = 'wait 20' + '; wait 30; shot %s/web' % work * int(a.minutes * 2 + 1) + '; close'
    env.update(LIBEROXS_GUI='headless', LIBEROXS_SCRIPT=script,
               LIBEROXS_RUN=r'"%SystemDrive%\Program Files\Mozilla Firefox\firefox.exe" --wait-for-browser file:///M:/soak.html')
else:
    env['LIBEROXS_RUN'] = r'cmd /c M:\soak.cmd %d' % cpus

out, err = '%s/%s.out' % (work, kind), '%s/%s.err' % (work, kind)
watch = '%s/web.bmp' % work if kind == 'web' else out    # it changes as long as the work goes on
if kind == 'web' and os.path.exists(watch):
    os.remove(watch)

def state():
    try:
        with open(watch, 'rb') as f:
            return hash(f.read())
    except FileNotFoundError:
        return None

start = changed = noted = time.time()
last, wrong = state(), []
with open(out, 'wb') as o, open(err, 'wb') as e, open('%s/%s.txt' % (work, kind), 'w') as minute:
    p = subprocess.Popen(['build/kstart', libernt.BUILT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms'],
                         env=env, stdin=subprocess.DEVNULL, stdout=o, stderr=e)
    try:
        while p.poll() is None and time.time() - start < a.minutes * 60:
            time.sleep(5)
            now = state()
            if now != last:
                last, changed = now, time.time()
            if time.time() - noted >= 60:
                noted = time.time()
                minute.write(subprocess.run(['ps', '-o', 'etime=,time=,rss=', '-p', str(p.pid)], capture_output=True, text=True).stdout)
                minute.flush()
            if time.time() - changed > 180 and p.poll() is None:
                wrong.append('stood still for three minutes (what it was doing: %s)' % err)
                p.send_signal(signal.SIGALRM)    # kstart says where it is
                time.sleep(10)
                break
        if p.poll() is not None:
            wrong.append('it ended by itself after %.0f s, with %d' % (time.time() - start, p.returncode))
    finally:
        if p.poll() is None:
            p.kill()
        p.wait()

if kind == 'term':
    text = open(out, errors='replace').read()
    wrong += sorted(set(re.findall(r'SOAK WRONG in pass \d+: \S+', text)))[:20]
    passes = len(re.findall(r'SOAK pass \d+ bad', text))
    if not passes:
        wrong.append('not one pass finished')
    print('%d passes in %.0f minutes, %d processors' % (passes, (time.time() - start) / 60, cpus))
else:
    print('the page as it last was: %s/web.bmp; it says WRONG and a number, which should be 0' % work)
for w in wrong:
    print('WRONG: ' + w)
os.remove(disk)
print('failed' if wrong else 'ok')
sys.exit(bool(wrong))
