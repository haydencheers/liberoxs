#!/bin/sh
# Run LiberNT's kernel (the LIBEROXS build) inside a macOS process (plan R1).
#   tools/run-kstart.sh            build the host, refresh the symbol map, run
# Build the kernel first:  . tools/libernt-env.sh; cd libernt/output-Clang-arm64-debug-liberoxs; ninja ntoskrnl
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
out=$here/libernt/output-Clang-arm64-debug-liberoxs
cd "$here"
cc -O2 -Wall -Wl,-export_dynamic -o build/kstart host/pe.c host/ksys.c host/kmem.c host/kemul.c host/ktrap.c host/ktrap_asm.S host/kirq.c host/kload.c host/kuser.c host/kstart.c -framework Hypervisor
# user mode runs in a Hypervisor.framework VM, which needs this entitlement (an ad-hoc signature is enough)
codesign --sign - --force --entitlements tools/hypervisor.entitlements build/kstart
"$HOME/.local/opt/rosbe/llvm/bin/llvm-nm" -n "$out/symbols/ntoskrnl.exe" | awk '$2 ~ /^[tTdDbBrR]$/' > build/ntoskrnl-liberoxs.syms
mkdir -p build/nls
cp "$here/libernt/output-Clang-arm64-debug/media/nls/c_1252.nls" "$here/libernt/output-Clang-arm64-debug/media/nls/c_437.nls" "$here/libernt/media/nls/l_intl.nls" build/nls/
exec perl -e 'alarm($ENV{LIBEROXS_TIMEOUT} ? $ENV{LIBEROXS_TIMEOUT} + 60 : 120); exec @ARGV' build/kstart "$out/ntos/ntoskrnl.exe" build/ntoskrnl-liberoxs.syms
