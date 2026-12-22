# SPDX-License-Identifier: GPL-3.0-or-later
# stage.py LIST DIR: put the Windows files the build lists (Windows/path=Mac path) in
# DIR/files, as clones that take no room, and their names in DIR/files.txt.
# Left out: what a disk makes its own (the registry, profiles, settings), and all
# that is not under Windows\.
import ctypes, os, shutil, sys

lst, out = sys.argv[1], sys.argv[2]
skip_under = ("windows/system32/config/", "windows/syswow64/config/", "windows/system32/drivers/etc/")
skip = {"windows/win.ini", "windows/system.ini"}
libc = ctypes.CDLL(None, use_errno=True)

names = []
for line in open(lst, encoding="utf-8"):
    line = line.strip()
    if "=" not in line:
        continue
    name, path = (s.strip('"') for s in line.split("=", 1))
    low = name.lower()
    if not low.startswith("windows/") or low.startswith(skip_under) or low in skip or os.path.isdir(path):
        continue
    if not os.path.isfile(path):
        sys.exit(f"the build lists {name}, but {path} is not there")
    to = os.path.join(out, "files", name)
    os.makedirs(os.path.dirname(to), exist_ok=True)
    if libc.clonefile(os.fsencode(path), os.fsencode(to), 0):
        shutil.copyfile(path, to)
    names.append(name.replace("/", "\\"))
if len(names) < 1000:
    sys.exit(f"only {len(names)} files in {lst}: is the image built?")
with open(os.path.join(out, "files.txt"), "w", encoding="utf-8", newline="") as f:
    f.write("".join(n + "\r\n" for n in names))
print(len(names))
