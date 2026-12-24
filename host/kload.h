// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the HAL and boot drivers (see kload.c).
#pragma once
#include "pe.h"
#include <stdlib.h>

#define KL_MAX 32
typedef struct kl_module {
	pe_image img;
	uint64_t first_page;	/* in RAM */
	char base_name[32];	/* "ramdisk.sys" */
	char file_path[96];	/* "system32\drivers\ramdisk.sys", relative to the system root */
	char service[32];	/* the driver's key under Services; empty for the kernel and HAL */
	char group[48];
	int boot_driver;
} kl_module;
extern kl_module kl_modules[KL_MAX];
extern int kl_count;

/* an image already in RAM (the kernel) */
kl_module *kload_add_loaded(pe_image *img, const char *base_name);
/* load an image into RAM (memory type `type`); a service name makes it a boot driver */
kl_module *kload_file(const char *host_path, const char *base_name, const char *file_path,
		      const char *service, const char *group, uint32_t type);
/* bind imports against the loaded modules; `unresolved` may supply an address. Returns how many are missing */
int kload_bind(kl_module *m, uint64_t (*unresolved)(pe_import *im));
int kload_protect(kl_module *m);
