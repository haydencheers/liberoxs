/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     LiberNT's SCSI commands (vioblk), with this disk's name and list of pages (lxdisk.c)
 */

#include "../vioblk/vioblk.h"

#undef VBLK_VENDOR_ID
#undef VBLK_PRODUCT_ID
#define VBLK_VENDOR_ID  "liberoxs"
#define VBLK_PRODUCT_ID "Disk            "

PSTOR_SCATTER_GATHER_LIST
NTAPI
LxDiskPages(_In_ PVOID DeviceExtension, _In_ PSCSI_REQUEST_BLOCK Srb);

/* a virtual adapter gets no list from StorPort */
#define StorPortGetScatterGatherList LxDiskPages

#include "../vioblk/scsi.c"
