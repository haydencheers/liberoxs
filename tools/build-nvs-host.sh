#!/bin/sh
# Build LiberNT's memory manager (NVS) host tests for arm64 without CMake:
# the same sources and flags as submodules/host-tests/mmcc/nvs/core/CMakeLists.txt
# (mm_arm64). Usage: tools/build-nvs-host.sh [out-dir]
# UMFRAMES=1: build with liberoxs's frame grouping (ntos/mm/arch/um/umframes.c,
# from overlay/libernt, applied by tools/upstream.sh apply).
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
L=$here/libernt
OUT=${1:-$here/build/nvs-host}
mkdir -p "$OUT" && OUT=$(cd "$OUT" && pwd)
NVS=$L/ntos/mm
CC_ROOT=$L/ntos/cc
HT=$L/submodules/host-tests
CORE=$HT/mmcc/nvs/core
mkdir -p "$OUT/obj" "$OUT/lxcore"
cp "$L/subsystems/linux/lxcore/mm.c" "$OUT/lxcore/mm.c"
cp "$HT/lxcore/lxcore.h" "$OUT/lxcore/lxcore.h"

MM_CORE="core/pfndb.c core/pagetable.c core/mmsystem.c core/adopt.c pagefile/pagefile.c fault/fault.c
vm/vmops.c vm/cfg.c vm/execwrite.c vm/writewatch.c vm/reset.c vm/large.c vm/awe.c vm/rotate.c ws/trim.c
section/section.c section/fixup.c sys/sysregion.c sys/syspte.c sys/kstack.c sys/iospace.c sys/mdl.c
proc/process.c proc/clone.c vad/vadtree.c arch/arm64/pte.c arch/arm64/descriptor.c arch/arm64/root.c
nt/ntfileio.c nt/ntpagingio.c nt/ntsession.c nt/ntprotect.c nt/ntmapping.c nt/nttruncate.c"
CC_SRC="engine/viewpool.c engine/cachemap.c engine/dirty.c engine/bcb.c engine/copy.c engine/readahead.c
api/ccclose.c api/ccmap.c backing/mmbacking.c api/ccflush.c"
TESTS="mmharness.c t_core.c t_vm.c t_fault_smp.c t_section.c t_noexec.c t_stress.c t_ccmm.c t_ntfile.c
t_writeback.c t_ntpaging.c t_vad.c t_sys.c t_proc.c t_async.c t_large.c t_awe.c t_clone.c t_session.c
t_highmem.c t_fixup.c t_viewcharge.c t_imagecache.c"

CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-multichar -DMM_HOST_TEST -DMM_HOST_ALLOC_TEST
-DCC_HOST_TEST -DMACHINE_ARM64 ${EXTRA_CFLAGS:-}"
INC="-I$L/ntos -I$HT -I$NVS/arch/arm64 -I$CORE"
FAULT_EXTRA=""
if [ "${UMFRAMES:-0}" = 1 ]; then
	FAULT_EXTRA="-include $NVS/arch/um/umframes.h"
	MM_CORE="$MM_CORE arch/um/umframes.c"
fi
objs=""
compile() { # src extra-flags
	o=$OUT/obj/$(echo "$1" | sed "s|$L/||; s|/|_|g; s|\.c$|.o|")
	objs="$objs $o"
	if [ ! -f "$o" ] || [ "$1" -nt "$o" ]; then
		clang $CFLAGS $INC $2 -c "$1" -o "$o" 2>>"$OUT/warnings.txt" || { echo "FAILED: $1"; exit 1; }
	fi
}
: > "$OUT/warnings.txt"
for f in $MM_CORE; do
	case $f in fault/fault.c) compile "$NVS/$f" "$FAULT_EXTRA" ;; *) compile "$NVS/$f" ;; esac
done
for f in $CC_SRC; do compile "$CC_ROOT/$f"; done
for f in $TESTS; do compile "$CORE/$f"; done
compile "$HT/mmcc/nvs/machine/machine.c"
LXI="-I$HT/lxcore -I$CORE -I$L/subsystems/linux/lxcore -I$L/subsystems/linux/lxcore/arm64"
compile "$HT/lxcore/t_lxmm.c" "$LXI"
compile "$HT/lxcore/lxshim.c" "$LXI"
compile "$OUT/lxcore/mm.c" "$LXI"
compile "$L/sdk/lib/rtl/rbtree.c" "-I$HT/rtl/include"
clang $objs -o "$OUT/mm_arm64" -lpthread
echo "built $OUT/mm_arm64 ($(grep -c 'warning:' "$OUT/warnings.txt") warnings)"
