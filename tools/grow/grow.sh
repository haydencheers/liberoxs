#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# grow.sh DISK GB: a larger disk for a Windows that is off (tools/liberoxs --set disk=GB, grow.c).
# The work is on a copy (an APFS clone), which only takes DISK's name once Windows has started from it again and says how large it is.
here=$(cd "$(dirname "$0")/../.." && pwd)
disk=$1; gb=$2; new=$disk.growing; stage=$disk.grow
say() { printf 'liberoxs: %s\n' "$*" >&2; }
give_up() { rm -f "$new" "$new.mode"; rm -rf "$stage"; say "$*"; say "nothing was changed on $disk"; exit 1; }
in_use() { lsof -t -- "$disk" >/dev/null 2>&1; }
in_use && { say "Windows is running from $disk; close it first"; exit 1; }
# only a disk of its own can grow (kstart: lxdisk); those of before 24 December 2026 have no partition of 64 GB
[ "$(stat -f %z "$disk")" -ge 68719476736 ] || { say "this Windows is from before 24 December 2026: its disk is kept in memory and cannot grow; a new environment has 64 GB"; exit 1; }
[ "$(stat -f %z "$disk")" -le $((gb << 30)) ] || { say "a disk can only become larger: it has $(($(stat -f %z "$disk") >> 30)) GB"; exit 1; }
[ "$(stat -f %z "$disk")" -ne $((gb << 30)) ] || exit 0
mkdir "$stage" 2>/dev/null || { kill -0 "$(cat "$stage/pid" 2>/dev/null)" 2>/dev/null && { say "this disk is being made larger already"; exit 1; }; rm -rf "$stage"; mkdir "$stage" || exit 1; }
echo $$ >"$stage/pid"
trap 'give_up "stopped"' INT TERM HUP
before=$(stat -f '%i %m %z' "$disk")
rm -f "$new"
"$HOME/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang" -O2 -Wall -static -s -o "$stage/grow.exe" "$here/tools/grow/grow.c" || give_up "the program for it did not compile"
cp -c "$disk" "$new" 2>/dev/null || cp "$disk" "$new" || give_up "no copy could be made"
truncate -s $((gb << 30)) "$new" || give_up "the file could not be made larger"
unset LIBEROXS_GUI LIBEROXS_CORE
for turn in 1 2; do	# the second time from a fresh start: is it right on the disk?
	rm -f "$stage/result.txt"
	LIBEROXS_NET=none LIBEROXS_FILES= LIBEROXS_SHARE=$stage LIBEROXS_SHARE_DRIVE=M LIBEROXS_RUN='M:\grow.exe %SystemDrive% M:\result.txt' LIBEROXS_TIMEOUT=120 LIBEROXS_LOG=0 \
		LIBEROXS_DISK=$new LIBEROXS_DISK_KEEP=1 "$here/tools/run-kstart.sh" </dev/null >"$stage/out" 2>"$stage/log"
	line=$(tr -d '\r' <"$stage/result.txt" 2>/dev/null)
	case $line in "GROW DONE "*) : ;; *) give_up "it did not work: ${line:-Windows did not get that far}" ;; esac
	[ "${line#GROW DONE }" -ge $((gb * 1024 - 200)) ] || give_up "Windows sees only ${line#GROW DONE } MB"
done
in_use && give_up "Windows was started from it in the meantime"
[ "$(stat -f '%i %m %z' "$disk")" = "$before" ] || give_up "$disk changed in the meantime"
trap '' INT TERM HUP
rm -f "$new.mode"
mv -f "$new" "$disk" || give_up "the copy could not be put in place"
rm -rf "$stage"
say "the disk has $gb GB now"
