#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# DXVK (Direct3D 10 and 11 as Vulkan, zlib licence) for the next image (docs/gpu.md): as its makers built it for
# Intel programs, into build/direct3d/system32 (64-bit) and SysWOW64 (32-bit), and built here for Arm ones.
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
# For Arm programs its makers build none: from the same version's source and gpu/dxvk/clang.patch, into build/direct3d/arm64
c=c3dd74be6baec53786d4e064a572185b70347a17	# v2.7.1; it names the commits of its submodules
[ -d $d/src/.git ] || git -c advice.detachedHead=false clone -q --depth 1 --branch v$v --recurse-submodules --shallow-submodules \
	https://github.com/doitsujin/dxvk.git $d/src
[ "$(git -C $d/src rev-parse HEAD)" = $c ] && [ -z "$(git -C $d/src status --porcelain -uno)" ] || { echo "$d/src is not DXVK $v" >&2; exit 1; }
if [ ! -x $d/venv/bin/python3 ]; then
	/opt/homebrew/opt/python@3.15/bin/python3.15 -m venv $d/venv
	$d/venv/bin/python3 -m pip install -q --disable-pip-version-check meson
fi
t=$HOME/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32
cat > $d/arm64.txt <<E
[binaries]
c = '$t-clang'
cpp = '$t-clang++'
ar = '$t-ar'
strip = '$t-strip'
windres = '$t-windres'
[properties]
needs_exe_wrapper = true
[host_machine]
system = 'windows'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
E
rm -rf build/direct3d/obj build/direct3d/patched
cp -Rc $d/src $d/patched
patch -s -p1 -d $d/patched < gpu/dxvk/clang.patch
export PATH="/opt/homebrew/bin:$PATH"
{ $d/venv/bin/python3 -m mesonbuild.mesonmain setup $d/obj $d/patched --cross-file $d/arm64.txt --buildtype=release -Db_ndebug=true \
	-Denable_d3d8=false -Denable_d3d9=false && ninja -C $d/obj; } > $d/build.log 2>&1 || { grep -A5 "error:\|ERROR" $d/build.log | head -40; exit 1; }
mkdir -p $d/arm64
for f in dxgi d3d11; do $t-strip -o $d/arm64/$f.dll $d/obj/src/$f/$f.dll; done
ls $d/*/*.dll
