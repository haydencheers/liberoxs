#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The Vulkan driver, and OpenGL on it, for programs in Windows (docs/gpu.md), from LiberNT's Mesa with gpu/venus:
#   tools/gpu.sh [arm64] [arm64ec] [x86] [x64]    into build/gpu/<architecture>/
set -e
cd "$(dirname "$0")/.."
here=$PWD
mingw=$HOME/.local/opt/rosbe/llvm-mingw/bin
if [ ! -x build/pyenv/bin/python3 ]; then
	python3 -m venv build/pyenv
	build/pyenv/bin/pip install -q Mako PyYAML packaging
fi
for a in ${@:-arm64 arm64ec x86}; do
	case $a in
	arm64) c=aarch64-w64-mingw32 p=aarch64 m=arm64 ;;
	x64) c=x86_64-w64-mingw32 p=AMD64 m=amd64 ;;
	arm64ec) c=arm64ec-w64-mingw32 p=arm64ec m=arm64ec ;;
	x86) c=i686-w64-mingw32 p=x86 m=i386 ;;
	esac
	b=build/gpu/$a
	# Mesa names this archive of LiberNT's on its command line, but takes nothing from it without that chip's driver
	mkdir -p $b/libernt/sdk/lib/rpi3vc4kmt
	[ -f $b/libernt/sdk/lib/rpi3vc4kmt/librpi3vc4kmt.a ] || $mingw/llvm-ar rc $b/libernt/sdk/lib/rpi3vc4kmt/librpi3vc4kmt.a
	cmake -S libernt/submodules/mesa -B $b -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=$p \
		-DCMAKE_C_COMPILER=$mingw/$c-clang -DCMAKE_CXX_COMPILER=$mingw/$c-clang++ -DCMAKE_ASM_COMPILER=$mingw/$c-clang -DCMAKE_RC_COMPILER=$mingw/$c-windres \
		-DMESA_ARCH=$m -DCMAKE_SHARED_LINKER_FLAGS=--target=$c -DMESA_LLVMPIPE=OFF -DMESA_V3D=OFF -DMESA_ZINK=ON -DMESA_LIBERNT_SOURCE_DIR=$here/libernt -DMESA_LIBERNT_BUILD_DIR=$here/$b/libernt -DMESA_ASSERTIONS=OFF -DPython3_EXECUTABLE=$here/gpu/venus/python.sh \
		-DBISON_EXECUTABLE=/opt/homebrew/opt/bison/bin/bison -DFLEX_EXECUTABLE=/opt/homebrew/opt/flex/bin/flex \
		-DCMAKE_PROJECT_MesaLiberNT_INCLUDE=$here/gpu/venus/venus.cmake > $b/configure.log 2>&1 || { tail -20 $b/configure.log; exit 1; }
	ninja -C $b vulkan_liberoxs ${GPU_TARGETS-mesa_gallium} > $b/log 2>&1 || { grep -A3 "error:\|^FAILED" $b/log | head -40; exit 1; }
	echo "$a: $(ls $b/*.dll | xargs -n1 basename | tr '\n' ' ')"
done
# one file for Arm and 64-bit Intel programs, as Windows' own libraries are
if [ -f build/gpu/arm64/vulkan_liberoxs.dll ] && [ -f build/gpu/arm64ec/vulkan_liberoxs.dll ]; then
	mkdir -p build/gpu/system32
	for d in vulkan_liberoxs mesa_gallium; do
		build/pyenv/bin/python3 gpu/venus/join.py --ninja "$(command -v ninja)" --native-dir "$here/build/gpu/arm64" --native-target $d.dll \
			--ec-dir "$here/build/gpu/arm64ec" --ec-target $d.dll --output "$here/build/gpu/system32/$d.dll"
		"$mingw/llvm-strip" --strip-debug "build/gpu/system32/$d.dll"
	done
	rm -f build/gpu/system32/*.imagebase.*
	echo "system32: $(ls build/gpu/system32 | tr '\n' ' ')"
fi
