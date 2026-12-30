#!/bin/sh
# Run LiberNT's kernel (the LIBEROXS build) inside a macOS process (plan R1).
#   tools/run-kstart.sh            build the host and the symbol map if they are out of date, run
#   LIBEROXS_BUILD_ONLY=1 ...      only build them
# Build the kernel first:  . tools/libernt-env.sh; cd libernt/output-Clang-arm64-debug-liberoxs-O2; ninja ntoskrnl
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
out=$here/libernt/output-Clang-arm64-debug-liberoxs-O2
cd "$here"
# true if $1 is missing, or older than one of the others
stale() { t=$1; shift; [ -f "$t" ] || return 0; for f; do [ "$f" -nt "$t" ] && return 0; done; return 1; }
# each is made under another name and moved into place, so a run that is stopped, or another
# one at the same time, leaves no half-made file that looks up to date
if stale build/kstart host/*.c host/*.h host/*.S tools/hypervisor.entitlements tools/run-kstart.sh "$out/host-tools/bin/sdk/lib/cmlib/libcmlibhost.a"; then
	new=build/kstart.$$
	cc -O2 -Wall -Wl,-export_dynamic -o $new host/pe.c host/ksys.c host/kmem.c host/kemul.c host/ktrap.c host/ktrap_asm.S host/kirq.c host/kload.c host/kuser.c host/kcon.c host/kshare.c host/kscreen.c host/knet.c host/kntfs.c host/kpatch.c host/kfast.c host/kfast_asm.S host/kcpu.c host/ktime.c host/ksound.c host/ksmbios.c host/kdisk.c host/kgpu.c host/kagent.c host/kterm.c host/ksandbox.c host/kstart.c "$out/host-tools/bin/sdk/lib/cmlib/libcmlibhost.a" -I/opt/homebrew/opt/libslirp/include -L/opt/homebrew/opt/libslirp/lib -lslirp -framework Hypervisor
	# user mode runs in a Hypervisor.framework VM, which needs this entitlement (an ad-hoc signature is enough)
	codesign --sign - --force --entitlements tools/hypervisor.entitlements $new 2>/dev/null || codesign --sign - --force --entitlements tools/hypervisor.entitlements $new
	mv $new build/kstart
fi
if stale build/liberoxs.app/Contents/MacOS/liberoxs host/lxview.m host/kagent.h host/kgrant.h tools/viewer.sh; then tools/viewer.sh; fi
if [ -d "build/Liberoxs Manager.app" ] && stale "build/Liberoxs Manager.app/Contents/Info.plist" tools/manager.sh app/Manager.swift; then tools/manager.sh >/dev/null; fi
if stale build/lxsound host/lxsound.c host/ksound.h tools/run-kstart.sh; then
	cc -O2 -Wall -o build/lxsound.$$ host/lxsound.c -framework AudioToolbox
	mv build/lxsound.$$ build/lxsound
fi
# the Mac's GPU for Windows' programs (docs/gpu.md); without it they draw in software
if stale build/lxrender gpu/renderer/*.[ch] gpu/renderer/*.sb tools/renderer.sh; then tools/renderer.sh >build/renderer.log 2>&1 || echo "liberoxs: no graphics on the Mac's GPU (build/renderer.log)" >&2; fi
if stale build/ntoskrnl-liberoxs.syms "$out/symbols/ntoskrnl.exe" tools/run-kstart.sh; then
	"$HOME/.local/opt/rosbe/llvm/bin/llvm-nm" -n "$out/symbols/ntoskrnl.exe" | awk '$2 ~ /^[tTdDbBrR]$/' > build/syms.$$
	mv build/syms.$$ build/ntoskrnl-liberoxs.syms
fi
mkdir -p build/nls
cp "$out/media/nls/c_1252.nls" "$out/media/nls/c_437.nls" "$here/libernt/media/nls/l_intl.nls" build/nls/
[ -z "$LIBEROXS_BUILD_ONLY" ] || exit 0
# macOS's nano malloc zone (0x6000_0000_0000) would sit in the kernel's system space
export MallocNanoZone=0
# a safety net past the host's own timeout; LIBEROXS_TIMEOUT=0 is none at all
exec perl -e '$t = $ENV{LIBEROXS_TIMEOUT}; alarm(!defined $t || $t eq "" ? 120 : $t == 0 ? 0 : $t + 60); exec @ARGV' "${KSTART:-build/kstart}" "$out/ntos/ntoskrnl.exe" build/ntoskrnl-liberoxs.syms
