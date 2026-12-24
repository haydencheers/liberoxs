#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# build/lxrender: Windows programs' drawing on the Mac's GPU (gpu/renderer, docs/gpu.md). It loads the
# Mac's Vulkan driver (brew install mesa) when it starts, so it builds without that.
set -e
cd "$(dirname "$0")/.."
g=gpu/renderer v=$g/virglrenderer o=build/renderer
mkdir -p $o/gen
python3 -I $v/src/venus/vkr_device_object.py -o $o/gen $v/src/venus/vkr_device_object.json
inc="-include $g/config.h -I$g -I$o/gen"
for d in src src/mesa src/mesa/pipe src/mesa/compat src/gallium/auxiliary src/venus include; do inc="$inc -isystem $v/$d"; done
rm -f $o/*.o
for f in $v/src/venus/*.c $v/src/virgl_util.c $v/src/mesa/util/*.c; do echo "$f -w"; done > $o/list
for f in main vulkan spirv; do echo "$g/$f.c -Wall -Wextra"; done >> $o/list
# (a name can come twice: main.c is ours, the others have their folder's in front)
xargs -P 8 -L 1 sh -c 'f=$1; shift; o='$o'/$(echo "${f#'$g'/}" | tr / _).o; exec cc -O2 -g '"$inc"' "$@" -c "$f" -o "$o"' x < $o/list
cc $o/*.o -framework Metal -lobjc -o $o/lxrender
mv $o/lxrender build/lxrender
