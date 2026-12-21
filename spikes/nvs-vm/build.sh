#!/bin/sh
# Build the spike: LiberNT's NVS objects from tools/build-nvs-host.sh, with the
# harness's main renamed and guest RAM allocated by the spike.
set -e
here=$(cd "$(dirname "$0")/../.." && pwd)
L=$here/libernt
HT=$L/submodules/host-tests
UMFRAMES=${UMFRAMES:-1} "$here/tools/build-nvs-host.sh" "$here/build/nvs-host-um" >/dev/null
O=$here/build/nvs-vm
mkdir -p "$O"
CFLAGS="-std=gnu11 -O2 -g -Wall -Wno-unused-parameter -Wno-multichar -DMM_HOST_TEST -DMM_HOST_ALLOC_TEST -DCC_HOST_TEST -DMACHINE_ARM64"
INC="-I$L/ntos -I$HT -I$L/ntos/mm/arch/arm64 -I$HT/mmcc/nvs/core"
clang $CFLAGS $INC -Dposix_memalign=liberoxs_ram_memalign -c "$HT/mmcc/nvs/machine/machine.c" -o "$O/machine.o"
clang $CFLAGS $INC -Dmain=mmharness_main -c "$HT/mmcc/nvs/core/mmharness.c" -o "$O/mmharness.o"
clang $CFLAGS $INC -c "$here/spikes/nvs-vm/main.c" -o "$O/main.o"
clang -O2 -Wall -c "$here/spikes/nvs-vm/vm.c" -o "$O/vm.o"
clang -O2 -Wall -c "$here/spikes/nvs-vm/mirror.c" -o "$O/mirror.o"
clang -c "$here/spikes/nvs-vm/guest.S" -o "$O/guest.o"
objs=$(ls "$here"/build/nvs-host-um/obj/*.o | grep -v -e machine_machine.o -e core_mmharness.o)
clang $objs "$O"/machine.o "$O"/mmharness.o "$O"/main.o "$O"/vm.o "$O"/mirror.o "$O"/guest.o -o "$O/nvs-vm" -framework Hypervisor -lpthread
codesign -s - -f --entitlements "$here/spikes/nvs-vm/entitlements.plist" "$O/nvs-vm"
echo "built $O/nvs-vm"
