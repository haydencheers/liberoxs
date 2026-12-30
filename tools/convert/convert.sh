#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# convert.sh DISK: a disk that is kept in memory becomes a hard disk of 64 GB (tools/liberoxs --convert).
# Windows' drive stays X:, and programs, accounts and files stay. All the work is on a copy (an APFS
# clone); DISK is only touched at the very end, and as it was it stays beside it as DISK.before-convert.
here=$(cd "$(dirname "$0")/../.." && pwd)
disk=$1; new=$disk.converting; stage=$disk.convert; log=$disk.convert-log
say() { printf 'liberoxs: %s\n' "$*" >&2; }
give_up() { rm -f "$new" "$new.mode"; rm -rf "$stage"; say "$*"; say "nothing was changed on $disk"; exit 1; }
in_use() { lsof -t -- "$disk" >/dev/null 2>&1; }
[ -f "$disk" ] || { say "there is no $disk"; exit 1; }
in_use && { say "Windows is running from $disk; close it first"; exit 1; }
[ "$(stat -f %z "$disk")" -lt 68719476736 ] || { say "this disk is a hard disk already"; exit 0; }
[ ! -e "$disk.before-convert" ] || { say "$disk.before-convert is in the way: move or delete it first"; exit 1; }
mkdir "$stage" 2>/dev/null || { kill -0 "$(cat "$stage/pid" 2>/dev/null)" 2>/dev/null && { say "this disk is being converted already"; exit 1; }; rm -rf "$stage"; mkdir "$stage" || exit 1; }
echo $$ >"$stage/pid"
trap 'give_up "stopped"' INT TERM HUP
before=$(stat -f '%i %m %z' "$disk")
rm -f "$new"
cc="$HOME/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang"
"$cc" -O2 -Wall -static -s -o "$stage/convert.exe" "$here/tools/convert/convert.c" -ladvapi32 &&
	"$cc" -O2 -Wall -static -s -o "$stage/grow.exe" "$here/tools/grow/grow.c" || give_up "the programs for it did not compile"
cp -c "$disk" "$new" 2>/dev/null || cp "$disk" "$new" || give_up "no copy could be made"

windows() {	# windows COMMAND: run it on the copy, as SYSTEM and with few services; its result in $line
	rm -f "$stage/result.txt"
	env -u LIBEROXS_GUI -u LIBEROXS_USER LIBEROXS_CORE=1 LIBEROXS_CPUS=1 LIBEROXS_NET=none LIBEROXS_FILES= LIBEROXS_SHARE="$stage" LIBEROXS_SHARE_DRIVE=M \
		LIBEROXS_RUN="$1" LIBEROXS_TIMEOUT=600 LIBEROXS_LOG=0 LIBEROXS_SOUND=none LIBEROXS_CLIPBOARD=0 LIBEROXS_NOJOIN=1 \
		LIBEROXS_DISK="$new" LIBEROXS_DISK_KEEP=1 "$here/tools/run-kstart.sh" </dev/null >"$stage/out" 2>>"$log"
	rm -f "$new.mode"
	line=$(tail -1 "$stage/result.txt" 2>/dev/null | tr -d '\r')
}
: >"$log"
say "converting a copy of the disk; this can take a minute"
windows 'M:\convert.exe M:\result.txt'
[ "$line" = "CONVERT DONE" ] || give_up "it did not work: ${line:-Windows did not get that far (see $log)}"
truncate -s 64g "$new" || give_up "the file could not be made larger"
windows 'M:\grow.exe %SystemDrive% M:\result.txt'
case $line in "GROW DONE "*) : ;; *) give_up "the disk could not be made larger: ${line:-Windows did not get that far (see $log)}" ;; esac
say "starting the copy again to check it"
windows 'M:\convert.exe M:\result.txt /check'
case $line in "CONVERT CHECKED "*) : ;; *) give_up "the copy is not right: ${line:-see $log}" ;; esac

in_use && give_up "Windows was started from $disk in the meantime"
[ "$(stat -f '%i %m %z' "$disk")" = "$before" ] || give_up "$disk changed in the meantime"
trap '' INT TERM HUP
mv "$disk" "$disk.before-convert" && mv "$new" "$disk" || {
	[ -f "$disk" ] || mv "$disk.before-convert" "$disk"; give_up "the copy could not be put in place"; }
rm -rf "$stage"
say "done: X: is now a 64 GB hard disk. The disk as it was is $disk.before-convert;"
say "to go back, move it over $disk. Delete it when all is well."
