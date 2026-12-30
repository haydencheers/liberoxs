#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# compact.sh DISK: the room of files deleted in Windows goes back to the Mac (tools/liberoxs --compact, compact.c)
here=$(cd "$(dirname "$0")/../.." && pwd)
disk=$1; stage=$disk.compact
say() { printf 'liberoxs: %s\n' "$*" >&2; }
room() { du -m "$disk" | awk '{print $1}'; }
[ -f "$disk" ] || { say "there is no $disk yet"; exit 1; }
lsof -t -- "$disk" >/dev/null 2>&1 && { say "Windows is running from $disk; close it first"; exit 1; }
rm -rf "$stage"; mkdir "$stage" || exit 1
trap 'rm -rf "$stage"' EXIT
"$HOME/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang" -O2 -Wall -static -s -o "$stage/compact.exe" "$here/tools/compact/compact.c" || exit 1
before=$(room)
unset LIBEROXS_GUI LIBEROXS_CORE
LIBEROXS_NET=none LIBEROXS_FILES= LIBEROXS_SHARE=$stage LIBEROXS_SHARE_DRIVE=M LIBEROXS_RUN='M:\compact.exe %SystemDrive% M:\result.txt' LIBEROXS_TIMEOUT=300 LIBEROXS_LOG=0 \
	LIBEROXS_DISK=$disk LIBEROXS_DISK_KEEP=1 "$here/tools/run-kstart.sh" </dev/null >"$stage/out" 2>"$stage/log"
line=$(tr -d '\r' <"$stage/result.txt" 2>/dev/null)
case $line in
"COMPACT DONE"*) say "$disk took $before MB on the Mac, now $(room) MB" ;;
*"disk refused"*) say "this disk was made before 24 December 2026 and is kept in memory while Windows runs; it cannot be compacted"; exit 1 ;;
*) say "it did not work: ${line:-Windows did not get that far}"; exit 1 ;;
esac
