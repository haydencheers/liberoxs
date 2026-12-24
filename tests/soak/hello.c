/* SPDX-License-Identifier: GPL-3.0-or-later */
/* starts and ends, over and over (soak.cmd): 42 says that it ran */
#include <windows.h>
#include <stdio.h>
int main(void)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	printf("hello: %d-bit, %lu processors\n", (int)sizeof(void *) * 8, (unsigned long)si.dwNumberOfProcessors);
	return 42;
}
