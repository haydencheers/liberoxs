// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: load the HAL and boot drivers into the kernel's RAM and bind
// their imports, as LiberNT's boot loader does (bootloader/lib/pe.c): each
// image at KSEG0 + its physical address, imports bound by name or ordinal,
// forwarders ("ntoskrnl.Name") followed.
#include "kload.h"
#include "kmem.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

kl_module kl_modules[KL_MAX];
int kl_count;

static void copy(char *to, size_t n, const char *from) { snprintf(to, n, "%s", from ? from : ""); }

kl_module *kload_add_loaded(pe_image *img, const char *base_name)
{
	if (kl_count >= KL_MAX) return NULL;
	kl_module *m = &kl_modules[kl_count++];
	memset(m, 0, sizeof *m);
	m->img = *img;
	copy(m->base_name, sizeof m->base_name, base_name);
	return m;
}

kl_module *kload_file(const char *host_path, const char *base_name, const char *file_path,
		      const char *service, const char *group, uint32_t type)
{
	uint64_t size = pe_size(host_path);
	if (!size) { fprintf(stderr, "kload: %s is not a PE image\n", host_path); return NULL; }
	if (kl_count >= KL_MAX) { fprintf(stderr, "kload: too many modules\n"); return NULL; }
	kl_module *m = &kl_modules[kl_count];
	memset(m, 0, sizeof *m);
	m->first_page = km_take((size + 4095) / 4096, 16, type);
	if (pe_load_into(&m->img, host_path, (uint64_t)km_va(m->first_page), 1)) return NULL;
	copy(m->base_name, sizeof m->base_name, base_name);
	copy(m->file_path, sizeof m->file_path, file_path);
	copy(m->service, sizeof m->service, service);
	copy(m->group, sizeof m->group, group);
	m->boot_driver = service && *service;
	kl_count++;
	return m;
}

/* the module a DLL name means: "hal.dll", or "ntoskrnl" in a forwarder */
static kl_module *find(const char *dll, size_t len)
{
	for (int i = 0; i < kl_count; i++) {
		const char *n = kl_modules[i].base_name;
		size_t nl = strlen(n);
		if (nl == len && !strncasecmp(n, dll, len)) return &kl_modules[i];
		const char *dot = strrchr(n, '.');
		if (dot && (size_t)(dot - n) == len && !strncasecmp(n, dll, len)) return &kl_modules[i];
	}
	return NULL;
}

static uint64_t resolve(kl_module *m, const char *name, uint16_t ordinal, int depth)
{
	if (depth > 4) return 0;
	for (int i = 0; i < m->img.nexports; i++) {
		struct pe_export *e = &m->img.exports[i];
		if (name ? !(e->name && !strcmp(e->name, name)) : e->ordinal != ordinal) continue;
		if (!e->forward) return e->addr;
		const char *dot = strchr(e->forward, '.');
		kl_module *to = dot ? find(e->forward, dot - e->forward) : NULL;
		if (!to) return 0;
		if (dot[1] == '#') return resolve(to, NULL, (uint16_t)atoi(dot + 2), depth + 1);
		return resolve(to, dot + 1, 0, depth + 1);
	}
	return 0;
}

int kload_bind(kl_module *m, uint64_t (*unresolved)(pe_import *im))
{
	int missing = 0;
	for (int i = 0; i < m->img.nimports; i++) {
		pe_import *im = &m->img.imports[i];
		kl_module *from = find(im->dll, strlen(im->dll));
		uint64_t a = from ? resolve(from, im->name, im->ordinal, 0) : 0;
		if (!a) {
			a = unresolved ? unresolved(im) : 0;
			if (!a) {
				fprintf(stderr, "kload: %s: %s!%s not found\n", m->base_name, im->dll, im->name ? im->name : "#");
				missing++;
			}
		}
		*im->slot = a;
		if (getenv("LIBEROXS_VERBOSE")) {	/* is the address inside a module? */
			int inside = 0;
			for (int j = 0; j < kl_count; j++)
				if (a - (uint64_t)kl_modules[j].img.base < kl_modules[j].img.size) inside = 1;
			if (!inside) fprintf(stderr, "kload: %s: %s!%s bound to 0x%llx, outside every module\n", m->base_name,
					     im->dll, im->name ? im->name : "#", (unsigned long long)a);
		}
	}
	return missing;
}

/* section protections, in the host and in the boot tables */
int kload_protect(kl_module *m)
{
	if (pe_protect(&m->img)) return -1;
	for (uint32_t i = 0; i < m->img.nsections; i++) {
		struct pe_section *sc = &m->img.sections[i];
		uint64_t first = m->first_page + sc->va / 4096, n = (sc->size + 4095) / 4096;
		if (sc->flags & 0x20000000) km_set_kseg0(first, n, KM_KERNEL_RX);	/* IMAGE_SCN_MEM_EXECUTE */
		else if (!(sc->flags & 0x80000000)) km_set_kseg0(first, n, KM_KERNEL_RO);	/* not MEM_WRITE */
	}
	return 0;
}
