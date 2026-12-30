#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# update.sh DISK IMAGE: Windows' own files on DISK as they are in the built IMAGE;
# programs, accounts, files and the registry stay (tools/liberoxs --update).
# All the work is on a copy (an APFS clone). DISK is only touched at the very end,
# when the copy has started and every file on it has been checked: then the copy
# takes its name, and DISK as it was stays beside it as DISK.before-update.
here=$(cd "$(dirname "$0")/../.." && pwd)
disk=$1; image=$2; new=$disk.updating; stage=$disk.update; log=$disk.update-log
say() { printf 'liberoxs: %s\n' "$*" >&2; }
give_up() { [ -f "$log.out" ] && cat "$log.out" >>"$log"; rm -f "$new" "$new.mode" "$log.out"; rm -rf "$stage"; say "$*"; say "nothing was changed on $disk"; exit 1; }
in_use() { lsof -t -- "$1" >/dev/null 2>&1; }
state() { stat -f '%i %m %z' "$1"; }
stamp() {	# what the disk's files are from: this build, of this LiberNT (tools/liberoxs looks)
	state "$image" >"$disk.built"
	awk '$1 == "libernt" { print $3 }' "$here/UPSTREAM" >"$disk.pin"
	python3 "$here/tools/update/defaults.py" save "$image" "$disk.defaults" || say "the build's defaults could not be kept; the next update brings no new ones"
}

[ -f "$disk" ] || { say "there is no $disk yet; tools/liberoxs makes one from the built image"; exit 1; }
list=$(dirname "$image")/boot/preinstall.effective.lst
[ -f "$image" ] && [ -f "$list" ] || { say "no built image: ninja liberntimg first"; exit 1; }
in_use "$disk" && { say "Windows is running from $disk; close it first"; exit 1; }
if [ -d "$stage" ] && kill -0 "$(cat "$stage/pid" 2>/dev/null)" 2>/dev/null; then
	say "another update of $disk is running"; exit 1
fi
trap 'give_up "stopped"' INT TERM HUP

say "updating Windows on a copy of the disk; this can take a minute or two"
before=$(state "$disk")
rm -rf "$stage"; rm -f "$new"	# what an update that was killed left
mkdir "$stage" && echo $$ >"$stage/pid" || give_up "no room for the new files"
"$HOME/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang" -O2 -Wall -static -municode -s \
	-o "$stage/update.exe" "$here/tools/update/update.c" -ladvapi32 || give_up "the updater did not compile"
count=$(python3 "$here/tools/update/stage.py" "$list" "$stage") || give_up "the new files could not be gathered"
# what this build changed in a new disk's registry and files since the one this disk has
if [ -d "$disk.defaults" ]; then
	python3 "$here/tools/update/defaults.py" save "$image" "$stage/defaults" &&
		python3 "$here/tools/update/defaults.py" changes "$disk.defaults" "$stage/defaults" &&
		cp "$stage/defaults/registry.txt" "$stage/defaults/removed.txt" "$stage/" || give_up "the changed settings could not be worked out"
fi
cp -c "$disk" "$new" 2>/dev/null || cp "$disk" "$new" || give_up "no copy could be made"

windows() {	# windows ARGS...: run update.exe on the copy; its result in $line
	unset LIBEROXS_GUI LIBEROXS_CORE
	# The kernel is the built one, the disk's files may be older, and its drivers may not fit it (a newer LiberNT's
	# display drivers stopped Windows with a blue screen). Core mode needs few of them; the check starts all of it
	case $* in */check) ;; *) LIBEROXS_CORE=1; export LIBEROXS_CORE ;; esac
	rm -f "$stage/result.txt"
	LIBEROXS_NET=none LIBEROXS_FILES= LIBEROXS_SHARE=$stage LIBEROXS_SHARE_DRIVE=M LIBEROXS_RUN="M:\\update.exe M: %SystemDrive% $*" LIBEROXS_TIMEOUT=600 LIBEROXS_LOG=20000 \
		LIBEROXS_DISK=$new LIBEROXS_DISK_KEEP=1 "$here/tools/run-kstart.sh" </dev/null >"$log.out" 2>>"$log"
	code=$?
	rm -f "$new.mode"	# only for a Windows that others may join
	line=$(tail -1 "$stage/result.txt" 2>/dev/null | tr -d '\r')
	cat "$log.out" >>"$log"; rm -f "$log.out"
	return $code
}
: >"$log"
cpus=${LIBEROXS_CPUS-}
LIBEROXS_CPUS=1; export LIBEROXS_CPUS	# the old Windows may not know several processors
windows && case $line in "UPDATE DONE"*) : ;; *) false ;; esac || give_up "the update failed: ${line:-see $log}"
case $line in "UPDATE DONE NOTHING"*)	# keep the backup of an earlier update
	rm -f "$new"; rm -rf "$stage"; stamp
	say "Windows on $disk is already up to date; nothing was changed"; exit 0 ;;
esac
say "${line#UPDATE DONE }"
say "starting the copy again to check it"
if [ -n "$cpus" ]; then LIBEROXS_CPUS=$cpus; else unset LIBEROXS_CPUS; fi
windows /check && case $line in "UPDATE CHECKED $count files"*) : ;; *) false ;; esac || give_up "the updated copy is not right: ${line:-see $log}"

in_use "$disk" && give_up "Windows was started from $disk in the meantime"
[ "$(state "$disk")" = "$before" ] || give_up "$disk changed in the meantime"
trap '' INT TERM HUP
mv -f "$disk" "$disk.before-update" && mv "$new" "$disk" || {
	[ -f "$disk" ] || mv "$disk.before-update" "$disk"; give_up "the copy could not be put in place"; }
stamp
rm -rf "$stage"
say "done: all $count Windows files are the built ones. The disk as it was is $disk.before-update;"
say "to go back, move it over $disk. Delete it when all is well: it takes room as the two grow apart."
