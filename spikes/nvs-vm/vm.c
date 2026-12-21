// SPDX-License-Identifier: GPL-3.0-or-later
#include "vm.h"
#include <Hypervisor/Hypervisor.h>
#include <stdio.h>

static hv_vcpu_t vcpu;
static hv_vcpu_exit_t *ex;

#define CHK(e) do { hv_return_t r_ = (e); if (r_ != HV_SUCCESS) { fprintf(stderr, "%s: 0x%x\n", #e, r_); return -1; } } while (0)

int vm_create(void *ram, size_t size)
{
	CHK(hv_vm_create(NULL));
	CHK(hv_vm_map(ram, 0, size, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
	return 0;
}

int vm_vcpu_init(uint64_t ttbr0, uint64_t ttbr1, uint64_t vbar, uint64_t shim_pc,
		 uint64_t user_pc, uint64_t user_sp, const uint64_t *x, int nx)
{
	CHK(hv_vcpu_create(&vcpu, &ex, NULL));
	/* MAIR: index 4 normal write-back (NVS's A64_ATTR_NORMAL), 1 device, 2-3 non-cacheable */
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, 0x000000FF44440000ULL | 0x0000ULL));
	uint64_t tcr = 17ULL			/* T0SZ: 47-bit user half, root indexes 0-255 only */
		| 1ULL << 8 | 1ULL << 10 | 3ULL << 12	/* TTBR0 walks: WB, inner shareable, 4K granule */
		| 25ULL << 16			/* T1SZ: 39-bit, the shim's own tables */
		| 1ULL << 24 | 1ULL << 26 | 3ULL << 28 | 2ULL << 30	/* TG1 4K */
		| 1ULL << 32;			/* IPS 36 bits */
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1, tcr));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, ttbr0));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, ttbr1));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, vbar));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, 0x30D00800ULL | 1 | 4 | 0x1000));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, 3ULL << 20));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, user_pc));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, 0));	/* EL0t */
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, user_sp));
	for (int i = 0; i < nx; i++)
		CHK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, x[i]));
	CHK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));		/* EL1h, interrupts masked */
	CHK(hv_vcpu_set_reg(vcpu, HV_REG_PC, shim_pc));
	return 0;
}

void vm_set_ttbr0(uint64_t ttbr0)
{
	hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, ttbr0);
}

int vm_run(vm_event *ev)
{
	for (;;) {
		CHK(hv_vcpu_run(vcpu));
		if (ex->reason != HV_EXIT_REASON_EXCEPTION) {
			fprintf(stderr, "exit reason %u\n", ex->reason);
			return -1;
		}
		uint32_t ec = (uint32_t)(ex->exception.syndrome >> 26) & 0x3F;
		if (ec != 0x16) {		/* not HVC64 */
			uint64_t pc;
			hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
			fprintf(stderr, "unexpected exit: syndrome 0x%llx va 0x%llx pc 0x%llx\n",
				ex->exception.syndrome, ex->exception.virtual_address, pc);
			return -1;
		}
		hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &ev->esr);
		hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &ev->far);
		hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &ev->elr);
		for (int i = 0; i < 9; i++)
			hv_vcpu_get_reg(vcpu, HV_REG_X0 + i, &ev->x[i]);
		return 0;
	}
}

int vm_restart(uint64_t shim_pc, uint64_t user_pc, uint64_t user_sp, const uint64_t *x, int nx)
{
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, user_pc));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, 0));
	CHK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, user_sp));
	for (int i = 0; i < nx; i++)
		CHK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, x[i]));
	CHK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
	CHK(hv_vcpu_set_reg(vcpu, HV_REG_PC, shim_pc));
	return 0;
}

/* the shim's vector: hvc (+0), tlbi (+4), dsb (+8), isb (+12), eret (+16); after
   the hvc exit the PC is +4: jump to the eret */
void vm_skip_flush(void)
{
	uint64_t pc;
	hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
	hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 12);
}
