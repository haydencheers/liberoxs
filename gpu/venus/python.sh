#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Python for Mesa's generators, for tools/gpu.sh: build/pyenv's is 3.9, and one of them has `match`, which is 3.10's.
py=$(cd "$(dirname "$0")/../.." && pwd)/build/pyenv/bin/python3
case $1 in */vk_cmd_queue_gen.py) ;; *) exec "$py" "$@" ;; esac
exec "$py" -c '
import re, sys, os
path = sys.argv[1]; sys.argv = sys.argv[1:]; sys.path[0] = os.path.dirname(path)
out = []
at = ""
for line in open(path):
    m = re.match(r"( +)match (categorize_param.*|param_category|category|.*ategor.*):$", line)
    c = re.match(r" +case (ParamCategory.*|_):$", line)
    if m:
        at = m.group(1)
        line = "%s_what = %s\n%sif False: pass\n" % (at, m.group(2), at)
    elif c and c.group(1) == "_": line = at + "else:\n"
    elif c: line = "%selif _what in (%s,):\n" % (at, c.group(1).replace(" | ", ", "))
    out.append(line)
exec(compile("".join(out), path, "exec"), {"__name__": "__main__", "__file__": path})
' "$@"
