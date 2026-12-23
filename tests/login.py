#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Who a terminal without a desktop runs as (lxcon.c, LogOn). tests/login.py DISK: works on a copy, whose user
(Administrator, without a password) is given a made-up one here."""
import os, pty, re, select, subprocess, sys, time
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = 'libernt/output-Clang-arm64-debug-liberoxs-O2'; disk = 'build/login-%d.img' % os.getpid(); bad = 0
subprocess.run(['cp', '-c', sys.argv[1], disk], check=True)
def run(cmd, keys=(), **env):	# keys: (what to wait for, what to type)
    e = dict(os.environ, LIBEROXS_DISK=disk, LIBEROXS_DISK_KEEP='1', LIBEROXS_TIMEOUT='60', LIBEROXS_LOG='0', MallocNanoZone='0', LIBEROXS_SOUND='none', LIBEROXS_HOSTLOG='build/login.log', LIBEROXS_RUN=cmd, **env)
    pid, fd = pty.fork()
    if not pid: os.execve('build/kstart', ['build/kstart', OUT + '/ntos/ntoskrnl.exe', 'build/ntoskrnl-liberoxs.syms'], e)
    out, keys, end = b'', list(keys), time.time() + 40
    while time.time() < end:
        if not select.select([fd], [], [], .1)[0]: continue
        try: d = os.read(fd, 65536)
        except OSError: break
        if not d: break
        out += d
        if keys and keys[0][0].encode() in out: time.sleep(.1); os.write(fd, keys.pop(0)[1].encode())
    code = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
    return code, re.sub(rb'\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07]*\x07', b'', out).decode('utf-8', 'replace')
def check(what, ok, more):
    global bad
    bad += not ok; print('%-58s %s' % (what, 'ok' if ok else 'FAILED ' + repr(more)[-900:]), flush=True)
r = run('cmd /c whoami & reg add HKCU\\Software\\lxtest /v a /d kept /f & echo x> %USERPROFILE%\\f.txt'); check('without a password: the user', 'administrator' in r[1], r)
r = run('cmd /c reg query HKCU\\Software\\lxtest /v a & type %USERPROFILE%\\f.txt & echo w> C:\\Windows\\t.txt && echo may-write'); check('settings and files are kept; may change Windows', 'kept' in r[1] and 'may-write' in r[1], r)
r = run('cmd /c exit 9'); check('the exit code', r[0] == 9, r)
r = run('cmd /c cd & echo core-runs', LIBEROXS_CORE='1'); check('core mode: no logon there, SYSTEM as ever', 'core-runs' in r[1] and 'System32' in r[1], r)
PW = 'made-Up-%d' % os.getpid()
r = run('cmd /c net user Administrator %s && reg add "HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon" /v AutoAdminLogon /d 0 /f' % PW); check('(the test account gets a password)', r[0] == 0, r)
r = run('whoami'); check('with a password: SYSTEM, nothing asked', 'system' in r[1] and 'Password' not in r[1], r)
r = run('whoami', [('Password for', PW + '\r')], LIBEROXS_USER='login'); check('--login, the right one', 'administrator' in r[1] and PW not in r[1], r)
r = run('whoami', [('Password for', 'xx\x7f\x7f' + PW + '\r')], LIBEROXS_USER='login'); check('--login, with Backspace', 'administrator' in r[1], r)
r = run('whoami', [('Password for', 'wrong\r')], LIBEROXS_USER='login'); check('--login, a wrong one: nothing runs', r[0] == 1 and 'did not accept' in r[1] and 'administrator' not in r[1], r)
r = run('whoami', [('Password for', '\x03')], LIBEROXS_USER='login'); check('--login, Ctrl+C: nothing runs', r[0] == 1 and 'administrator' not in r[1] and 'system' not in r[1], r)
os.remove(disk); print('%d failed' % bad); sys.exit(bad != 0)
