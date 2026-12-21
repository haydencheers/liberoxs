// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs tool: load PE images as the host would, and report what they need.
#include "pe.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	for (int a = 1; a < argc; a++) {
		pe_image img;
		if (pe_load(&img, argv[a], 0))
			return 1;
		printf("%s: machine 0x%x subsystem %u, %llu KiB, preferred 0x%llx, loaded at %p, %ld relocations, entry +0x%llx\n",
		       argv[a], img.machine, img.subsystem, (unsigned long long)img.size / 1024,
		       (unsigned long long)img.preferred, img.base, img.relocs_applied,
		       (unsigned long long)(img.entry - (uint64_t)img.base));
		printf("  exports %d (%s); imports %d from:", img.nexports, img.dllname ? img.dllname : "-", img.nimports);
		const char *last = "";
		int n = 0;
		for (int i = 0; i < img.nimports; i++) {
			if (strcmp(img.imports[i].dll, last)) {
				if (n) printf(" (%d)", n);
				printf(" %s", img.imports[i].dll);
				last = img.imports[i].dll;
				n = 0;
			}
			n++;
		}
		if (n) printf(" (%d)", n);
		printf("\n  sections:");
		for (uint32_t i = 0; i < img.nsections; i++)
			printf(" %s", img.sections[i].name);
		printf("\n");
	}
	return 0;
}
