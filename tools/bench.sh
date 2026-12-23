#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# How long everyday things take (bench/bench.c), on liberoxs and on LiberNT in QEMU.
#   tools/bench.sh liberoxs | qemu     results in build/bench-liberoxs.txt, build/bench-qemu.txt
# The benchmark takes the place of setup.exe in a copy of the image, which Windows
# starts by itself the first time. One processor each (SMP=n for more, in either).
# Run the two one after the other, with the Mac otherwise idle.
set -e
cd "$(dirname "$0")/.."
here=$(pwd)
which=$1
case $which in
liberoxs) out=libernt/output-Clang-arm64-debug-liberoxs-O2 ;;
qemu) out=libernt/output-Clang-arm64-debug-O2 ;;	# ./configure.sh -a arm64 -DOPTIMIZE=5 -DENABLE_KERNEL_UBSAN=OFF, as liberoxs' own
*) echo "usage: tools/bench.sh liberoxs | qemu" >&2; exit 2 ;;
esac
"$HOME/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang" -O2 -Wall -nostdlib -fno-builtin -s \
	-Wl,--entry,mainCRTStartup -Wl,--subsystem,console -o build/bench.exe bench/bench.c \
	-lkernel32 -luser32 -lgdi32 -ladvapi32 -lntdll
img=build/bench-$which.img
cp -c "$out/LiberNT.img" "$img"
python3 - "$img" "$out/base/setup/setup/setup.exe" build/bench.exe <<'PY'
import mmap, sys
img, old, new = sys.argv[1], open(sys.argv[2], 'rb').read(), open(sys.argv[3], 'rb').read()
assert len(new) <= len(old), 'the benchmark is larger than setup.exe'
with open(img, 'r+b') as f:
    m = mmap.mmap(f.fileno(), 0); at = m.find(old)
    assert at >= 0, 'setup.exe is not in one piece in the image'
    m[at:at + len(old)] = new + bytes(len(old) - len(new)); m.flush()
PY
log=build/bench-$which.log
last='RESULT window_create_destroy [0-9]'	# the last line, once it is on the disk
if [ $which = liberoxs ]; then
	disk=$img
	LIBEROXS_CPUS=${SMP:-1} LIBEROXS_GUI=headless LIBEROXS_DISK=$img LIBEROXS_DISK_KEEP=1 LIBEROXS_LOG=0 LIBEROXS_TIMEOUT=${LIMIT:-70} \
		tools/run-kstart.sh </dev/null >"$log" 2>&1 || true
else
	disk=build/qemu/overlay.qcow2
	SMP=${SMP:-1} MEM=2G tools/run-libernt-qemu.sh "$here/$img" </dev/null >"$log" 2>&1 &
	pid=$!; n=0; sleep 45
	while [ $n -lt 15 ] && kill -0 $pid 2>/dev/null && ! grep -aq "$last" $disk; do sleep 3; n=$((n+1)); done
	python3 - build/qemu/qmp.sock <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.recv(4096)
for c in (b'{"execute":"qmp_capabilities"}', b'{"execute":"quit"}'): s.sendall(c); s.recv(4096)
PY
	wait $pid || true
fi
# the results are in a file on Windows' disk, and there is no need of NTFS to find them
LC_ALL=C grep -aoE 'RESULT [A-Za-z0-9_]+ [0-9]+\.[0-9]{3} us' "$disk" | awk '!s[$2]++ { print $2, $3 }' > build/bench-$which.txt
[ -n "$KEEP" ] || rm -f "$img"
echo "$which: $(wc -l < build/bench-$which.txt) results"; cat build/bench-$which.txt
