#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# DXVK (Direct3D 10 and 11 as Vulkan, zlib licence), as its makers built it, for the next image (docs/gpu.md):
# into build/direct3d/system32 (64-bit Intel) and SysWOW64 (32-bit).
set -e
cd "$(dirname "$0")/.."
v=2.7.1 sum=d85ce7c79f57ecd765aaa1b9e7007cb875e6fde9f6d331df799bce73d513ce87
d=build/direct3d
mkdir -p $d/system32 $d/SysWOW64
[ -f $d/dxvk-$v.tar.gz ] || curl -fL -o $d/dxvk-$v.tar.gz https://github.com/doitsujin/dxvk/releases/download/v$v/dxvk-$v.tar.gz
[ "$(shasum -a 256 $d/dxvk-$v.tar.gz | cut -d' ' -f1)" = $sum ] || { echo "$d/dxvk-$v.tar.gz is not what it should be" >&2; exit 1; }
for f in dxgi d3d11; do
	tar xzOf $d/dxvk-$v.tar.gz dxvk-$v/x64/$f.dll > $d/system32/$f.dll
	tar xzOf $d/dxvk-$v.tar.gz dxvk-$v/x32/$f.dll > $d/SysWOW64/$f.dll
done
ls $d/*/*.dll
