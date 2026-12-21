#!/bin/sh
# Boot LiberNT's arm64 disk image in QEMU on this Mac (plan R0.4).
#   tools/run-libernt-qemu.sh [image]     default: libernt/output-Clang-arm64-debug/LiberNT.img
# Serial output goes to build/qemu/serial.log; the QMP socket build/qemu/qmp.sock
# takes screenshots (tools/qmp.py screendump <file>). QDISPLAY=none (default) or
# QDISPLAY=cocoa for a window. ACCEL=hvf (default) or tcg.
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
img=${1:-$here/libernt/output-Clang-arm64-debug/LiberNT.img}
q=$here/build/qemu
mkdir -p "$q"
[ -f "$q/vars.fd" ] || cp /opt/homebrew/share/qemu/edk2-aarch64-vars.fd "$q/vars.fd"
# never boot the build's own image: work on a copy-on-write overlay
qemu-img create -q -f qcow2 -F raw -b "$img" "$q/overlay.qcow2"
cpu="-accel hvf -cpu host"
[ "${ACCEL:-hvf}" = tcg ] && cpu="-accel tcg,thread=multi -cpu max"
exec qemu-system-aarch64 -M virt,highmem=on $cpu -smp ${SMP:-2} -m ${MEM:-4G} \
	-drive if=pflash,format=raw,readonly=on,file=/opt/homebrew/share/qemu/edk2-aarch64-code.fd \
	-drive if=pflash,format=raw,file="$q/vars.fd" \
	-drive file="$q/overlay.qcow2",if=none,id=disk0 -device nvme,drive=disk0,serial=liberoxs0 \
	-device ramfb -device qemu-xhci -device usb-kbd -device usb-tablet \
	-serial file:"$q/serial.log" -qmp unix:"$q/qmp.sock",server=on,wait=off \
	-display ${QDISPLAY:-none} -no-reboot
