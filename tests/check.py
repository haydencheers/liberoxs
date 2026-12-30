#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Is this build of liberoxs sound? Everything on copies of disks made from the built image.

  check.py quick   about 10 minutes: the sandbox, starts, terminals, log on, files, rules, Intel programs, graphics
  check.py full    quick, then LiberNT's own tests against the baseline (about an hour more),
                   then 20 minutes of the long run (soak/soak.py)

Run tools/run-kstart.sh once first (it builds the host). Exit 0: all passed. build/tests/*.log has each part."""
import os, re, subprocess, sys, time
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)
sys.path.insert(0, 'tests/libernt')
import run as libernt
os.makedirs(libernt.WORK + '/share', exist_ok=True)
MINGW = os.path.expanduser('~/.local/opt/rosbe/llvm-mingw/bin/')
bad = []

def step(name, command):
    t = time.time()
    with open('build/tests/%s.log' % name, 'w') as log:
        code = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT).returncode
    print('%-16s %-6s %4.0f s' % (name, 'FAILED' if code else 'ok', time.time() - t), flush=True)
    if code:
        bad.append(name)
        print('  ' + '\n  '.join(open('build/tests/%s.log' % name, errors='replace').read().splitlines()[-8:]))

def graphics():
    """OpenGL, Direct3D 9 and Vulkan, by Arm, x64 and x86 programs, and Direct3D 10 and 11: every pixel right"""
    share = libernt.WORK + '/share/gpu'
    os.makedirs(share, exist_ok=True)
    lines = ['set LIBEROXS_D3D=', 'set LIBEROXS_DCOMP=']	# (libernt.boot turns DXVK off, and DirectComposition on)
    new = os.path.exists('build/kk/libvulkan_kosmickrisp.dylib') and os.path.exists('build/direct3d/arm64/d3d11.dll')
    d3d1x = [(t, ['-l' + t[:5], '-ldxgi', '-ld3dcompiler', '-lgdi32', '-ldxguid', '-luuid']) for t in ('d3d10', 'd3d11gpu')]
    for chip, c in (('arm', 'aarch64'), ('x64', 'x86_64'), ('x86', 'i686')):
        for test, libs in (('gl', ['-lopengl32', '-lgdi32']), ('d3d9', ['-ld3d9', '-ld3dcompiler', '-lgdi32']), ('vk', [])) + (tuple(d3d1x) if new else ()):
            exe = '%s-%s.exe' % (test, chip)
            subprocess.run([MINGW + c + '-w64-mingw32-clang', '-O2', '-w', '-s', '-Ilibernt/submodules/mesa/include',
                            '-o', share + '/' + exe, 'tests/gpu/%s.c' % test] + libs, check=True)
            lines += ['echo == %s >> M:\\1.txt' % exe, 'M:\\%s >> M:\\1.txt 2>&1' % exe, r'>> M:\1.txt echo == rc %errorlevel%']
        if new:	# as a program made with Chromium paints without a GPU
            exe = 'swcomp-%s.exe' % chip
            subprocess.run([MINGW + c + '-w64-mingw32-clang++', '-O2', '-w', '-s', '-static', '-o', share + '/' + exe, 'tests/gpu/swcomp.cpp',
                            '-ld3d11', '-ldxgi', '-ldcomp', '-lgdi32', '-ldxguid', '-luuid'], check=True)
            lines += ['echo == %s >> M:\\1.txt' % exe, 'M:\\%s >> M:\\1.txt 2>&1' % exe, r'>> M:\1.txt echo == rc %errorlevel%']
    if os.path.exists(share + '/1.txt'):
        os.remove(share + '/1.txt')
    _, done = libernt.boot('gpu', lines, ['1.txt'], 90)
    text = libernt.read(share + '/1.txt')
    good = done and text.count('== rc 0') == (18 if new else 9) and 'Venus' in text
    good = good and len(re.findall('Direct3D 1[01], "Virtio-GPU Venus', text)) == (6 if new else 0)
    open('build/tests/graphics.log', 'w').write(text)
    print('%-16s %s' % ('graphics', 'ok' if good else 'FAILED (build/tests/graphics.log)'), flush=True)
    if not good:
        bad.append('graphics')

if len(sys.argv) != 2 or sys.argv[1] not in ('quick', 'full'):
    sys.exit(__doc__)
disk = libernt.base()
step('sandbox', ['python3', 'tests/sandbox.py'])
step('starts', ['python3', 'tests/starts.py', '36', disk])
step('terminals', ['python3', 'tests/terms.py', disk])
step('terminals-desk', ['python3', 'tests/terms.py', disk, 'desktop'])
step('login', ['python3', 'tests/login.py', disk])
step('files', ['python3', 'tests/files.py', disk])
step('rules', ['python3', 'tests/rules.py', disk])
step('locks', ['python3', 'tests/locks.py', disk])
step('pipes', ['python3', 'tests/pipes.py', disk])
step('microphone', ['python3', 'tests/mic.py', disk])
step('intel', ['sh', 'tools/test-intel.sh'])
graphics()
if sys.argv[1] == 'full':
    step('libernt-run', ['python3', 'tests/libernt/run.py', 'run'])
    step('libernt-compare', ['python3', 'tests/libernt/run.py', 'compare'])
    step('soak', ['python3', 'tests/soak/soak.py', '20'])
print('FAILED: ' + ', '.join(bad) if bad else 'all passed')
sys.exit(bool(bad))
