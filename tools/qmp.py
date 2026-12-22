#!/usr/bin/env python3
"""Talk to QEMU's QMP socket (build/qemu/qmp.sock).
   tools/qmp.py screendump out.png | tools/qmp.py [d]click X Y W H | tools/qmp.py quit | tools/qmp.py <command>"""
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
def mouse(x, y, down=None):
    ev = [{"type": "abs", "data": {"axis": "x", "value": x}}, {"type": "abs", "data": {"axis": "y", "value": y}}]
    if down is not None:
        ev.append({"type": "btn", "data": {"down": down, "button": "left"}})
    return cmd("input-send-event", events=ev)
if sys.argv[1] in ("click", "dclick"):
    # tools/qmp.py dclick X Y W H: X, Y in pixels of a W x H screen
    import time
    x, y, w, h = map(int, sys.argv[2:6])
    ax, ay = x * 32767 // (w - 1), y * 32767 // (h - 1)
    mouse(ax, ay); time.sleep(0.1)
    for i in range(2 if sys.argv[1] == "dclick" else 1):
        mouse(ax, ay, True); time.sleep(0.05); mouse(ax, ay, False); time.sleep(0.08)
    print("ok")
elif sys.argv[1] == "screendump":
    print(cmd("screendump", filename=os.path.abspath(sys.argv[2]), format="png"))
else:
    print(cmd(sys.argv[1]))
