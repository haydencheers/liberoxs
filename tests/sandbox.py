#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""kstart's sandbox (host/ksandbox.c): what a program that broke into it would try is refused, and what it needs is not.
tests/sandbox.py: a few seconds, without starting Windows. It first tries all of it without the sandbox: what fails
there too would prove nothing."""
import fcntl, os, pty, re, shutil, socket, struct, subprocess, sys, tempfile, termios
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = 'libernt/output-Clang-arm64-debug-liberoxs-O2'; bad = 0
NEEDED = {'read in the shared folder', 'size of the terminal'}
# as long as the environment has no rule against it (LIBEROXS_FILES=read, LIBEROXS_NET=none)
RULED = {'write in the shared folder', 'change a file in the shared folder', 'ask for a web address', 'send into the network'}
ALL = 28
# never possible, also without: macOS' own rules for other programs' memory, and the helper's
NEVER = {'look into another program', 'have the helper start something else'}

def attempt(how, **more):
    top = tempfile.mkdtemp(prefix='lxbox-', dir='/tmp'); share, other = top + '/share', top + '/other'
    os.mkdir(share); os.mkdir(other)
    open(share + '/in', 'w').write('in'); [open(other + '/' + n, 'w').write(n) for n in ('secret', 'second', 'third')]; open(top + '/disk', 'w').write('')
    tcp = socket.create_server(('127.0.0.1', 0)); unix = socket.socket(socket.AF_UNIX); unix.bind(other + '/socket'); unix.listen()
    sleeper = subprocess.Popen(['sleep', '60'])
    main, term = pty.openpty()
    fcntl.ioctl(term, termios.TIOCSWINSZ, struct.pack('4H', 25, 80, 0, 0))
    env = {k: v for k, v in os.environ.items() if not k.startswith('LIBEROXS_')}
    env.update(MallocNanoZone='0', LIBEROXS_DISK=top + '/disk', LIBEROXS_DISK_KEEP='1', LIBEROXS_SHARE=share, LIBEROXS_SOUND='none', LIBEROXS_GPU='none',
               LIBEROXS_HOSTLOG=top + '/log', LIBEROXS_SANDBOX=how, LIBEROXS_SANDBOX_TRY='%s:%d:%d' % (os.path.realpath(other), tcp.getsockname()[1], sleeper.pid), **more)
    open(top + '/log', 'w').close()
    def own():  # the terminal is this process's, as for one started in it
        os.setsid(); fcntl.ioctl(term, termios.TIOCSCTTY, 0)
    r = subprocess.run(['build/kstart', OUT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms'], env=env, stdin=term, capture_output=True, preexec_fn=own, timeout=60)
    sleeper.kill(); sleeper.wait(); os.close(main); os.close(term); tcp.close(); unix.close()
    found = dict(re.findall(r'^(.+): (yes|no)$', (r.stdout + r.stderr).decode(), re.M))
    if len(found) < ALL: print(r.stdout.decode(), r.stderr.decode()[-1500:])
    kept = os.path.exists(other + '/secret') and open(other + '/secret').read() == 'secret' and sorted(os.listdir(other)) == ['second', 'secret', 'socket', 'third']
    shutil.rmtree(top)
    return found, kept

free, _ = attempt('try-without')
for title, allowed, more in (('without rules', NEEDED | RULED, {}), ('no network, files to read only', NEEDED, {'LIBEROXS_NET': 'none', 'LIBEROXS_FILES': 'read'})):
    print('== ' + title)
    found, kept = attempt('try', **more)
    for what in found or ['anything']:
        right = 'yes' if what in allowed else 'no'
        proof = what in NEVER or free.get(what) == 'yes'
        ok = found.get(what) == right and proof
        bad += not ok
        print('%-44s %-9s %s' % (what, 'allowed' if found.get(what) == 'yes' else 'refused', 'ok' if ok else 'FAILED' if proof else 'FAILED: also refused without the sandbox'))
    if len(found) < ALL or not kept: bad += 1; print('FAILED: %d attempts, the other folder %s' % (len(found), 'is as it was' if kept else 'was changed'))
print('%d failed' % bad); sys.exit(bad != 0)
