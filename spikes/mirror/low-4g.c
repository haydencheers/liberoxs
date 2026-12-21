#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
int main(void){
	kern_return_t k = mach_vm_deallocate(mach_task_self(), 0x10000, 0x100000000ULL - 0x10000);
	printf("remove page zero above 64 KiB: %s\n", mach_error_string(k));
	mach_vm_address_t a = 0x10000;
	k = mach_vm_allocate(mach_task_self(), &a, 0x40000000, VM_FLAGS_FIXED);
	printf("allocate 1 GiB at 64 KiB: %s\n", mach_error_string(k));
	void *p = mmap((void*)0x20000000, 0x4000, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANON|MAP_FIXED, -1, 0);
	printf("mmap at 512 MiB: %s\n", p == MAP_FAILED ? strerror(errno) : "ok");
	if (p != MAP_FAILED) { *(volatile int*)p = 7; printf("wrote and read %d there\n", *(volatile int*)p); }
	return 0; }
