#!/usr/bin/env python3
"""Talk to QEMU's QMP socket (build/qemu/qmp.sock).
   tools/qmp.py screendump out.png | tools/qmp.py quit | tools/qmp.py <command>"""
import json, os, socket, sys
sock = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build", "qemu", "qmp.sock")
s = socket.socket(socket.AF_UNIX); s.connect(sock); f = s.makefile("rw")
f.readline()
def cmd(c, **a):
    f.write(json.dumps({"execute": c, "arguments": a} if a else {"execute": c}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            return r
cmd("qmp_capabilities")
if sys.argv[1] == "screendump":
    print(cmd("screendump", filename=os.path.abspath(sys.argv[2]), format="png"))
else:
    print(cmd(sys.argv[1]))
