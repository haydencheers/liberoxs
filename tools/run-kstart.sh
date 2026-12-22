#!/bin/sh
# Run LiberNT's kernel (the LIBEROXS build) inside a macOS process (plan R1).
#   tools/run-kstart.sh            build the host, refresh the symbol map, run
# Build the kernel first:  . tools/libernt-env.sh; cd libernt/output-Clang-arm64-debug-liberoxs; ninja ntoskrnl
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
out=$here/libernt/output-Clang-arm64-debug-liberoxs
cd "$here"
cc -O2 -Wall -Wl,-export_dynamic -o build/kstart host/pe.c host/ksys.c host/kmem.c host/kemul.c host/ktrap.c host/ktrap_asm.S host/kirq.c host/kload.c host/kuser.c host/kcon.c host/kshare.c host/kscreen.c host/knet.c host/kntfs.c host/kpatch.c host/kstart.c "$out/host-tools/bin/sdk/lib/cmlib/libcmlibhost.a" -I/opt/homebrew/opt/libslirp/include -L/opt/homebrew/opt/libslirp/lib -lslirp -framework Hypervisor
cc -O2 -Wall -fobjc-arc -o build/lxview host/lxview.m -framework Cocoa -framework QuartzCore
# user mode runs in a Hypervisor.framework VM, which needs this entitlement (an ad-hoc signature is enough)
codesign --sign - --force --entitlements tools/hypervisor.entitlements build/kstart 2>/dev/null || codesign --sign - --force --entitlements tools/hypervisor.entitlements build/kstart
"$HOME/.local/opt/rosbe/llvm/bin/llvm-nm" -n "$out/symbols/ntoskrnl.exe" | awk '$2 ~ /^[tTdDbBrR]$/' > build/ntoskrnl-liberoxs.syms
mkdir -p build/nls
cp "$out/media/nls/c_1252.nls" "$out/media/nls/c_437.nls" "$here/libernt/media/nls/l_intl.nls" build/nls/
# macOS's nano malloc zone (0x6000_0000_0000) would sit in the kernel's system space
export MallocNanoZone=0
# a safety net past the host's own timeout; LIBEROXS_TIMEOUT=0 is none at all
exec perl -e '$t = $ENV{LIBEROXS_TIMEOUT}; alarm(!defined $t || $t eq "" ? 120 : $t == 0 ? 0 : $t + 60); exec @ARGV' build/kstart "$out/ntos/ntoskrnl.exe" build/ntoskrnl-liberoxs.syms
