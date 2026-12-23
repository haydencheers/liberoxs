#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Several terminals in one running Windows (host/kterm.c).
tests/terms.py DISK [desktop]: works on a copy of DISK, which must have started before."""
import fcntl, os, pty, re, select, struct, subprocess, sys, termios, threading, time
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = 'libernt/output-Clang-arm64-debug-liberoxs-O2'
KSTART = ['build/kstart', OUT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms']
desktop = len(sys.argv) > 2
disk = 'build/terms-%d.img' % os.getpid()
subprocess.run(['cp', '-c', sys.argv[1], disk], check=True)
ENV = dict(os.environ, LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1', LIBEROXS_TIMEOUT='100', LIBEROXS_LOG='0', MallocNanoZone='0',
           LIBEROXS_SOUND='none', LIBEROXS_HOSTLOG='build/terms.log')
for k in ('LIBEROXS_RUN', 'LIBEROXS_GUI'): ENV.pop(k, None)
bad = 0

def check(what, ok, more=''):
    global bad
    bad += not ok
    print('%-52s %s' % (what, 'ok' if ok else 'FAILED  ' + repr(more)[-700:]), flush=True)

class Term:
    def __init__(self, run=None, size=(100, 30), **env):
        e = dict(ENV, **env)
        if run: e['LIBEROXS_RUN'] = run
        self.out, self.code = b'', None
        self.pid, self.fd = pty.fork()
        if not self.pid: os.execve(KSTART[0], KSTART, e)
        self.size(*size)
    def size(self, c, r): fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack('HHHH', r, c, 0, 0))
    def text(self): return re.sub(rb'\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07]*\x07', b'', self.out).decode('utf-8', 'replace')
    def pump(self, limit, until=None, start=0):
        end = time.time() + limit
        while time.time() < end:
            if until and until in self.text()[start:]: return True
            if select.select([self.fd], [], [], 0.05)[0]:
                try: d = os.read(self.fd, 65536)
                except OSError: d = b''
                if not d:
                    if self.code is None: self.code = os.waitstatus_to_exitcode(os.waitpid(self.pid, 0)[1])
                    return bool(until) and until in self.text()[start:]
                self.out += d
        return False
    def do(self, line, until, limit=15):
        n = len(self.text()); os.write(self.fd, line.encode()); return self.pump(limit, until, n)
    def end(self, limit=20): self.pump(limit); return self.code

first = Term(LIBEROXS_GUI='headless', LIBEROXS_SCRIPT='wait 80') if desktop else Term()
if not desktop: check('the first terminal has a prompt', first.pump(30, '>'), first.out)
else: time.sleep(1)
t = time.time(); a = Term()
check('a second one joins', a.pump(40, '>'), a.out); print('    after %.2f s' % (time.time() - t))
check('it types and reads', a.do('echo one-%OS%\r', 'one-Windows_NT'), a.out)
u = Term('whoami'); u.end(); who = [l.strip() for l in u.text().split('\n') if '\\' in l]
check('it runs as Windows\' user', who and 'administrator' in who[0], u.out); print('    ', who)
b = Term('cmd /c exit 7'); check('a command\'s exit code', b.end() == 7, (b.code, b.out))
n = Term('cmd /c echo Zürich-日本'); n.end(); check('letters beyond ASCII in a command', 'Zürich-日本' in n.text().replace('"', ''), n.text())
e = dict(ENV, LIBEROXS_RUN='sort')
p = subprocess.run(KSTART, env=e, input=b'pear\r\napple\r\n', capture_output=True, timeout=30)
check('input from a pipe', p.returncode == 0 and b'apple' in p.stdout and p.stdout.index(b'apple') < p.stdout.rindex(b'pear'), (p.returncode, p.stdout, p.stderr))
v = Term('whoami', LIBEROXS_USER='system'); v.end(); check('--system' + (' changes nothing on the desktop' if desktop else ''), ('system' in v.text()) != desktop, v.out)
a.size(133, 41); time.sleep(.6)
check('a new size arrives', a.do('mode con\r', '133'), a.out[-600:])
if not desktop:
    first.size(121, 33); time.sleep(.8); check('also in the first', first.do('mode con\r', '121'), first.out[-600:])
t = time.time(); m = [Term('cmd /c echo number-%d & exit %d' % (i, i)) for i in range(10, 20)]
codes = [None] * 10
def run(i): codes[i] = m[i].end(60)
w = [threading.Thread(target=run, args=(i,)) for i in range(10)]; [x.start() for x in w]; [x.join() for x in w]
check('ten at once', codes == list(range(10, 20)) and all('number-%d' % (i + 10) in m[i].text() for i in range(10)), codes); print('    in %.1f s' % (time.time() - t))
ok = sum(Term('cmd /c exit 3').end() == 3 for _ in range(20)); check('twenty one after the other', ok == 20, ok)
c = Term('cmd'); c.pump(15, '>'); c.do('ping -n 60 127.0.0.1\r', 'Reply'); os.write(c.fd, b'\x1d'); check('Ctrl+] leaves', c.end() == 130, (c.code, c.out[-200:]))
c = Term('cmd'); c.pump(15, '>'); c.do('ping -n 60 127.0.0.1\r', 'Reply'); os.kill(c.pid, 9); c.end(); time.sleep(4)
a.do('tasklist\r', '>', 10); a.pump(2); check('what they ran has ended', 'PING' not in a.text().split('tasklist')[-1].upper(), a.text()[-900:])
s = Term('cmd /c for /l %i in (1,1,4000) do @echo line-%i-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx'); time.sleep(5)	# nobody reads it
t = time.time(); check('a held-up terminal does not hold up others', a.do('echo still-%OS%\r', 'still-Windows_NT', 5), a.out[-300:]); print('    %.2f s' % (time.time() - t))
check('and loses nothing', s.end(60) == 0 and 'line-4000-' in s.text(), (s.code, s.out[-300:]))
g = Term('notepad.exe', LIBEROXS_GUI='1'); g.end(10)
if desktop: check('--window opens in the running desktop', g.code == 0 and a.do('tasklist\r', 'notepad', 10), (g.code, g.out))
else:
    check('--window is refused without a desktop', g.code == 1, (g.code, g.out))
    os.write(first.fd, b'exit 5\r'); check('the first ends: Windows goes on', first.pump(10, 'goes on for') and first.code is None, first.out[-300:])
    n = Term('cmd /c exit 4'); check('others can still join', n.end() == 4, n.out)
    os.write(a.fd, b'exit\r'); a.end(); check('after the last one it ends, with the first\'s code', first.end() == 5, (first.code, first.out[-300:]))
if desktop: os.kill(first.pid, 15); check('Windows ends: the others are told', a.end() == 1 and 'has ended' in a.text(), (a.code, a.out[-200:])); first.end()
os.remove(disk)
print('%d failed' % bad); sys.exit(bad != 0)
