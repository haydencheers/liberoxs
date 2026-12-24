# SPDX-License-Identifier: GPL-3.0-or-later
# join.py ...: LiberNT's sdk/tools/arm64x_link.py, for drivers linked by the plain toolchain (its -l:FILE)
import os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../libernt/sdk/tools"))
import arm64x_link as tool

find = tool.find_library
def find_library(name, dirs):
    if name.startswith(":"):
        for d in dirs:
            if os.path.isfile(os.path.join(d, name[1:])):
                return os.path.join(d, name[1:])
    return find(name, dirs)

# the toolchain's own archives hold both kinds of objects, and the other side names them already
inputs = tool.native_inputs
def native_inputs(build, argv):
    return [i for i in inputs(build, argv) if not (i.endswith(".a") and "/llvm-mingw/" in i)]

tool.find_library, tool.native_inputs = find_library, native_inputs
tool.main()
