#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# liberoxs kept busy for a long time, on a copy of a disk image (see docs/diary.md).
#   tests/soak/soak.sh term NAME CPUS MINUTES DISK    a terminal: memory, files, Arm/x64/x86 programs, each pass checked
#   tests/soak/soak.sh web  NAME CPUS MINUTES DISK    Firefox (DISK has it): checked computing, video, pages
# build/soak/NAME.txt has a line each minute (processor time and memory of the host); NAME.out, NAME.err its output.
cd "$(dirname "$0")/../.." || exit 1
kind=$1 n=$2 cpus=$3 min=$4 disk=$5; out=libernt/output-Clang-arm64-debug-liberoxs-O2
mkdir -p build/soak; cp -c "$disk" build/soak/$n.img || exit 1
export LIBEROXS_CPUS=$cpus MallocNanoZone=0 LIBEROXS_SOUND=none LIBEROXS_LOG=60000 LIBEROXS_SHARE=build/soak/share \
	LIBEROXS_DISK=build/soak/$n.img LIBEROXS_DISK_KEEP=1 LIBEROXS_TIMEOUT=$((min * 60 + 30))
if [ $kind = web ]; then
	s="wait 20"; i=0; while [ $i -lt $min ]; do i=$((i + 1)); s="$s; wait 55; shot soak/$n"; [ $((i % 5)) = 0 ] && s="$s-$i"; done
	export LIBEROXS_GUI=headless LIBEROXS_SCRIPT="$s; close" LIBEROXS_RUN='"%SystemDrive%\Program Files\Mozilla Firefox\firefox.exe" --wait-for-browser file:///M:/soak.html'
else
	export LIBEROXS_RUN="cmd /c M:\\soak.cmd $((min * 60)) $cpus"
fi
${KSTART:-build/kstart} $out/ntos/ntoskrnl.exe build/ntoskrnl-liberoxs.syms </dev/null >build/soak/$n.out 2>build/soak/$n.err & pid=$!
: > build/soak/$n.txt
# the terminal prints a line each pass, the page changes all the time: nothing new for three minutes means that it is stuck
watch=build/soak/$n.out; [ $kind = web ] && watch=build/soak/$n.bmp
old=; same=0
while kill -0 $pid 2>/dev/null; do
	ps -o etime=,time=,rss= -p $pid >> build/soak/$n.txt
	j=0; while [ $j -lt 12 ] && kill -0 $pid 2>/dev/null; do sleep 5; j=$((j + 1)); done
	new=$(cksum < $watch 2>/dev/null); [ "$new" = "$old" ] && same=$((same + 1)) || same=0; old=$new
	[ $same -ge 3 ] && kill -0 $pid 2>/dev/null && { echo "$n: STUCK, stopped (its state is in build/soak/$n.err)"; kill -ALRM $pid; sleep 10; kill -KILL $pid 2>/dev/null; }
done
wait $pid; echo "$n: ended with $?"; rm -f build/soak/$n.img
