#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Intel programs on liberoxs: builds tests/intel/checks.cpp for x64, for x64 at the
# one address it can have (0x140000000), and for x86, and runs the three at once,
# each on a copy of the disk image. Run tools/run-kstart.sh once first (it builds the host).
cd "$(dirname "$0")/.." || exit 1
bin=$HOME/.local/opt/rosbe/llvm-mingw/bin; out=libernt/output-Clang-arm64-debug-liberoxs-O2
dir=build/intel; mkdir -p $dir
build() { n=$1; a=$2; shift 2; "$bin/$a-w64-mingw32-clang++" -D_WIN32_WINNT=0x0A00 -O2 -s -static -o $dir/$n.exe tests/intel/checks.cpp "$@" || exit 1; }
build x64 x86_64
build x64-fixed x86_64 -Wl,--disable-dynamicbase,--image-base=0x140000000 -Wl,--disable-reloc-section
build x86 i686
for n in x64 x64-fixed x86; do
	cp -c $out/LiberNT.img $dir/$n.img
	MallocNanoZone=0 LIBEROXS_SHARE=$dir LIBEROXS_TIMEOUT=50 LIBEROXS_LOG=0 LIBEROXS_DISK=$dir/$n.img LIBEROXS_DISK_KEEP=1 \
		LIBEROXS_RUN="M:\\$n.exe" build/kstart $out/ntos/ntoskrnl.exe build/ntoskrnl-liberoxs.syms </dev/null >$dir/$n.out 2>$dir/$n.err &
done
wait
bad=0
for n in x64 x64-fixed x86; do
	echo "== $n"; sed 's/'"$(printf '\033')"'\[[0-9;?]*[A-Za-z]//g' $dir/$n.out | tr -d '\r'
	grep -aq "exited with code 0" $dir/$n.err || { echo "$n: FAILED"; bad=1; }
	rm -f $dir/$n.img
done
exit $bad
